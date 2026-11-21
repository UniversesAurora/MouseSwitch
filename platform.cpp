#include "platform.hpp"
#include "bolt.hpp"

#include <cfgmgr32.h>
#include <cfg.h>
#include <setupapi.h>
#include <initguid.h>
#include <devpkey.h>
#include <devquery.h>
#include <hidsdi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <sddl.h>
#include <taskschd.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <iterator>
#include <sstream>
#include <cwchar>
#include <iomanip>

namespace {

using Microsoft::WRL::ComPtr;
constexpr GUID appProgramFiles{0x905e63b6, 0xc1bf, 0x494e, {0xb2, 0x9c, 0x65, 0xb7, 0x32, 0xd3, 0xd2, 0x1a}};
constexpr GUID mouseClass{0x4d36e96f, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
constexpr DEVPROPKEY classGuidKey{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 10};
constexpr auto configKey = L"Software\\MouseSwitch";
constexpr auto configValue = L"Settings";
constexpr auto startupArgument = L"--tray";

struct Handle {
    HANDLE value;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

struct DeviceSet {
    HDEVINFO value;
    ~DeviceSet() { if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value); }
};

class Bstr {
public:
    Bstr() = default;
    explicit Bstr(const wchar_t* text) : value_(SysAllocString(text)) {
        if (!value_) throw E_OUTOFMEMORY;
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    ~Bstr() { SysFreeString(value_); }
    operator BSTR() const { return value_; }
    BSTR* out() { return &value_; }
private:
    BSTR value_ = nullptr;
};

void Check(HRESULT hr) {
    if (FAILED(hr)) throw hr;
}

std::wstring DeviceText(DEVINST node, const DEVPROPKEY& key) {
    wchar_t value[512]{};
    ULONG bytes = sizeof(value);
    DEVPROPTYPE type = 0;
    if (CM_Get_DevNode_PropertyW(node, &key, &type,
            reinterpret_cast<PBYTE>(value), &bytes, 0) != CR_SUCCESS ||
            type != DEVPROP_TYPE_STRING) return {};
    return value;
}

bool IsGenericName(const std::wstring& name) {
    constexpr const wchar_t* generic[] = {
        L"HID-compliant mouse", L"HID Mouse", L"HID 兼容鼠标", L"符合 HID 标准的鼠标",
        L"USB Input Device", L"USB Composite Device", L"USB Receiver", L"USB 输入设备",
        L"USB 复合设备", L"Logi Bolt Receiver", L"Logitech USB Input Device", L"Bluetooth HID Device", L"Bluetooth LE Device",
        L"蓝牙 HID 设备", L"蓝牙低功耗设备", L"虚拟 HID 框架(VHF) HID 设备", L"Virtual HID Framework (VHF) HID Device", L"I2C HID Device", L"Mouse", L"鼠标"
    };
    return name.empty() || name.find(L'\\') != name.npos ||
        std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 32; }) ||
        std::any_of(std::begin(generic), std::end(generic), [&](auto value) {
        return _wcsicmp(value, name.c_str()) == 0;
    });
}

std::wstring MouseName(DEVINST node) {
    for (const auto* property : {&DEVPKEY_Device_FriendlyName, &DEVPKEY_Device_BusReportedDeviceDesc,
            &DEVPKEY_NAME, &DEVPKEY_Device_DeviceDesc}) {
        auto name = DeviceText(node, *property);
        if (!IsGenericName(name)) return name;
    }
    return {};
}

std::optional<GUID> DeviceContainer(DEVINST node) {
    GUID container{};
    ULONG bytes = sizeof(container);
    DEVPROPTYPE type = 0;
    constexpr GUID systemContainer{0, 0, 0, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};
    if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ContainerId, &type,
            reinterpret_cast<PBYTE>(&container), &bytes, 0) != CR_SUCCESS ||
            type != DEVPROP_TYPE_GUID || container == GUID{} || container == systemContainer) return {};
    return container;
}

