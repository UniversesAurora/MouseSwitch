#include <windows.h>
#include <setupapi.h>
#include "bolt.hpp"
#include "diagnostics.hpp"
#include <hidsdi.h>
#include <hidpi.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <vector>
#include <thread>
#include <system_error>

namespace {

struct Endpoint {
    HANDLE file = INVALID_HANDLE_VALUE;
    USHORT input = 0, output = 0;
    ~Endpoint() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
};

using Endpoints = std::vector<std::unique_ptr<Endpoint>>;

Endpoints OpenReceiver(DEVINST receiver, ReceiverProtocol protocol = ReceiverProtocol::Bolt, bool feature = false) {
    GUID hidGuid{};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO set = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return {};
    Endpoints endpoints;
    for (DWORD i = 0; endpoints.size() < 2; ++i) {
        SP_DEVICE_INTERFACE_DATA item{};
        item.cbSize = sizeof(item);
        if (!SetupDiEnumDeviceInterfaces(set, nullptr, &hidGuid, i, &item)) break;
        DWORD bytes = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &item, nullptr, 0, &bytes, nullptr);
        if (bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        auto buffer = std::make_unique<BYTE[]>(bytes);
        auto detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.get());
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA device{};
        device.cbSize = sizeof(device);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &item, detail, bytes, nullptr, &device)) continue;
        DEVINST interfaceNode = 0, usbNode = 0;
        if (CM_Get_Parent(&interfaceNode, device.DevInst, 0) != CR_SUCCESS ||
            CM_Get_Parent(&usbNode, interfaceNode, 0) != CR_SUCCESS || usbNode != receiver) continue;
        wchar_t instance[MAX_DEVICE_ID_LEN]{};
        if (CM_Get_Device_IDW(interfaceNode, instance, ARRAYSIZE(instance), 0) != CR_SUCCESS ||
            (protocol == ReceiverProtocol::Bolt && !wcsstr(instance, L"&MI_02"))) continue;

        auto endpoint = std::make_unique<Endpoint>();
        const DWORD access = GENERIC_READ | (protocol == ReceiverProtocol::Bolt || feature ? GENERIC_WRITE : 0);
        endpoint->file = CreateFileW(detail->DevicePath, access,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (endpoint->file == INVALID_HANDLE_VALUE) continue;
        PHIDP_PREPARSED_DATA parsed = nullptr;
        if (!HidD_GetPreparsedData(endpoint->file, &parsed)) continue;
        HIDP_CAPS caps{};
        auto status = HidP_GetCaps(parsed, &caps);
        HidD_FreePreparsedData(parsed);
        if (status != HIDP_STATUS_SUCCESS || caps.InputReportByteLength > 64) continue;
        if (protocol == ReceiverProtocol::Bolt) {
            if (caps.UsagePage != 0xff00 || (caps.Usage != 1 && caps.Usage != 2) ||
                caps.InputReportByteLength < 7 || caps.OutputReportByteLength < 7 ||
                caps.OutputReportByteLength > 64) continue;
        } else if (feature) {
            if (caps.UsagePage != 0xffff || caps.Usage != 0 || caps.FeatureReportByteLength != 65) continue;
        } else if (caps.UsagePage != 0xffa0 || caps.Usage != 1 || caps.InputReportByteLength != 9) {
            continue;
        }
        endpoint->input = caps.InputReportByteLength;
        endpoint->output = caps.OutputReportByteLength;
        endpoints.push_back(std::move(endpoint));
        if (protocol == ReceiverProtocol::MchoseA5) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return endpoints;
}

