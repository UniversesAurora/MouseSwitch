#include "process_monitor.hpp"
#include "diagnostics.hpp"

#include <evntrace.h>
#include <tdh.h>
#include <wbemidl.h>
#include <wrl/client.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <mutex>
#include <new>
#include <string_view>
#include <thread>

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

    void RequestSnapshot() noexcept {
        std::lock_guard lock(mutex_);
        snapshotRequired_ = true;
        Notify();
    }

    std::vector<ProcessEvent> Drain(bool& failed, bool& snapshotRequired) {
        std::lock_guard lock(mutex_);
        posted_ = false;
        failed = failed_;
        snapshotRequired = snapshotRequired_;
        snapshotRequired_ = false;
        std::vector<ProcessEvent> events;
        events.swap(events_);
        return events;
    }

private:
    void Notify() {
        if (window_ && !posted_ && (failed_ || snapshotRequired_ || !events_.empty()))
            posted_ = PostMessageW(window_, message_, 0, 0) != FALSE;
    }

    std::atomic<ULONG> references_{1};
    std::mutex mutex_;
    HWND window_;
    UINT message_;
    bool posted_ = false;
    bool failed_ = false;
    bool snapshotRequired_ = false;
    std::vector<ProcessEvent> events_;
};

const std::wstring* MatchImage(std::wstring_view path, const std::vector<std::wstring>& names) {
    const auto file = path.substr(path.find_last_of(L'\\') + 1);
    const auto match = std::find_if(names.begin(), names.end(), [&](const auto& name) {
        return CompareStringOrdinal(name.data(), static_cast<int>(name.size()),
            file.data(), static_cast<int>(file.size()), TRUE) == CSTR_EQUAL;
    });
    return match == names.end() ? nullptr : &*match;
}

const std::wstring* MatchProcessImage(DWORD pid, const std::vector<std::wstring>& names, bool& resolved) {
    resolved = false;
    const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return nullptr;
    wchar_t image[32768];
    DWORD length = ARRAYSIZE(image);
    resolved = QueryFullProcessImageNameW(process, 0, image, &length) != FALSE;
    CloseHandle(process);
    return resolved ? MatchImage({image, length}, names) : nullptr;
}

class ForegroundWatch {
public:
    ~ForegroundWatch() { Stop(); }

    void Start(const ComPtr<EventSink>& sink, const std::vector<std::wstring>& names) {
        sink_ = sink;
        names_ = names;
        active_ = this;
        hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
            OnForeground, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        if (!hook_) {
            Stop();
            LogEvent(L"进程监听 · 前台补查通知注册失败");
        }
    }

    void Stop() {
        if (active_ == this) active_ = nullptr;
        if (hook_) UnhookWinEvent(hook_);
        hook_ = nullptr;
    }

private:
    static void CALLBACK OnForeground(HWINEVENTHOOK hook, DWORD, HWND window, LONG object,
            LONG child, DWORD, DWORD) {
        if (!active_ || hook != active_->hook_ || !window || object != OBJID_WINDOW || child != CHILDID_SELF)
            return;
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (!pid) return;
        bool resolved = false;
        const auto match = MatchProcessImage(pid, active_->names_, resolved);
        if (!match) return;
        try {
            active_->sink_->Observe({true, {pid, *match}, ProcessEventSource::Foreground});
        } catch (const std::bad_alloc&) {
        }
    }

    static thread_local ForegroundWatch* active_;
    HWINEVENTHOOK hook_ = nullptr;
    ComPtr<EventSink> sink_;
    std::vector<std::wstring> names_;
};

thread_local ForegroundWatch* ForegroundWatch::active_ = nullptr;