std::wstring ContainerModel(const GUID& container) {
    wchar_t id[40]{};
    if (!StringFromGUID2(container, id, ARRAYSIZE(id))) return {};

    const auto cfgmgr = GetModuleHandleW(L"cfgmgr32.dll");
    if (!cfgmgr) return {};
#pragma warning(suppress: 4191)
    const auto get = reinterpret_cast<decltype(&DevGetObjectProperties)>(
        GetProcAddress(cfgmgr, "DevGetObjectProperties"));
#pragma warning(suppress: 4191)
    const auto release = reinterpret_cast<decltype(&DevFreeObjectProperties)>(
        GetProcAddress(cfgmgr, "DevFreeObjectProperties"));
    if (!get || !release) return {};

    const DEVPROPCOMPKEY requested[] = {
        {DEVPKEY_DeviceContainer_FriendlyName, DEVPROP_STORE_SYSTEM, nullptr},
        {DEVPKEY_DeviceContainer_ModelName, DEVPROP_STORE_SYSTEM, nullptr},
        {DEVPKEY_NAME, DEVPROP_STORE_SYSTEM, nullptr},
    };
    ULONG count = 0;
    const DEVPROPERTY* values = nullptr;
    if (FAILED(get(DevObjectTypeDeviceContainer, id, DevQueryFlagNone, ARRAYSIZE(requested),
            requested, &count, &values))) return {};
    std::wstring name;
    for (ULONG i = 0; i < count; ++i) {
        const auto& value = values[i];
        if (value.Type != DEVPROP_TYPE_STRING || !value.Buffer || value.BufferSize < sizeof(wchar_t)) continue;
        auto text = static_cast<const wchar_t*>(value.Buffer);
        if (text[value.BufferSize / sizeof(wchar_t) - 1] == L'\0' && !IsGenericName(text)) {
            name = text;
            break;
        }
    }
    release(count, values);
    return name;
}

std::wstring HidProduct(const wchar_t* instance) {
    GUID hid{};
    HidD_GetHidGuid(&hid);
    ULONG length = 0;
    if (CM_Get_Device_Interface_List_SizeW(&length, &hid, const_cast<PWSTR>(instance),
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || length <= 1) return {};
    std::vector<wchar_t> paths(length);
    if (CM_Get_Device_Interface_ListW(&hid, const_cast<PWSTR>(instance), paths.data(), length,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) return {};
    for (auto path = paths.data(); *path; path += wcslen(path) + 1) {
        Handle file{CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, 0, nullptr)};
        wchar_t product[256]{};
        if (file.value != INVALID_HANDLE_VALUE && HidD_GetProductString(file.value, product, sizeof(product)) &&
                !IsGenericName(product)) return product;
    }
    return {};
}

DEVINST VirtualMouseParent(DEVINST node) {
    DEVINST parent = 0;
    wchar_t id[MAX_DEVICE_ID_LEN]{};
    if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS ||
            CM_Get_Device_IDW(parent, id, ARRAYSIZE(id), 0) != CR_SUCCESS) return 0;
    return _wcsnicmp(id, L"VHF\\", 4) == 0 || _wcsnicmp(id, L"ROOT\\", 5) == 0 ? parent : 0;
}

bool IsMouseNode(DEVINST node) {
    GUID category{};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(category);
    return CM_Get_DevNode_PropertyW(node, &classGuidKey, &type,
        reinterpret_cast<PBYTE>(&category), &size, 0) == CR_SUCCESS &&
        type == DEVPROP_TYPE_GUID && category == mouseClass;
}