struct Io {
    explicit Io(HANDLE file) : file(file) { request.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~Io() {
        if (!request.hEvent) return;
        if (pending) {
            CancelIoEx(file, &request);
            DWORD bytes = 0;
            GetOverlappedResult(file, &request, &bytes, TRUE);
        }
        CloseHandle(request.hEvent);
    }

    bool BeginRead(DWORD size) {
        if (!request.hEvent) return false;
        ResetEvent(request.hEvent);
        DWORD bytes = 0;
        pending = ReadFile(file, data.data(), size, &bytes, &request) ||
            GetLastError() == ERROR_IO_PENDING;
        return pending;
    }

    bool Finish(DWORD& bytes) {
        pending = false;
        return GetOverlappedResult(file, &request, &bytes, FALSE) != FALSE;
    }

    HANDLE file;
    OVERLAPPED request{};
    std::array<BYTE, 64> data{};
    bool pending = false;
};

enum class Reply { Missing, Found, Timeout };

bool SendBoltReport(const Endpoints& endpoints, const std::array<BYTE, 7>& packet) {
    const auto shortReport = std::find_if(endpoints.begin(), endpoints.end(),
        [](const auto& endpoint) { return endpoint->output == 7; });
    if (shortReport == endpoints.end()) return false;
    Io write((*shortReport)->file);
    if (!write.request.hEvent) return false;
    std::copy(packet.begin(), packet.end(), write.data.begin());
    DWORD bytes = 0;
    if (!WriteFile(write.file, write.data.data(), (*shortReport)->output, &bytes, &write.request)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        write.pending = true;
        if (WaitForSingleObject(write.request.hEvent, 100) != WAIT_OBJECT_0 || !write.Finish(bytes))
            return false;
    }
    return bytes == packet.size();
}

template<class Classify>
Reply Exchange(const Endpoints& endpoints, const std::array<BYTE, 7>& packet, DWORD timeout,
        std::array<BYTE, 64>& response, Classify classify) {
    // The Windows driver exposes short and long HID++ reports as separate collections.
    std::array<std::unique_ptr<Io>, 2> reads;
    std::array<HANDLE, 2> signals{};
    DWORD count = 0;
    for (const auto& endpoint : endpoints) {
        auto read = std::make_unique<Io>(endpoint->file);
        if (read->BeginRead(endpoint->input)) {
            signals[count] = read->request.hEvent;
            reads[count++] = std::move(read);
        }
    }
    if (!count || !SendBoltReport(endpoints, packet)) return Reply::Timeout;

    const auto deadline = GetTickCount64() + timeout;
    while (GetTickCount64() < deadline) {
        const auto remaining = deadline - GetTickCount64();
        if (remaining > timeout) break;
        const auto signaled = WaitForMultipleObjects(count, signals.data(), FALSE, static_cast<DWORD>(remaining));
        if (signaled >= count) break;
        auto& read = *reads[signaled];
        DWORD bytes = 0;
        if (read.Finish(bytes) && bytes >= 7) {
            const auto result = classify(read.data, bytes);
            if (result != Reply::Timeout) {
                response = read.data;
                return result;
            }
        }
        const auto reader = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& entry) {
            return entry->file == read.file;
        });
        if (!read.BeginRead((*reader)->input)) break;
    }
    return Reply::Timeout;
}

Reply ReadBoltRegister(const Endpoints& endpoints, BYTE subregister, BYTE part,
        std::array<BYTE, 64>& response) {
    return Exchange(endpoints, {0x10, 0xff, 0x83, 0xb5, subregister, part, 0}, 120, response,
        [=](const auto& data, DWORD) {
            if (data[1] != 0xff) return Reply::Timeout;
            if (data[2] == 0x8f && data[3] == 0x83 && data[4] == 0xb5) return Reply::Missing;
            if (data[2] == 0x83 && data[3] == 0xb5 && data[4] == subregister) return Reply::Found;
            return Reply::Timeout;
        });
}

Reply ReadBoltMouse(const Endpoints& endpoints, BYTE slot, BoltMouse& mouse) {
    std::array<BYTE, 64> reply{};
    const auto result = ReadBoltRegister(endpoints, 0x50 + slot, 0, reply);
    if (result != Reply::Found) return result;
    const auto type = reply[5] & 0x0f;
    if (type != 2 && type != 8) return Reply::Missing;
    const USHORT product = static_cast<USHORT>(reply[6] | (reply[7] << 8));
    const DWORD serial = static_cast<DWORD>(reply[8]) |
        (static_cast<DWORD>(reply[9]) << 8) | (static_cast<DWORD>(reply[10]) << 16) |
        (static_cast<DWORD>(reply[11]) << 24);
    if (ReadBoltRegister(endpoints, 0x60 + slot, 1, reply) != Reply::Found || reply[5] != 1)
        return Reply::Missing;
    const auto length = std::min<size_t>(reply[6], 13);
    std::wstring name;
    for (size_t n = 0; n < length && reply[7 + n] >= 32 && reply[7 + n] <= 126; ++n)
        name.push_back(static_cast<wchar_t>(reply[7 + n]));
    if (name.size() != length) return Reply::Missing;
    while (!name.empty() && name.back() == L' ') name.pop_back();
    if (name.empty()) return Reply::Missing;
    mouse = {slot, product, serial, std::move(name), LinkState::Unknown};
    return Reply::Found;
}

