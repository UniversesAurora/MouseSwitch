#include "process_monitor.hpp"

#include <wbemidl.h>
#include <wrl/client.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <new>

namespace {

using Microsoft::WRL::ComPtr;

class Bstr {
public:
    explicit Bstr(const wchar_t* text) : value_(SysAllocString(text)) {}
    ~Bstr() { SysFreeString(value_); }
    operator BSTR() const { return value_; }
private:
    BSTR value_;
};

class EventSink final : public IWbemObjectSink {
public:
    EventSink(HWND window, UINT message) : window_(window), message_(message) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id != IID_IUnknown && id != IID_IWbemObjectSink) return E_NOINTERFACE;
        *result = static_cast<IWbemObjectSink*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (!left) delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE Indicate(LONG count, IWbemClassObject** objects) override {
        try {
            std::lock_guard lock(mutex_);
            if (!window_) return S_OK;
            for (LONG i = 0; i < count; ++i) {
                if (events_.size() >= 2048) {
                    failed_ = true;
                    events_.clear();
                    break;
                }
                VARIANT className{}, processId{}, processName{};
                auto object = objects[i];
                object->Get(L"__CLASS", 0, &className, nullptr, nullptr);
                object->Get(L"ProcessID", 0, &processId, nullptr, nullptr);
                object->Get(L"ProcessName", 0, &processName, nullptr, nullptr);
                if (className.vt == VT_BSTR && processName.vt == VT_BSTR &&
                        (processId.vt == VT_I4 || processId.vt == VT_UI4)) {
                    if (!failed_) {
                        try {
                            events_.push_back({_wcsicmp(className.bstrVal, L"Win32_ProcessStartTrace") == 0,
                                {processId.vt == VT_UI4 ? processId.ulVal : static_cast<DWORD>(processId.lVal), processName.bstrVal}});
                        } catch (const std::bad_alloc&) {
                            failed_ = true;
                        }
                    }
                }
                VariantClear(&className);
                VariantClear(&processId);
                VariantClear(&processName);
            }
            Notify();
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

    HRESULT STDMETHODCALLTYPE SetStatus(LONG flags, HRESULT, BSTR, IWbemClassObject*) override {
        if (flags == WBEM_STATUS_COMPLETE) {
            std::lock_guard lock(mutex_);
            failed_ = true;
            Notify();
        }
        return S_OK;
    }


    void Observe(ProcessEvent event) noexcept {
        try {
            std::lock_guard lock(mutex_);
            if (!window_ || failed_) return;
            try {
                if (events_.size() < 2048) events_.push_back(std::move(event));
                else failed_ = true;
            } catch (const std::bad_alloc&) {
                failed_ = true;
            }
            Notify();
        } catch (...) {
        }
    }

    void Disconnect() {
        std::lock_guard lock(mutex_);
        window_ = nullptr;
        events_.clear();
    }

    std::vector<ProcessEvent> Drain(bool& failed) {
        std::lock_guard lock(mutex_);
        posted_ = false;
        failed = failed_;
        std::vector<ProcessEvent> events;
        events.swap(events_);
        return events;
    }

private:
    void Notify() {
        if (window_ && !posted_ && (failed_ || !events_.empty()))
            posted_ = PostMessageW(window_, message_, 0, 0) != FALSE;
    }

    std::atomic<ULONG> references_{1};
    std::mutex mutex_;
    HWND window_;
    UINT message_;
    bool posted_ = false;
    bool failed_ = false;
    std::vector<ProcessEvent> events_;
};


struct ExitWait {
    ComPtr<EventSink> sink;
    RunningProcess process;
    HANDLE handle = nullptr;
    HANDLE registration = nullptr;

    ~ExitWait() {
        if (registration) UnregisterWaitEx(registration, INVALID_HANDLE_VALUE);
        if (handle) CloseHandle(handle);
    }

    static void CALLBACK OnExit(void* context, BOOLEAN) {
        auto entry = static_cast<ExitWait*>(context);
        try {
            entry->sink->Observe({false, entry->process});
        } catch (const std::bad_alloc&) {
            entry->sink->SetStatus(WBEM_STATUS_COMPLETE, E_OUTOFMEMORY, nullptr, nullptr);
        }
    }
};

std::wstring ProcessQuery(DWORD session, const std::vector<std::wstring>& names, size_t first, size_t last) {
    std::wstring query = L"SELECT * FROM Win32_ProcessStartTrace WHERE SessionID = " + std::to_wstring(session);
    query += L" AND (";
    for (size_t i = first; i < last; ++i) {
        if (i != first) query += L" OR ";
        query += L"ProcessName = '";
        for (auto c : names[i]) {
            if (c == L'\'') query += L'\\';
            query += c;
        }
        query += L"'";
    }
    return query + L")";
}

} // namespace

struct ProcessMonitor::Subscription {
    ComPtr<IWbemServices> service;
    ComPtr<IWbemUnsecuredApartment> apartment;
    ComPtr<EventSink> sink;
    ComPtr<IWbemObjectSink> stub;
    std::vector<std::unique_ptr<ExitWait>> exits;
};

ProcessMonitor::ProcessMonitor() = default;
ProcessMonitor::~ProcessMonitor() { Stop(); }

bool ProcessMonitor::Start(HWND window, UINT message, const std::vector<std::wstring>& names) {
    Stop();
    if (names.empty()) return true;
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return false;

    auto next = std::make_unique<Subscription>();
    ComPtr<IWbemLocator> locator;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(locator.GetAddressOf()))) ||
        FAILED(locator->ConnectServer(Bstr(L"ROOT\\CIMV2"), nullptr, nullptr, nullptr,
            WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr, next->service.GetAddressOf())) ||
        FAILED(CoSetProxyBlanket(next->service.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
            nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE)) ||
        FAILED(CoCreateInstance(CLSID_UnsecuredApartment, nullptr, CLSCTX_LOCAL_SERVER,
            IID_PPV_ARGS(next->apartment.GetAddressOf())))) return false;
    next->sink.Attach(new (std::nothrow) EventSink(window, message));
    if (!next->sink || FAILED(next->apartment->CreateSinkStub(next->sink.Get(),
            WBEM_FLAG_UNSECAPP_CHECK_ACCESS, nullptr, next->stub.GetAddressOf()))) return false;

    // WMI limits the number of boolean terms in a query. Subscribe only to configured names.
    constexpr size_t namesPerQuery = 20;
    for (size_t first = 0; first < names.size(); first += namesPerQuery) {
        const auto query = ProcessQuery(session, names, first, (std::min)(first + namesPerQuery, names.size()));
        if (FAILED(next->service->ExecNotificationQueryAsync(Bstr(L"WQL"), Bstr(query.c_str()),
                WBEM_FLAG_SEND_STATUS, nullptr, next->stub.Get()))) {
            next->sink->Disconnect();
            next->service->CancelAsyncCall(next->stub.Get());
            return false;
        }
    }
    subscription_ = std::move(next);
    // Drain notifications that arrived while the STA was making the subscription calls.
    PostMessageW(window, message, 0, 0);
    return true;
}