std::vector<std::wstring> MouseChannels(const std::wstring& id) {
    DEVINST node = 0;
    if (id.empty() || CM_Locate_DevNodeW(&node, const_cast<PWSTR>(id.c_str()),
            CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS || !IsMouseNode(node)) return {id};
    const auto parent = VirtualMouseParent(node);
    DEVINST child = 0;
    if (!parent || CM_Get_Child(&child, parent, 0) != CR_SUCCESS) return {id};
    std::vector<std::wstring> children;
    do {
        wchar_t childId[MAX_DEVICE_ID_LEN]{};
        if (IsMouseNode(child) && CM_Get_Device_IDW(child, childId, ARRAYSIZE(childId), 0) == CR_SUCCESS)
            children.emplace_back(childId);
    } while (CM_Get_Sibling(&child, child, 0) == CR_SUCCESS);
    return children.empty() ? std::vector<std::wstring>{id} : children;
}

Mouse DescribeMouse(const std::wstring& id, std::wstring name, DEVINST node, DEVINST virtualParent) {
    Mouse mouse{id, std::move(name)};
    if (virtualParent) {
        mouse.transport = Transport::Virtual;
        return mouse;
    }
    auto current = node;
    for (int depth = 0; depth < 6; ++depth) {
        wchar_t ancestor[MAX_DEVICE_ID_LEN]{};
        if (CM_Get_Device_IDW(current, ancestor, ARRAYSIZE(ancestor), 0) != CR_SUCCESS) break;
        if (_wcsnicmp(ancestor, L"BTH", 3) == 0) {
            if (mouse.transport != Transport::Bluetooth) {
                mouse.transport = Transport::Bluetooth;
                const auto container = DeviceContainer(node);
                wchar_t containerName[40]{};
                if (container && StringFromGUID2(*container, containerName, ARRAYSIZE(containerName)))
                    mouse.endpoint = containerName;
            }
            const auto segment = wcsrchr(ancestor, L'\\');
            if (segment && _wcsnicmp(segment + 1, L"DEV_", 4) == 0 && wcslen(segment + 5) >= 12) {
                mouse.bluetoothAddress = NormalizeBluetoothAddress(std::wstring(segment + 5, 12));
                if (!mouse.bluetoothAddress.empty()) return mouse;
            }
        }
        if (mouse.transport != Transport::Bluetooth &&
            _wcsnicmp(ancestor, L"USB\\VID_", 8) == 0 && !wcsstr(ancestor, L"&MI_")) {
            mouse.endpoint = ancestor;
            auto description = DeviceText(current, DEVPKEY_Device_BusReportedDeviceDesc) + L" " + mouse.name;
            std::transform(description.begin(), description.end(), description.begin(), std::towlower);
            constexpr const wchar_t* wireless[] = {
                L"receiver", L"dongle", L"wireless", L"2.4g", L"接收", L"无线"
            };
            const bool receiver = std::any_of(std::begin(wireless), std::end(wireless), [&](auto marker) {
                return description.find(marker) != description.npos;
            });
            constexpr auto bolt = L"USB\\VID_046D&PID_C548\\";
            if (_wcsnicmp(ancestor, bolt, wcslen(bolt)) == 0) mouse.transport = Transport::Bolt;
            else if (_wcsnicmp(ancestor, L"USB\\VID_2023&PID_F013\\", wcslen(L"USB\\VID_2023&PID_F013\\")) == 0) mouse.transport = Transport::Mchose;
            else if (receiver || IsGenericName(DeviceText(current, DEVPKEY_Device_BusReportedDeviceDesc)))
                mouse.transport = Transport::Receiver;
            else mouse.transport = Transport::Usb;
            return mouse;
        }
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, current, 0) != CR_SUCCESS) break;
        current = parent;
    }
    return mouse;
}

std::wstring CurrentUserSid() {
    Handle token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value))
        throw HRESULT_FROM_WIN32(GetLastError());
    DWORD bytes = 0;
    GetTokenInformation(token.value, TokenUser, nullptr, 0, &bytes);
    if (!bytes) throw HRESULT_FROM_WIN32(GetLastError());
    std::vector<BYTE> data(bytes);
    if (!GetTokenInformation(token.value, TokenUser, data.data(), bytes, &bytes))
        throw HRESULT_FROM_WIN32(GetLastError());
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &sid))
        throw HRESULT_FROM_WIN32(GetLastError());
    std::wstring name(sid);
    LocalFree(sid);
    return name;
}

ComPtr<ITaskService> TaskService() {
    ComPtr<ITaskService> service;
    Check(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(service.GetAddressOf())));
    VARIANT empty{};
    Check(service->Connect(empty, empty, empty, empty));
    return service;
}