constexpr GUID processEvents{0x3d6fa8d0, 0xfe05, 0x11d0, {0x9d, 0xda, 0, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};
constexpr GUID lostEvents{0x6a399ae0, 0x4bc6, 0x4de9, {0x87, 0x0b, 0x36, 0x57, 0xf8, 0x94, 0x7e, 0x7e}};
constexpr GUID mouseSwitchTrace{0x6fb89423, 0xb17d, 0x4aa0, {0xa1, 0xfb, 0x4e, 0x96, 0x39, 0xd8, 0x9f, 0x22}};

bool ReadTraceId(EVENT_RECORD* event, const wchar_t* name, DWORD& value) {
    PROPERTY_DATA_DESCRIPTOR field{};
    field.PropertyName = reinterpret_cast<ULONGLONG>(name);
    field.ArrayIndex = ULONG_MAX;
    return TdhGetProperty(event, 0, nullptr, 1, &field, sizeof(value),
        reinterpret_cast<BYTE*>(&value)) == ERROR_SUCCESS;
}

const std::wstring* MatchTraceImage(EVENT_RECORD* event, const std::vector<std::wstring>& names) {
    PROPERTY_DATA_DESCRIPTOR field{};
    field.PropertyName = reinterpret_cast<ULONGLONG>(L"ImageFileName");
    field.ArrayIndex = ULONG_MAX;
    // The classic kernel provider records ImageFileName as a null-terminated ANSI string.
    char image[MAX_PATH * 4]{};
    ULONG bytes = 0;
    if (TdhGetPropertySize(event, 0, nullptr, 1, &field, &bytes) != ERROR_SUCCESS ||
        !bytes || bytes > sizeof(image) ||
        TdhGetProperty(event, 0, nullptr, 1, &field, bytes, reinterpret_cast<BYTE*>(image)) != ERROR_SUCCESS ||
        image[bytes - 1] != '\0') return nullptr;
    wchar_t wide[ARRAYSIZE(image)]{};
    const auto length = MultiByteToWideChar(CP_ACP, 0, image, -1, wide, ARRAYSIZE(wide));
    return length > 1 ? MatchImage({wide, static_cast<size_t>(length - 1)}, names) : nullptr;
}

class KernelWatch {
public:
    ~KernelWatch() { Stop(); }

    ULONG Start(DWORD userSession, const ComPtr<EventSink>& sink, const std::vector<std::wstring>& names) {
        userSession_ = userSession;
        names_ = names;
        sink_ = sink;
        name_ = L"MouseSwitch.ProcessStart." + std::to_wstring(userSession);
        auto guid = mouseSwitchTrace;
        guid.Data1 ^= userSession;
        auto settings = Properties();
        settings.trace.Wnode.Guid = guid;
        settings.trace.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        settings.trace.Wnode.ClientContext = 1;
        settings.trace.LogFileMode = EVENT_TRACE_SYSTEM_LOGGER_MODE | EVENT_TRACE_REAL_TIME_MODE |
            EVENT_TRACE_NO_PER_PROCESSOR_BUFFERING;
        settings.trace.EnableFlags = EVENT_TRACE_FLAG_PROCESS | EVENT_TRACE_FLAG_NO_SYSCONFIG;
        settings.trace.BufferSize = 16;
        settings.trace.MinimumBuffers = 4;
        settings.trace.MaximumBuffers = 64;
        settings.trace.FlushTimer = 1;
        TRACEHANDLE handle = 0;
        auto attempt = settings;
        auto result = StartTraceW(&handle, name_.c_str(), &attempt.trace);
        if (result == ERROR_ALREADY_EXISTS) {
            // The tray's single-instance lock means an owned session with this name can only be stale.
            auto previous = Properties();
            if (ControlTraceW(0, name_.c_str(), &previous.trace, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS ||
                previous.trace.Wnode.Guid != guid) return result;
            if (ControlTraceW(0, name_.c_str(), &previous.trace, EVENT_TRACE_CONTROL_STOP) != ERROR_SUCCESS)
                return result;
            result = StartTraceW(&handle, name_.c_str(), &settings.trace);
        }
        if (result != ERROR_SUCCESS) return result;
        session_ = handle;
        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName = name_.data();
        log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        log.EventRecordCallback = OnRecord;
        log.Context = this;
        consumer_ = OpenTraceW(&log);
        if (consumer_ == INVALID_PROCESSTRACE_HANDLE) {
            result = GetLastError();
            Stop();
            return result;
        }
        try {
            worker_ = std::thread([this, consumer = consumer_] {
                auto trace = consumer;
                ProcessTrace(&trace, 1, nullptr, nullptr);
                if (!stopping_) sink_->SetStatus(WBEM_STATUS_COMPLETE, E_FAIL, nullptr, nullptr);
            });
        } catch (const std::system_error&) {
            Stop();
            return ERROR_NOT_ENOUGH_MEMORY;
        }
        return ERROR_SUCCESS;
    }

    void Stop() {
        stopping_ = true;
        if (consumer_ != INVALID_PROCESSTRACE_HANDLE) {
            CloseTrace(consumer_);
            consumer_ = INVALID_PROCESSTRACE_HANDLE;
        }
        if (session_) {
            auto properties = Properties();
            ControlTraceW(session_, name_.c_str(), &properties.trace, EVENT_TRACE_CONTROL_STOP);
            session_ = 0;
        }
        if (worker_.joinable()) worker_.join();
    }

private:
    struct TraceSettings {
        EVENT_TRACE_PROPERTIES trace{};
        wchar_t loggerName[128]{};
    };

    static TraceSettings Properties() {
        TraceSettings settings{};
        settings.trace.Wnode.BufferSize = sizeof(settings);
        settings.trace.LoggerNameOffset = offsetof(TraceSettings, loggerName);
        return settings;
    }

    static void WINAPI OnRecord(EVENT_RECORD* event) {
        auto& self = *static_cast<KernelWatch*>(event->UserContext);
        const auto& header = event->EventHeader;
        if (header.ProviderId == lostEvents) {
            self.sink_->RequestSnapshot();
            return;
        }
        if (header.ProviderId != processEvents || header.EventDescriptor.Opcode != EVENT_TRACE_TYPE_START) return;
        DWORD pid = 0, session = 0;
        if (!ReadTraceId(event, L"ProcessId", pid) && !ReadTraceId(event, L"ProcessID", pid)) {
            self.sink_->RequestSnapshot();
            return;
        }
        if (!ReadTraceId(event, L"SessionId", session) && !ProcessIdToSessionId(pid, &session)) return;
        if (session != self.userSession_) return;
        bool resolved = false;
        auto name = MatchProcessImage(pid, self.names_, resolved);
        if (!resolved) name = MatchTraceImage(event, self.names_);
        if (!name) return;
        try {
            self.sink_->Observe({true, {pid, *name}, ProcessEventSource::Kernel});
        } catch (const std::bad_alloc&) {
            self.sink_->RequestSnapshot();
        }
    }

    DWORD userSession_ = 0;
    std::vector<std::wstring> names_;
    ComPtr<EventSink> sink_;
    std::wstring name_;
    TRACEHANDLE session_ = 0;
    TRACEHANDLE consumer_ = INVALID_PROCESSTRACE_HANDLE;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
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
    ForegroundWatch foreground;
    KernelWatch kernel;
};

ProcessMonitor::ProcessMonitor() = default;
ProcessMonitor::~ProcessMonitor() { Stop(); }

bool ProcessMonitor::Start(HWND window, UINT message, const std::vector<std::wstring>& names) {
    Stop();
    if (names.empty()) return true;
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return false;

    auto next = std::make_unique<Subscription>();
    next->sink.Attach(new (std::nothrow) EventSink(window, message));
    if (!next->sink) return false;
    const auto kernel = next->kernel.Start(session, next->sink, names);
    if (kernel == ERROR_SUCCESS) {
        LogEvent(L"进程启动通知来源 · Windows 内核 ETW");
        next->foreground.Start(next->sink, names);
        subscription_ = std::move(next);
        return true;
    }
    LogEvent(L"内核进程通知启动失败 · " + std::to_wstring(kernel) + L" · 尝试 WMI");

    ComPtr<IWbemLocator> locator;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(locator.GetAddressOf()))) ||
        FAILED(locator->ConnectServer(Bstr(L"ROOT\\CIMV2"), nullptr, nullptr, nullptr,
            WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr, next->service.GetAddressOf())) ||
        FAILED(CoSetProxyBlanket(next->service.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
            nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE)) ||
        FAILED(CoCreateInstance(CLSID_UnsecuredApartment, nullptr, CLSCTX_LOCAL_SERVER,
            IID_PPV_ARGS(next->apartment.GetAddressOf())))) return false;
    if (FAILED(next->apartment->CreateSinkStub(next->sink.Get(),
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
    next->foreground.Start(next->sink, names);
    LogEvent(L"进程启动通知来源 · WMI");
    subscription_ = std::move(next);
    // Drain notifications that arrived while the STA was making the subscription calls.
    PostMessageW(window, message, 0, 0);
    return true;
}

void ProcessMonitor::Stop() {
    auto current = std::move(subscription_);
    if (!current) return;
    current->foreground.Stop();
    current->sink->Disconnect();
    current->kernel.Stop();
    if (current->service && current->stub) current->service->CancelAsyncCall(current->stub.Get());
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

std::vector<ProcessEvent> ProcessMonitor::Drain(bool& failed, bool& snapshotRequired) {
    failed = false;
    snapshotRequired = false;
    if (!subscription_) return {};
    auto events = subscription_->sink->Drain(failed, snapshotRequired);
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
