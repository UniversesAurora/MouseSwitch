#pragma once
#include "platform.hpp"
#include <cfgmgr32.h>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <optional>

struct BoltMouse {
    BYTE slot;
    USHORT product;
    DWORD serial;
    std::wstring name;
    LinkState state;
};

std::vector<BoltMouse> BoltPairedMice(DEVINST receiver, bool readConnection);
std::optional<BoltMouse> BoltPairedMouse(DEVINST receiver, BYTE slot);
std::wstring BoltMouseName(DEVINST receiver);
std::wstring FormatBoltMouseNames(const std::vector<BoltMouse>& mice);

enum class ReceiverProtocol { Bolt, MchoseA5 };

struct ReceiverLinkEvent {
    BYTE slot = 0;
    USHORT product = 0;
    LinkState state = LinkState::Unknown;
};

class ReceiverLinkMonitor {
public:
    ReceiverLinkMonitor();
    ~ReceiverLinkMonitor();
    bool Start(DEVINST receiver, ReceiverProtocol protocol, std::function<void(ReceiverLinkEvent)> onLink);
private:
    struct State;
    std::unique_ptr<State> state_;
};