std::filesystem::path StartupExecutable() {
    PWSTR base = nullptr;
    Check(SHGetKnownFolderPath(appProgramFiles, 0, nullptr, &base));
    std::filesystem::path path(base);
    CoTaskMemFree(base);
    return path / L"MouseSwitch" / L"MouseSwitch.exe";
}

void InstallStartupExecutable(const std::filesystem::path& destination) {
    std::wstring source(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, source.data(), static_cast<DWORD>(source.size()));
    if (!length || length == source.size()) throw HRESULT_FROM_WIN32(GetLastError());
    source.resize(length);
    if (_wcsicmp(source.c_str(), destination.c_str()) == 0) return;
    auto directory = destination.parent_path();
    if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        throw HRESULT_FROM_WIN32(GetLastError());
    auto attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) throw E_ACCESSDENIED;

    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(directory.c_str(), L"msw", 0, temporary))
        throw HRESULT_FROM_WIN32(GetLastError());
    if (!CopyFileW(source.c_str(), temporary, FALSE) ||
        !MoveFileExW(temporary, destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        auto error = GetLastError();
        DeleteFileW(temporary);
        throw HRESULT_FROM_WIN32(error);
    }
}

std::wstring TaskName(const std::wstring& sid) { return L"MouseSwitch-" + sid; }

} // namespace

std::vector<Mouse> ListMice(bool readBoltNames) {
    std::vector<Mouse> mice;
    std::vector<DEVINST> virtualParents;
    DeviceSet set{SetupDiGetClassDevsW(&mouseClass, nullptr, nullptr, DIGCF_PRESENT)};
    if (set.value == INVALID_HANDLE_VALUE) return mice;
    for (DWORD index = 0; ; ++index) {
        SP_DEVINFO_DATA item{};
        item.cbSize = sizeof(item);
        if (!SetupDiEnumDeviceInfo(set.value, index, &item)) break;
        wchar_t id[MAX_DEVICE_ID_LEN]{};
        if (!SetupDiGetDeviceInstanceIdW(set.value, &item, id, ARRAYSIZE(id), nullptr)) continue;
        const auto virtualParent = VirtualMouseParent(item.DevInst);
        if (virtualParent && std::find(virtualParents.begin(), virtualParents.end(), virtualParent) != virtualParents.end())
            continue;
        if (virtualParent) virtualParents.push_back(virtualParent);
        auto name = MouseName(item.DevInst);
        auto node = item.DevInst;
        const auto container = DeviceContainer(node);
        for (int depth = 0; name.empty() && depth < 3; ++depth) {
            DEVINST parent = 0;
            if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) break;
            wchar_t parentId[MAX_DEVICE_ID_LEN]{};
            if (CM_Get_Device_IDW(parent, parentId, ARRAYSIZE(parentId), 0) != CR_SUCCESS) break;
            const auto parentContainer = DeviceContainer(parent);
            if (container && (!parentContainer || *container != *parentContainer)) break;
            constexpr auto bolt = L"USB\\VID_046D&PID_C548\\";
            if (_wcsnicmp(parentId, bolt, wcslen(bolt)) == 0) {
                if (readBoltNames) name = BoltMouseName(parent);
                if (name.empty()) name = L"罗技 Logi Bolt（接收器鼠标通道）";
                break;
            }
            if (_wcsnicmp(parentId, L"USB\\ROOT_HUB", 12) == 0 ||
                _wcsnicmp(parentId, L"HTREE\\", 6) == 0 ||
                _wcsnicmp(parentId, L"PCI\\", 4) == 0) break;
            name = MouseName(parent);
            node = parent;
        }
        if (name.empty() && container) name = ContainerModel(*container);
        if (name.empty()) name = HidProduct(id);
        if (name.empty()) name = L"未报告型号的鼠标";
        else if (virtualParent) name += L"（虚拟鼠标）";
        mice.push_back(DescribeMouse(id, std::move(name), item.DevInst, virtualParent));
    }
    std::sort(mice.begin(), mice.end(), [](const Mouse& a, const Mouse& b) {
        const auto byName = _wcsicmp(a.name.c_str(), b.name.c_str());
        return byName != 0 ? byName < 0 : _wcsicmp(a.id.c_str(), b.id.c_str()) < 0;
    });
    return mice;
}