LinkState PingBoltMouse(const Endpoints& endpoints, BYTE slot) {
    const BYTE mark = static_cast<BYTE>(GetTickCount64());
    constexpr BYTE ping = 0x1b;
    std::array<BYTE, 64> response{};
    const auto reply = Exchange(endpoints, {0x10, slot, 0, ping, 0, 0, mark}, 250, response,
        [=](const auto& data, DWORD) {
            if (data[1] != slot) return Reply::Timeout;
            if (data[2] == 0 && data[3] == ping && data[6] == mark) return Reply::Found;
            if (data[2] == 0x8f && data[3] == 0 && data[4] == ping) {
                if (data[5] == 0x01) return Reply::Found;
                if (data[5] == 0x04 || data[5] == 0x08 || data[5] == 0x09) return Reply::Missing;
            }
            return Reply::Timeout;
        });
    if (reply == Reply::Found) return LinkState::Online;
    if (reply == Reply::Missing) return LinkState::Offline;
    return LinkState::Unknown;
}

enum class A5Read { Unknown, Offline, Online };

A5Read ReadA5Firmware(HANDLE feature, HANDLE stop, BYTE route) {
    std::array<BYTE, 65> report{};
    report[3] = route;
    report[4] = 16;
    report[6] = 0x81;
    if (!HidD_SetFeature(feature, report.data(), static_cast<ULONG>(report.size())) ||
            WaitForSingleObject(stop, 110) != WAIT_TIMEOUT) return A5Read::Unknown;
    report.fill(0);
    if (!HidD_GetFeature(feature, report.data(), static_cast<ULONG>(report.size())) ||
            report[3] != route || report[5] != 0 || report[6] != 0x81) return A5Read::Unknown;
    if (report[1] == 0xa1 && (report[7] || report[8] || report[9] || report[10])) return A5Read::Online;
    if (route == 2 && report[1] == 0xa4) return A5Read::Offline;
    return A5Read::Unknown;
}

LinkState InitialA5Link(DEVINST receiver, HANDLE stop) {
    const auto feature = OpenReceiver(receiver, ReceiverProtocol::MchoseA5, true);
    if (feature.empty() || ReadA5Firmware(feature.front()->file, stop, 0) != A5Read::Online)
        return LinkState::Unknown;
    const auto reply = ReadA5Firmware(feature.front()->file, stop, 2);
    if (reply == A5Read::Online) return LinkState::Online;
    if (reply == A5Read::Offline) return LinkState::Offline;
    return LinkState::Unknown;
}

void RequestBoltWirelessReports(const Endpoints& endpoints) {
    // Preserve the receiver's existing notification flags and enable its wireless link events.
    std::array<BYTE, 64> flags{};
    const auto result = Exchange(endpoints, {0x10, 0xff, 0x81, 0x00, 0, 0, 0}, 180, flags,
        [](const auto& data, DWORD) {
            if (data[1] == 0xff && data[2] == 0x81 && data[3] == 0x00) return Reply::Found;
            if (data[1] == 0xff && data[2] == 0x8f && data[3] == 0x81 && data[4] == 0x00) return Reply::Missing;
            return Reply::Timeout;
        });
    if (result != Reply::Found || (flags[5] & 0x01)) return;
    std::array<BYTE, 64> ack{};
    Exchange(endpoints, {0x10, 0xff, 0x80, 0x00, flags[4], static_cast<BYTE>(flags[5] | 0x01), flags[6]}, 180, ack,
        [](const auto& data, DWORD) {
            if (data[1] == 0xff && data[2] == 0x80 && data[3] == 0x00) return Reply::Found;
            if (data[1] == 0xff && data[2] == 0x8f && data[3] == 0x80 && data[4] == 0x00) return Reply::Missing;
            return Reply::Timeout;
        });
}

} // namespace

std::vector<BoltMouse> BoltPairedMice(DEVINST receiver, bool readConnection) {
    const auto endpoints = OpenReceiver(receiver);
    if (endpoints.empty()) return {};
    std::vector<BoltMouse> mice;
    for (BYTE slot = 1; slot <= 6; ++slot) {
        BoltMouse mouse{};
        const auto result = ReadBoltMouse(endpoints, slot, mouse);
        if (result == Reply::Timeout) break;
        if (result != Reply::Found) continue;
        if (readConnection) mouse.state = PingBoltMouse(endpoints, slot);
        mice.push_back(std::move(mouse));
    }
    if (readConnection) {
        for (auto& mouse : mice) {
            if (mouse.state != LinkState::Unknown) continue;
            LogEvent(L"Bolt 状态首次读取未确认 · " + mouse.name + L" · 槽位 " +
                std::to_wstring(mouse.slot) + L" · 补查一次");
            mouse.state = PingBoltMouse(endpoints, mouse.slot);
        }
    }
    return mice;
}