void ProcessMonitor::Stop() {
    auto current = std::move(subscription_);
    if (!current) return;
    current->sink->Disconnect();
    current->service->CancelAsyncCall(current->stub.Get());
}

bool ProcessMonitor::WatchExit(const RunningProcess& process) {
    if (!subscription_) return false;
    auto entry = std::make_unique<ExitWait>();
    entry->sink = subscription_->sink;
    entry->process = process;
    entry->handle = OpenProcess(SYNCHRONIZE, FALSE, process.pid);
    if (!entry->handle) {
        if (GetLastError() != ERROR_INVALID_PARAMETER) return false;
        entry->sink->Observe({false, process});
        return true;
    }
    if (!RegisterWaitForSingleObject(&entry->registration, entry->handle, ExitWait::OnExit,
            entry.get(), INFINITE, WT_EXECUTEONLYONCE)) return false;
    subscription_->exits.push_back(std::move(entry));
    return true;
}

std::vector<ProcessEvent> ProcessMonitor::Drain(bool& failed) {
    failed = false;
    if (!subscription_) return {};
    auto events = subscription_->sink->Drain(failed);
    for (const auto& event : events) {
        if (event.started) continue;
        const auto& exits = subscription_->exits;
        auto found = std::find_if(exits.begin(), exits.end(), [&](const auto& item) {
            return item->process.pid == event.process.pid && EqualName(item->process.name, event.process.name);
        });
        if (found != exits.end()) subscription_->exits.erase(found);
    }
    return events;
}

std::optional<std::vector<RunningProcess>> FindRunningProcesses(const std::vector<std::wstring>& names) {
    std::vector<RunningProcess> matching;
    if (names.empty()) return matching;
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return std::nullopt;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return std::nullopt;
    PROCESSENTRY32W process{};
    process.dwSize = sizeof(process);
    BOOL valid = Process32FirstW(snapshot, &process);
    while (valid) {
        auto name = std::find_if(names.begin(), names.end(), [&](const auto& n) {
            return _wcsicmp(n.c_str(), process.szExeFile) == 0;
        });
        DWORD processSession = 0;
        if (name != names.end() && ProcessIdToSessionId(process.th32ProcessID, &processSession) &&
                processSession == session) matching.push_back({process.th32ProcessID, *name});
        valid = Process32NextW(snapshot, &process);
    }
    const auto error = GetLastError();
    CloseHandle(snapshot);
    if (error != ERROR_NO_MORE_FILES) return std::nullopt;
    return matching;
}