std::wstring UsbReceiverLocation(const std::wstring& endpoint) {
    if (endpoint.empty()) return {};
    DEVINST receiver = 0;
    if (CM_Locate_DevNodeW(&receiver, const_cast<PWSTR>(endpoint.c_str()), CM_LOCATE_DEVNODE_NORMAL)
            != CR_SUCCESS) return {};
    const auto location = DeviceText(receiver, DEVPKEY_Device_LocationInfo);
    unsigned port = 0, hub = 0;
    if (swscanf_s(location.c_str(), L"Port_#%u.Hub_#%u", &port, &hub) != 2 || port == 0) return {};
    return L"USB " + std::to_wstring(hub) + L"-" + std::to_wstring(port);
}

std::wstring ReceiverTitle(const Mouse& mouse) {
    std::wstring name;
    switch (mouse.transport) {
    case Transport::Bolt:
        name = L"Logi Bolt 接收器";
        break;
    case Transport::Mchose:
    case Transport::Receiver: {
        DEVINST receiver = 0;
        if (!mouse.endpoint.empty() &&
            CM_Locate_DevNodeW(&receiver, const_cast<PWSTR>(mouse.endpoint.c_str()), CM_LOCATE_DEVNODE_NORMAL)
                == CR_SUCCESS) name = MouseName(receiver);
        if (name.empty()) name = mouse.name;
        if (name.find(L"接收器") == name.npos) name += L" 接收器";
        break;
    }
    default:
        return {};
    }
    const auto location = UsbReceiverLocation(mouse.endpoint);
    if (!location.empty()) name += L" · " + location;
    return name;
}

bool EqualName(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring NormalizeBluetoothAddress(const std::wstring& value) {
    std::wstring address;
    for (auto c : value) {
        if (c == L':' || c == L'-') continue;
        if (c >= L'A' && c <= L'F') c = static_cast<wchar_t>(c + L'a' - L'A');
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return {};
        address.push_back(c);
    }
    return address.size() == 12 ? address : std::wstring{};
}

MouseStatus ReadMouse(const std::wstring& id) {
    DEVINST node = 0;
    if (id.empty() || CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL)
            != CR_SUCCESS) return {MouseState::Missing};
    if (!IsMouseNode(node)) return {MouseState::Unavailable};
    ULONG flags = 0, problem = 0;
    if (CM_Get_DevNode_Status(&flags, &problem, node, 0) != CR_SUCCESS)
        return {MouseState::Unavailable};
    if ((flags & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED)
        return {MouseState::Disabled, node, flags, problem};
    if ((flags & DN_STARTED) && !(flags & DN_HAS_PROBLEM))
        return {MouseState::Enabled, node, flags, 0};
    return {MouseState::Unavailable, node, flags, problem};
}

std::wstring ChangeMouse(const MouseStatus& device, bool enable) {
    if ((enable && device.state == MouseState::Enabled) ||
        (!enable && device.state == MouseState::Disabled)) return {};
    if (device.state != MouseState::Enabled && device.state != MouseState::Disabled)
        return L"目标鼠标未连接，或 Windows 未报告可操作的设备状态。";
    if (!enable && !(device.flags & DN_DISABLEABLE))
        return L"Windows 报告该鼠标当前无法禁用。";
    CONFIGRET result = enable ? CM_Enable_DevNode(device.node, 0)
        : CM_Disable_DevNode(device.node, CM_DISABLE_UI_NOT_OK | CM_DISABLE_PERSIST);
    if (result == CR_SUCCESS) return {};
    const auto win32 = CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE);
    std::wostringstream message;
    message << ErrorText(win32) << L"（配置管理器 0x" << std::hex << result << L"）";
    return message.str();
}