std::optional<BoltMouse> BoltPairedMouse(DEVINST receiver, BYTE slot) {
    if (slot < 1 || slot > 6) return std::nullopt;
    const auto endpoints = OpenReceiver(receiver);
    BoltMouse mouse{};
    if (endpoints.empty() || ReadBoltMouse(endpoints, slot, mouse) != Reply::Found)
        return std::nullopt;
    return mouse;
}

std::wstring BoltMouseName(DEVINST receiver) {
    return FormatBoltMouseNames(BoltPairedMice(receiver, false));
}

std::wstring FormatBoltMouseNames(const std::vector<BoltMouse>& mice) {
    std::wstring names;
    for (const auto& mouse : mice) {
        if (!names.empty()) names += L" / ";
        names += mouse.name;
    }
    return names.empty() ? names : L"罗技 " + names + (mice.size() > 1 ? L"（共享接收器）" : L"");
}

struct ReceiverLinkMonitor::State {
    State(DEVINST node, ReceiverProtocol receiver) : endpoints(OpenReceiver(node, receiver)), protocol(receiver), node(node) {}
    ~State() {
        if (stop) SetEvent(stop);
        if (worker.joinable()) worker.join();
        if (stop) CloseHandle(stop);
    }

    void Run(const std::function<void(ReceiverLinkEvent)>& onLink) const {
        std::array<std::unique_ptr<Io>, 2> reads;
        std::array<HANDLE, 3> signals{stop};
        std::array<const Endpoint*, 2> active{};
        DWORD count = 1;
        for (const auto& endpoint : endpoints) {
            auto read = std::make_unique<Io>(endpoint->file);
            if (!read->BeginRead(endpoint->input)) continue;
            signals[count] = read->request.hEvent;
            active[count - 1] = endpoint.get();
            reads[count - 1] = std::move(read);
            ++count;
        }
        if (count == 1) {
            onLink({});
            return;
        }
        if (protocol == ReceiverProtocol::Bolt) {
            // Request current link notifications after the receiver reads have been armed.
            SendBoltReport(endpoints, {0x10, 0xff, 0x80, 0x02, 0x02, 0, 0});
        } else {
            const auto first = InitialA5Link(node, stop);
            if (first != LinkState::Unknown) onLink({1, 0, first});
        }

        while (true) {
            const auto signaled = WaitForMultipleObjects(count, signals.data(), FALSE, INFINITE);
            if (signaled == WAIT_OBJECT_0) return;
            if (signaled >= count) break;
            auto& read = *reads[signaled - 1];
            DWORD bytes = 0;
            if (!read.Finish(bytes)) break;
            const auto& data = read.data;
            if (protocol == ReceiverProtocol::MchoseA5 && bytes == 9 &&
                data[0] == 0x04 && data[1] == 0x06 && data[2] <= 1) {
                onLink({1, 0, data[2] == 1 ? LinkState::Online : LinkState::Offline});
            } else if (protocol == ReceiverProtocol::Bolt && bytes >= 7 &&
                (data[0] == 0x10 || data[0] == 0x11) &&
                data[1] >= 1 && data[1] <= 6 && data[2] == 0x41 && data[3] != 0) {
                const auto product = static_cast<USHORT>(data[5] | (data[6] << 8));
                onLink({data[1], product, (data[4] & 0x40) ? LinkState::Offline : LinkState::Online});
            }
            if (!read.BeginRead(active[signaled - 1]->input)) break;
        }
        onLink({});
    }

    Endpoints endpoints;
    ReceiverProtocol protocol;
    DEVINST node;
    HANDLE stop = nullptr;
    std::thread worker;
};

ReceiverLinkMonitor::ReceiverLinkMonitor() = default;
ReceiverLinkMonitor::~ReceiverLinkMonitor() = default;

bool ReceiverLinkMonitor::Start(DEVINST receiver, ReceiverProtocol protocol, std::function<void(ReceiverLinkEvent)> onLink) {
    state_.reset();
    auto next = std::make_unique<State>(receiver, protocol);
    if (next->endpoints.empty()) return false;
    if (protocol == ReceiverProtocol::Bolt) RequestBoltWirelessReports(next->endpoints);
    next->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!next->stop) return false;
    auto state = next.get();
    try {
        next->worker = std::thread([state, callback = std::move(onLink)] {
            try {
                state->Run(callback);
            } catch (...) {
                callback({});
            }
        });
    } catch (const std::system_error&) {
        return false;
    }
    state_ = std::move(next);
    return true;
}
