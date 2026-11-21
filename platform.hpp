#pragma once

#include <windows.h>
#include "conditions.hpp"
#include <optional>
#include <string>
#include <vector>

enum class Transport { Unknown, Usb, Bluetooth, Bolt, Mchose, Receiver, Virtual };
struct Mouse {
    std::wstring id;
    std::wstring name;
    Transport transport = Transport::Unknown;
    std::wstring endpoint;
    std::wstring bluetoothAddress;
};

enum class LinkState { Unknown, Offline, Online };
struct MouseSource {
    SourceRef source;
    LinkState state;
    bool reportsEvents;
    std::wstring bluetoothAddress;
    std::wstring bluetoothContainer;
};

enum class MouseState { Enabled, Disabled, Missing, Unavailable, Mixed };
struct MouseStatus {
    MouseState state;
    ULONG node = 0;
    ULONG flags = 0;
    ULONG problem = 0;
};

enum class Action { None, Enable, Disable };
enum class Trigger { Process, MouseLink, Condition };

struct Rule {
    Mouse mouse;
    std::vector<std::wstring> processes;
    Action onStart = Action::None;
    Action onStop = Action::None;
    Trigger trigger = Trigger::Process;
    LinkScope scope = LinkScope::All;
    std::vector<SourceRef> sources;
    Condition condition;
};

struct Config {
    bool automatic = true;
    std::vector<Rule> rules;
};

std::vector<Mouse> ListMice(bool readBoltNames = true);
std::wstring UsbReceiverLocation(const std::wstring& endpoint);
std::wstring ReceiverTitle(const Mouse& mouse);
MouseStatus ReadMouse(const std::wstring& id);
MouseState ReadMouseGroup(const std::wstring& id);
std::wstring ChangeMouseGroup(const std::wstring& id, bool enable);
bool SameMouse(const std::wstring& a, const std::wstring& b);
std::wstring ChangeMouse(const MouseStatus& device, bool enable);
bool EqualName(const std::wstring& a, const std::wstring& b);
std::wstring NormalizeBluetoothAddress(const std::wstring& value);
std::optional<std::vector<std::wstring>> ParseProcesses(std::wstring input);
std::wstring JoinProcesses(const std::vector<std::wstring>& names);

Config LoadConfig();
DWORD SaveConfig(const Config& config);
bool StartupEnabled();
std::wstring SetStartup(bool enabled);
std::wstring ErrorText(DWORD error);