bool SameMouse(const std::wstring& a, const std::wstring& b) {
    if (EqualName(a, b)) return true;
    const auto channels = MouseChannels(a);
    return std::any_of(channels.begin(), channels.end(), [&](const auto& channel) {
        return EqualName(channel, b);
    });
}

MouseState ReadMouseGroup(const std::wstring& id) {
    auto channels = MouseChannels(id);
    const auto first = ReadMouse(channels.front()).state;
    for (size_t i = 1; i < channels.size(); ++i) {
        const auto state = ReadMouse(channels[i]).state;
        if (state == first) continue;
        if ((state == MouseState::Enabled || state == MouseState::Disabled) &&
            (first == MouseState::Enabled || first == MouseState::Disabled)) return MouseState::Mixed;
        return MouseState::Unavailable;
    }
    return first;
}

std::wstring ChangeMouseGroup(const std::wstring& id, bool enable) {
    std::vector<std::wstring> changed;
    for (const auto& channel : MouseChannels(id)) {
        const auto state = ReadMouse(channel);
        if (state.state == (enable ? MouseState::Enabled : MouseState::Disabled)) continue;
        auto error = ChangeMouse(state, enable);
        if (!error.empty()) {
            for (const auto& prior : changed) {
                auto rollback = ChangeMouse(ReadMouse(prior), !enable);
                if (!rollback.empty()) error += L"\n恢复通道时出错。 " + rollback;
            }
            return error;
        }
        changed.push_back(channel);
    }
    return {};
}

std::optional<std::vector<std::wstring>> ParseProcesses(std::wstring input) {
    for (auto& c : input) if (c == L';' || c == L'；' || c == L'，' || c == L'\r' || c == L'\n') c = L',';
    std::wistringstream stream(input);
    std::vector<std::wstring> names;
    std::wstring entry;
    while (std::getline(stream, entry, L',')) {
        auto begin = entry.find_first_not_of(L" \t");
        if (begin == entry.npos) continue;
        auto end = entry.find_last_not_of(L" \t");
        entry = entry.substr(begin, end - begin + 1);
        if (entry.find_first_of(L"\\/:*?\"<>|") != entry.npos ||
            std::any_of(entry.begin(), entry.end(), [](wchar_t c) { return c < 32; })) return std::nullopt;
        if (entry.size() < 4 || _wcsicmp(entry.c_str() + entry.size() - 4, L".exe") != 0)
            entry += L".exe";
        if (entry.size() <= 4 || entry.size() >= MAX_PATH) return std::nullopt;
        if (std::none_of(names.begin(), names.end(), [&](const auto& name) {
                return _wcsicmp(name.c_str(), entry.c_str()) == 0;
            })) names.push_back(std::move(entry));
    }
    return names;
}

std::wstring JoinProcesses(const std::vector<std::wstring>& names) {
    std::wstring text;
    for (const auto& name : names) {
        if (!text.empty()) text += L", ";
        text += name;
    }
    return text;
}

Config LoadConfig() {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, configKey, configValue, RRF_RT_REG_MULTI_SZ,
            nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes > 65536) return {};
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2, L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, configKey, configValue, RRF_RT_REG_MULTI_SZ,
            nullptr, buffer.data(), &bytes) != ERROR_SUCCESS) return {};
    std::vector<std::wstring> items;
    for (const wchar_t* current = buffer.data(); *current; ) {
        items.emplace_back(current);
        current += items.back().size() + 1;
    }
    if (items.size() < 2) return {};

    const auto parseAction = [](const std::wstring& value) {
        if (value == L"1") return Action::Enable;
        if (value == L"2") return Action::Disable;
        return Action::None;
    };

    Config config;
    if (items[0] == L"1") {
        if (items.size() < 5) return {};
        config.automatic = items[3] == L"1";
        config.rules.push_back({{items[1], items[2]},
            std::vector<std::wstring>(items.begin() + 4, items.end()), Action::Enable, Action::Disable});
        return config;
    }
    config.automatic = items[1] == L"1";
    if (items[0] == L"2" && (items.size() - 2) % 5 == 0) {
        for (size_t i = 2; i < items.size(); i += 5) {
            auto names = ParseProcesses(items[i + 4]);
            if (names && !names->empty()) {
                config.rules.push_back({{items[i], items[i + 1]}, std::move(*names),
                    parseAction(items[i + 2]), parseAction(items[i + 3])});
            }
        }
        return config;
    }
    const bool hasConditions = items[0] == L"5";
    const bool hasTargetIdentity = hasConditions || items[0] == L"4";
    const size_t fields = hasTargetIdentity ? 10 : 7;
    if ((!hasTargetIdentity && items[0] != L"3") || (items.size() - 2) % fields != 0) return {};
    for (size_t i = 2; i < items.size(); i += fields) {
        Rule rule{{items[i], items[i + 1]}, {}, parseAction(items[i + 2]), parseAction(items[i + 3])};
        if (hasTargetIdentity) {
            auto& mouse = rule.mouse;
            const auto& encoding = items[i + 7];
            if (encoding.size() == 1 && encoding.front() >= L'0' &&
                encoding.front() <= L'0' + static_cast<int>(Transport::Virtual))
                mouse.transport = static_cast<Transport>(encoding.front() - L'0');
            if (items[i + 8] != L"-") mouse.endpoint = items[i + 8];
            if (items[i + 9] != L"-") mouse.bluetoothAddress = NormalizeBluetoothAddress(items[i + 9]);
        }
        if (items[i + 4] == L"0") {
            auto names = ParseProcesses(items[i + 6]);
            if (!names || names->empty()) continue;
            rule.processes = std::move(*names);
        } else if (items[i + 4] == L"1") {
            rule.trigger = Trigger::MouseLink;
            if (items[i + 5] == L"1") rule.scope = LinkScope::Include;
            else if (items[i + 5] == L"2") rule.scope = LinkScope::Exclude;
            if (items[i + 6] != L"-") {
                std::wistringstream list(items[i + 6]);
                SourceRef source;
                while (list >> std::quoted(source.id) >> std::quoted(source.name)) {
                    if (!source.id.empty()) rule.sources.push_back(std::move(source));
                }
            }
            if (rule.scope == LinkScope::Include && rule.sources.empty()) continue;
        } else if (hasConditions && items[i + 4] == L"2") {
            auto condition = DeserializeCondition(items[i + 6]);
            if (!condition) continue;
            rule.trigger = Trigger::Condition;
            rule.condition = std::move(*condition);
        } else continue;
        config.rules.push_back(std::move(rule));
    }
    return config;
}

DWORD SaveConfig(const Config& config) {
    std::wstring data;
    const auto append = [&](const std::wstring& item) { data.append(item).push_back(L'\0'); };
    append(L"5");
    append(config.automatic ? L"1" : L"0");
    for (const auto& rule : config.rules) {
        append(rule.mouse.id);
        append(rule.mouse.name);
        append(std::to_wstring(static_cast<int>(rule.onStart)));
        append(std::to_wstring(static_cast<int>(rule.onStop)));
        append(std::to_wstring(static_cast<int>(rule.trigger)));
        append(std::to_wstring(static_cast<int>(rule.scope)));
        if (rule.trigger == Trigger::Process) append(JoinProcesses(rule.processes));
        else if (rule.trigger == Trigger::Condition) append(SerializeCondition(rule.condition));
        else if (rule.sources.empty()) append(L"-");
        else {
            std::wostringstream payload;
            for (const auto& source : rule.sources)
                payload << std::quoted(source.id) << L' ' << std::quoted(source.name) << L' ';
            append(payload.str());
        }
        // The target may be offline when the next session starts.
        append(std::to_wstring(static_cast<int>(rule.mouse.transport)));
        append(rule.mouse.endpoint.empty() ? L"-" : rule.mouse.endpoint);
        append(rule.mouse.bluetoothAddress.empty() ? L"-" : rule.mouse.bluetoothAddress);
    }
    const auto bytes = (data.size() + 1) * sizeof(wchar_t);
    if (bytes > 65536) return ERROR_BUFFER_OVERFLOW;
    return RegSetKeyValueW(HKEY_CURRENT_USER, configKey, configValue, REG_MULTI_SZ,
        data.c_str(), static_cast<DWORD>(bytes));
}

bool StartupEnabled() {
    try {
        auto service = TaskService();
        auto user = CurrentUserSid();
        ComPtr<ITaskFolder> folder;
        Check(service->GetFolder(Bstr(L"\\"), folder.GetAddressOf()));
        ComPtr<IRegisteredTask> task;
        Check(folder->GetTask(Bstr(TaskName(user).c_str()), task.GetAddressOf()));
        VARIANT_BOOL enabled = VARIANT_FALSE;
        Check(task->get_Enabled(&enabled));
        return enabled == VARIANT_TRUE;
    } catch (HRESULT) {
        return false;
    }
}

std::wstring SetStartup(bool enabled) {
    try {
        auto user = CurrentUserSid();
        auto service = TaskService();
        ComPtr<ITaskFolder> folder;
        Check(service->GetFolder(Bstr(L"\\"), folder.GetAddressOf()));
        Bstr name(TaskName(user).c_str());
        if (!enabled) {
            auto result = folder->DeleteTask(name, 0);
            if (result != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) Check(result);
            return {};
        }

        auto destination = StartupExecutable();
        ComPtr<ITaskDefinition> definition;
        Check(service->NewTask(0, definition.GetAddressOf()));
        Bstr userId(user.c_str());
        ComPtr<IPrincipal> principal;
        Check(definition->get_Principal(principal.GetAddressOf()));
        Check(principal->put_UserId(userId));
        Check(principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN));
        Check(principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST));

        ComPtr<ITaskSettings> settings;
        Check(definition->get_Settings(settings.GetAddressOf()));
        Check(settings->put_ExecutionTimeLimit(Bstr(L"PT0S")));
        Check(settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE));
        Check(settings->put_StopIfGoingOnBatteries(VARIANT_FALSE));
        Check(settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW));

        ComPtr<ITriggerCollection> triggers;
        Check(definition->get_Triggers(triggers.GetAddressOf()));
        ComPtr<ITrigger> trigger;
        Check(triggers->Create(TASK_TRIGGER_LOGON, trigger.GetAddressOf()));
        ComPtr<ILogonTrigger> logon;
        Check(trigger.As(&logon));
        Check(logon->put_UserId(userId));

        ComPtr<IActionCollection> actions;
        Check(definition->get_Actions(actions.GetAddressOf()));
        ComPtr<IAction> action;
        Check(actions->Create(TASK_ACTION_EXEC, action.GetAddressOf()));
        ComPtr<IExecAction> exec;
        Check(action.As(&exec));
        Check(exec->put_Path(Bstr(destination.c_str())));
        Check(exec->put_Arguments(Bstr(startupArgument)));
        Check(exec->put_WorkingDirectory(Bstr(destination.parent_path().c_str())));

        InstallStartupExecutable(destination);
        VARIANT identity{};
        identity.vt = VT_BSTR;
        identity.bstrVal = userId;
        VARIANT empty{};
        ComPtr<IRegisteredTask> task;
        Check(folder->RegisterTaskDefinition(name, definition.Get(), TASK_CREATE_OR_UPDATE, identity,
            empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, task.GetAddressOf()));
        return {};
    } catch (HRESULT error) {
        std::wostringstream message;
        message << ErrorText(static_cast<DWORD>(error)) << L"（0x" << std::hex
                << static_cast<DWORD>(error) << L"）";
        return message.str();
    }
}

std::wstring ErrorText(DWORD error) {
    LPWSTR text = nullptr;
    DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);
    if (!length) return L"Windows 错误 " + std::to_wstring(error);
    std::wstring result(text, length);
    LocalFree(text);
    auto end = result.find_last_not_of(L"\r\n ");
    if (end != result.npos) result.resize(end + 1);
    return result;
}
