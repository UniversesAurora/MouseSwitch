#include "presence.hpp"
#include "bolt.hpp"
#include "diagnostics.hpp"

#include <roapi.h>
#include <objbase.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <algorithm>
#include <mutex>
#include <variant>

namespace {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Enumeration;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Foundation::Collections;

constexpr auto stateProperty = L"System.Devices.Aep.IsConnected";
constexpr auto addressProperty = L"System.Devices.Aep.DeviceAddress";
constexpr auto containerProperty = L"System.Devices.ContainerId";
constexpr auto endpointContainerProperty = L"System.Devices.Aep.ContainerId";
constexpr auto btPrefix = L"bt:";
constexpr auto usbPrefix = L"usb:";
constexpr auto boltPrefix = L"bolt:";
constexpr auto radioPrefix = L"radio:";

struct BluetoothUpdate {
    std::wstring id;
    std::wstring name;
    std::optional<LinkState> state;
    bool initialComplete = false;
    bool removed = false;
    bool failed = false;
    std::wstring address;
    std::wstring container;
};

struct ReceiverUpdate {
    std::wstring receiver;
    UINT generation;
    ReceiverLinkEvent event;
};

using Update = std::variant<BluetoothUpdate, ReceiverUpdate>;

struct Inbox {
    Inbox(HWND window, UINT message) : window(window), message(message) {}

    void Notify(Update update) noexcept {
        try {
            std::lock_guard lock(mutex);
            if (!window) return;
            updates.push_back(std::move(update));
            if (!posted) posted = PostMessageW(window, message, 0, 0) != FALSE;
        } catch (...) {
        }
    }

    std::vector<Update> Drain() {
        std::lock_guard lock(mutex);
        std::vector<Update> pending;
        pending.swap(updates);
        posted = false;
        return pending;
    }

    void Close() {
        std::lock_guard lock(mutex);
        window = nullptr;
        updates.clear();
    }

    std::mutex mutex;
    HWND window;
    UINT message;
    bool posted = false;
    std::vector<Update> updates;
};

using BluetoothProperties = IMapView<winrt::hstring, winrt::Windows::Foundation::IInspectable>;

IPropertyValue BluetoothProperty(const BluetoothProperties& properties, const wchar_t* key) {
    if (!properties.HasKey(key)) return nullptr;
    return properties.Lookup(key).try_as<IPropertyValue>();
}

std::wstring BluetoothAddress(const BluetoothProperties& properties) {
    const auto value = BluetoothProperty(properties, addressProperty);
    if (!value || value.Type() != PropertyType::String) return {};
    return NormalizeBluetoothAddress(std::wstring(value.GetString()));
}

std::wstring BluetoothContainer(const BluetoothProperties& properties) {
    for (const auto* property : {containerProperty, endpointContainerProperty}) {
        const auto value = BluetoothProperty(properties, property);
        if (!value || value.Type() != PropertyType::Guid) continue;
        const auto projected = value.GetGuid();
        const GUID guid{projected.Data1, projected.Data2, projected.Data3,
            {projected.Data4[0], projected.Data4[1], projected.Data4[2], projected.Data4[3],
             projected.Data4[4], projected.Data4[5], projected.Data4[6], projected.Data4[7]}};
        wchar_t text[40]{};
        if (StringFromGUID2(guid, text, ARRAYSIZE(text))) return text;
    }
    return {};
}

std::optional<LinkState> ReadBluetooth(const IMapView<winrt::hstring, winrt::Windows::Foundation::IInspectable>& properties) {

    const auto value = BluetoothProperty(properties, stateProperty);
    if (!properties.HasKey(stateProperty)) return std::nullopt;
    if (!value || value.Type() != PropertyType::Boolean) return LinkState::Unknown;
    return value.GetBoolean() ? LinkState::Online : LinkState::Offline;
}

bool Locate(const std::wstring& id, DEVINST& handle) {
    return CM_Locate_DevNodeW(&handle, const_cast<PWSTR>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}

bool Prefixed(const std::wstring& str, const wchar_t* prefix) {
    return str.compare(0, wcslen(prefix), prefix) == 0;
}

std::wstring PhysicalId(const std::wstring& key, const wchar_t* prefix) {
    auto value = key.substr(wcslen(prefix));
    return value.substr(0, value.find(L'|'));
}

std::wstring BoltKey(const std::wstring& receiver, const BoltMouse& mouse) {
    return boltPrefix + receiver + L"|" + std::to_wstring(mouse.product) + L"|" +
        std::to_wstring(mouse.serial) + L"|" + std::to_wstring(mouse.slot);
}

bool Contains(const std::vector<SourceRef>& list, const std::wstring& id) {
    return std::any_of(list.begin(), list.end(), [&](const auto& item) { return EqualName(item.id, id); });
}

struct Receiver {
    std::wstring id;
    UINT generation;
    std::vector<BoltMouse> mice;
    std::unique_ptr<ReceiverLinkMonitor> watcher;
    ReceiverProtocol protocol;
};

} // namespace

struct PresenceMonitor::State {
    State(HWND window, UINT message) : inbox(std::make_shared<Inbox>(window, message)) {}
    ~State() {
        inbox->Close();
        receivers.clear();
        if (bluetooth) {
            try {
                const auto status = bluetooth.Status();
                if (status == DeviceWatcherStatus::Started || status == DeviceWatcherStatus::EnumerationCompleted)
                    bluetooth.Stop();
            } catch (const winrt::hresult_error&) {
            }
            bluetooth = nullptr;
        }
        if (roStarted) RoUninitialize();
    }

    void StartBluetooth() {
        roStarted = SUCCEEDED(RoInitialize(RO_INIT_SINGLETHREADED));
        if (!roStarted) {
            btComplete = true;
            btFailed = true;
            return;
        }
        try {
            const auto mouse = BluetoothLEAppearance::FromParts(
                BluetoothLEAppearanceCategories::HumanInterfaceDevice(), BluetoothLEAppearanceSubcategories::Mouse());
            const auto le = BluetoothLEDevice::GetDeviceSelectorFromAppearance(mouse);
            const auto classic = BluetoothDevice::GetDeviceSelectorFromClassOfDevice(
                BluetoothClassOfDevice::FromRawValue(0x0580));
            const auto combined = BluetoothDevice::GetDeviceSelectorFromClassOfDevice(
                BluetoothClassOfDevice::FromRawValue(0x05c0));
            const auto filter = L"((" + std::wstring(le) + L") OR (" + std::wstring(classic) +
                L") OR (" + std::wstring(combined) + L")) AND System.Devices.Aep.IsPaired:=System.StructuredQueryType.Boolean#True";

            bluetooth = DeviceInformation::CreateWatcher(filter,
                winrt::single_threaded_vector<winrt::hstring>({stateProperty, addressProperty, containerProperty, endpointContainerProperty}),
                DeviceInformationKind::AssociationEndpoint);
            bluetooth.Added([queue = inbox](const DeviceWatcher&, const DeviceInformation& device) {
                try {
                    const auto properties = device.Properties();
                    BluetoothUpdate update{std::wstring(device.Id()), std::wstring(device.Name()),
                        ReadBluetooth(properties)};
                    update.address = BluetoothAddress(properties);
                    update.container = BluetoothContainer(properties);
                    queue->Notify(std::move(update));
                } catch (const winrt::hresult_error&) {
                }
            });
            bluetooth.Updated([queue = inbox](const DeviceWatcher&, const DeviceInformationUpdate& device) {
                try {
                    const auto properties = device.Properties();
                    BluetoothUpdate update{std::wstring(device.Id()), {}, ReadBluetooth(properties)};
                    update.address = BluetoothAddress(properties);
                    update.container = BluetoothContainer(properties);
                    if (update.state || !update.address.empty() || !update.container.empty())
                        queue->Notify(std::move(update));
                } catch (const winrt::hresult_error&) {
                }
            });
            bluetooth.Removed([queue = inbox](const DeviceWatcher&, const DeviceInformationUpdate& device) {
                queue->Notify(BluetoothUpdate{std::wstring(device.Id()), {}, LinkState::Offline, false, true});
            });
            bluetooth.EnumerationCompleted([queue = inbox](const DeviceWatcher&, const winrt::Windows::Foundation::IInspectable&) {
                queue->Notify(BluetoothUpdate{{}, {}, {}, true});
            });
            bluetooth.Stopped([queue = inbox](const DeviceWatcher&, const winrt::Windows::Foundation::IInspectable&) {
                queue->Notify(BluetoothUpdate{{}, {}, LinkState::Unknown, false, false, true});
            });
            bluetooth.Start();
        } catch (const winrt::hresult_error&) {
            btComplete = true;
            btFailed = true;
        }
    }

    auto Find(const std::wstring& id) {
        return std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
            return EqualName(item.source.id, id);
        });
    }
    auto Find(const std::wstring& id) const {
        return std::find_if(sources.cbegin(), sources.cend(), [&](const auto& item) {
            return EqualName(item.source.id, id);
        });
    }

    void SetState(MouseSource& item, LinkState state, bool reportsEvents) {
        if (item.state == state && item.reportsEvents == reportsEvents) return;
        item.state = state;
        item.reportsEvents = reportsEvents;
        LogEvent(L"连接 · " + item.source.name + L" · " + LinkStateLabel(item));
    }

    MouseSource& Set(std::wstring id, std::wstring name, LinkState state, bool reportsEvents) {
        auto item = Find(id);
        if (item == sources.end()) {
            sources.push_back({{std::move(id), std::move(name)}, state, reportsEvents});
            const auto& added = sources.back();
            LogEvent(L"发现鼠标 · " + added.source.name + L" · " + LinkStateLabel(added));
            return sources.back();
        }
        if (!name.empty()) item->source.name = std::move(name);
        SetState(*item, state, reportsEvents);
        return *item;
    }

    void SetBoltMouse(const Receiver& receiver, const BoltMouse& mouse, LinkState state,
            const std::wstring& location) {
        const auto label = location.empty() ? L"（Bolt）" : L"（Bolt " + location + L"）";
        Set(BoltKey(receiver.id, mouse), L"罗技 " + mouse.name + label, state, receiver.watcher != nullptr);
    }

    void SetBolt(Receiver& receiver, LinkState state, bool overwrite) {
        const auto location = UsbReceiverLocation(receiver.id);
        for (const auto& mouse : receiver.mice)
            SetBoltMouse(receiver, mouse, overwrite ? state : mouse.state, location);
    }

    void UpdateReceiver(const ReceiverUpdate& update) {
        auto receiver = std::find_if(receivers.begin(), receivers.end(), [&](const auto& item) {
            return item.generation == update.generation && EqualName(item.id, update.receiver);
        });
        if (receiver == receivers.end()) return;
        if (receiver->protocol == ReceiverProtocol::MchoseA5) {
            if (!update.event.slot) LogEvent(L"迈从接收器连接监听已中断");
            Set(radioPrefix + receiver->id, {}, update.event.state, update.event.slot != 0);
            return;
        }
        if (!update.event.slot) {
            LogEvent(L"Bolt 连接监听已中断 · " + UsbReceiverLocation(receiver->id));
            SetBolt(*receiver, LinkState::Unknown, true);
            return;
        }
        const auto location = UsbReceiverLocation(receiver->id);
        LogEvent(L"Bolt 通知 · " + location + L" · 槽位 " +
            std::to_wstring(update.event.slot) + (update.event.state == LinkState::Online ? L" · 在线" : L" · 离线"));
        auto& mice = receiver->mice;
        auto paired = std::lower_bound(mice.begin(), mice.end(), update.event.slot,
            [](const auto& mouse, BYTE slot) { return mouse.slot < slot; });
        const bool knownSlot = paired != mice.end() && paired->slot == update.event.slot;
        if (!knownSlot || paired->product != update.event.product) {
            // A receiver also reports other devices. A notice can only update its own slot.
            DEVINST node = 0;
            if (!Locate(receiver->id, node)) return;
            auto mouse = BoltPairedMouse(node, update.event.slot);
            if (!mouse || mouse->product != update.event.product) {
                LogEvent(L"Bolt 通知未匹配到鼠标 · " + location + L" · 槽位 " + std::to_wstring(update.event.slot));
                return;
            }
            if (knownSlot) {
                SetBoltMouse(*receiver, *paired, LinkState::Offline, location);
                *paired = std::move(*mouse);
            } else {
                paired = mice.insert(paired, std::move(*mouse));
            }
            const auto fallback = Find(boltPrefix + receiver->id + L"|unknown");
            if (fallback != sources.end()) sources.erase(fallback);
        }
        paired->state = update.event.state;
        SetBoltMouse(*receiver, *paired, paired->state, location);
    }

    void UpdateBluetooth(const BluetoothUpdate& event) {
        if (event.initialComplete) {
            btComplete = true;
            return;
        }
        if (event.failed) {
            btComplete = true;
            btFailed = true;
            LogEvent(L"蓝牙连接监听已中断");
            for (auto& item : sources)
                if (Prefixed(item.source.id, btPrefix)) SetState(item, LinkState::Unknown, item.reportsEvents);
            return;
        }
        auto id = btPrefix + event.id;
        auto existing = Find(id);
        if (event.name.empty() && existing == sources.end()) return;
        auto& item = Set(std::move(id), event.name.empty() ? L"" : event.name + L"（蓝牙）",
            event.state.value_or(existing == sources.end() ? LinkState::Unknown : existing->state), true);
        if (!event.address.empty()) item.bluetoothAddress = event.address;
        if (!event.container.empty()) item.bluetoothContainer = event.container;
    }

    void Refresh() {
        for (auto it = receivers.begin(); it != receivers.end(); ) {
            DEVINST dev = 0;
            if (Locate(it->id, dev)) {
                ++it;
                continue;
            }
            if (it->protocol == ReceiverProtocol::MchoseA5) {
                Set(radioPrefix + it->id, {}, LinkState::Offline, true);
                it = receivers.erase(it);
                continue;
            }
            SetBolt(*it, LinkState::Offline, true);
            Set(boltPrefix + it->id + L"|unknown", {}, LinkState::Offline, true);
            it = receivers.erase(it);
        }
        for (auto& item : sources) {
            const auto& key = item.source.id;
            if (!Prefixed(key, usbPrefix) && !Prefixed(key, radioPrefix)) continue;
            const bool usb = Prefixed(key, usbPrefix);
            DEVINST node = 0;
            const bool connected = Locate(PhysicalId(key, usb ? usbPrefix : radioPrefix), node);
            if (!connected) SetState(item, LinkState::Offline, item.reportsEvents);
            else if (usb) SetState(item, LinkState::Online, item.reportsEvents);
        }

        auto mice = ListMice(false);
        for (const auto& mouse : mice) {
            auto known = std::find_if(targets.begin(), targets.end(), [&](const auto& target) {
                return EqualName(target.id, mouse.id);
            });
            if (known == targets.end()) targets.push_back(mouse);
            else *known = mouse;
            switch (mouse.transport) {
            case Transport::Usb:
                Set(usbPrefix + mouse.endpoint, mouse.name, LinkState::Online, true);
                break;
            case Transport::Receiver:
                Set(radioPrefix + mouse.endpoint, mouse.name, LinkState::Unknown, false);
                break;
            case Transport::Unknown:
                Set(L"unknown:" + mouse.id, mouse.name, LinkState::Unknown, false);
                break;
            case Transport::Mchose:
            case Transport::Bolt: {
                if (std::any_of(receivers.begin(), receivers.end(), [&](const auto& item) {
                        return EqualName(item.id, mouse.endpoint);
                    })) break;
                DEVINST node = 0;
                if (!Locate(mouse.endpoint, node)) break;
                const auto generation = ++nextReceiver;
                const auto protocol = mouse.transport == Transport::Bolt ? ReceiverProtocol::Bolt : ReceiverProtocol::MchoseA5;
                auto watcher = std::make_unique<ReceiverLinkMonitor>();
                if (!watcher->Start(node, protocol, [queue = inbox, id = mouse.endpoint, generation](ReceiverLinkEvent event) {
                        queue->Notify(ReceiverUpdate{id, generation, event});
                    })) {
                    LogEvent(L"无线接收器连接监听启动失败 · " + mouse.name + L" · " + UsbReceiverLocation(mouse.endpoint));
                    watcher.reset();
                }
                if (protocol == ReceiverProtocol::MchoseA5) {
                    const auto location = UsbReceiverLocation(mouse.endpoint);
                    Set(radioPrefix + mouse.endpoint,
                        location.empty() ? mouse.name : mouse.name + L"（" + location + L"）",
                        LinkState::Unknown, watcher != nullptr);
                    receivers.push_back({mouse.endpoint, generation, {}, std::move(watcher), protocol});
                    break;
                }
                receivers.push_back({mouse.endpoint, generation, BoltPairedMice(node, true), std::move(watcher), protocol});
                auto& added = receivers.back();
                const auto fallback = boltPrefix + mouse.endpoint + L"|unknown";
                if (added.mice.empty() || !added.watcher) {
                    Set(fallback, L"罗技 Bolt 配对鼠标", LinkState::Unknown, false);
                    SetBolt(added, LinkState::Unknown, true);
                } else {
                    const auto old = Find(fallback);
                    if (old != sources.end()) sources.erase(old);
                    SetBolt(added, LinkState::Unknown, false);
                }
                break;
            }
            case Transport::Bluetooth:
            case Transport::Virtual:
                break;
            }
        }
        std::sort(sources.begin(), sources.end(), [](const auto& a, const auto& b) {
            return _wcsicmp(a.source.name.c_str(), b.source.name.c_str()) < 0;
        });
    }

    LinkState ReadSelected(const SourceRef& source) const {
        const auto existing = Find(source.id);
        if (existing != sources.end()) return existing->state;
        if (Prefixed(source.id, btPrefix))
            return btComplete && !btFailed ? LinkState::Offline : LinkState::Unknown;
        for (const wchar_t* prefix : {usbPrefix, boltPrefix, radioPrefix}) {
            if (!Prefixed(source.id, prefix)) continue;
            DEVINST node = 0;
            return Locate(PhysicalId(source.id, prefix), node) ? LinkState::Unknown : LinkState::Offline;
        }
        return LinkState::Unknown;
    }

const Mouse* ResolveTarget(const Mouse& saved) const {
        if (saved.id.empty()) return nullptr;
        const auto live = std::find_if(targets.begin(), targets.end(), [&](const auto& mouse) {
            return EqualName(mouse.id, saved.id);
        });
        const auto& target = live != targets.end() ? *live : saved;
        if (live == targets.end() && target.transport == Transport::Unknown) return nullptr;
        if (target.transport == Transport::Bluetooth && target.endpoint.empty() && target.bluetoothAddress.empty())
            return nullptr;
        return &target;
    }

    bool UncertainInventory(LinkScope scope) const {
        return scope != LinkScope::Include && (!btComplete || btFailed);
    }

    template<class Visitor>
    void ForEachSource(const Mouse& target, LinkScope scope, const std::vector<SourceRef>& refs,
            Visitor visit) const {
        if (scope == LinkScope::Include) {
            for (const auto& ref : refs) {
                const auto live = Find(ref.id);
                if (live != sources.end()) {
                    if (!IsControlledLinkSource(target, *live)) visit(*live);
                } else {
                    const MouseSource absent{ref, ReadSelected(ref), false};
                    if (!IsControlledLinkSource(target, absent)) visit(absent);
                }
            }
            return;
        }
        for (const auto& item : sources) {
            if (IsControlledLinkSource(target, item)) continue;
            if (scope == LinkScope::Exclude && Contains(refs, item.source.id)) continue;
            visit(item);
        }
    }

    Truth TestSource(const MouseSource& source, MouseMetric metric) const {
        if (metric == MouseMetric::Usable) {
            if (source.state == LinkState::Offline) return Truth::False;
            const auto input = std::find_if(targets.begin(), targets.end(), [&](const auto& mouse) {
                return IsControlledLinkSource(mouse, source);
            });
            if (input == targets.end()) return Truth::Unknown;
            const auto state = ReadMouseGroup(input->id);
            if (state == MouseState::Disabled || state == MouseState::Missing) return Truth::False;
            if (state != MouseState::Enabled && state != MouseState::Mixed) return Truth::Unknown;
        }
        if (source.state == LinkState::Unknown) return Truth::Unknown;
        const auto wanted = metric == MouseMetric::Offline ? LinkState::Offline : LinkState::Online;
        return source.state == wanted ? Truth::True : Truth::False;
    }

    std::shared_ptr<Inbox> inbox;
    std::vector<MouseSource> sources;
    std::vector<Mouse> targets;
    std::vector<Receiver> receivers;
    DeviceWatcher bluetooth{nullptr};
    UINT nextReceiver = 0;
    bool roStarted = false;
    bool btComplete = false;
    bool btFailed = false;
};

PresenceMonitor::PresenceMonitor() = default;
PresenceMonitor::~PresenceMonitor() = default;

void PresenceMonitor::Start(HWND window, UINT message) {
    state_ = std::make_unique<State>(window, message);
    state_->StartBluetooth();
    state_->Refresh();
}

void PresenceMonitor::Stop() { state_.reset(); }

void PresenceMonitor::Refresh() {
    if (state_) state_->Refresh();
}

bool PresenceMonitor::Drain() {
    if (!state_) return false;
    const auto updates = state_->inbox->Drain();
    for (const auto& item : updates) {
        if (const auto* device = std::get_if<BluetoothUpdate>(&item)) state_->UpdateBluetooth(*device);
        else state_->UpdateReceiver(std::get<ReceiverUpdate>(item));
    }
    return !updates.empty();
}

const std::vector<MouseSource>& PresenceMonitor::Sources() const {
    static const std::vector<MouseSource> empty;
    return state_ ? state_->sources : empty;
}

bool IsControlledLinkSource(const Mouse& target, const MouseSource& source) {
    const auto& id = source.source.id;
    if (target.id.empty()) return false;
    if (EqualName(id, L"unknown:" + target.id)) return true;

    switch (target.transport) {
    case Transport::Usb:
        return !target.endpoint.empty() && EqualName(id, usbPrefix + target.endpoint);
    case Transport::Mchose:
    case Transport::Receiver:
        return !target.endpoint.empty() && EqualName(id, radioPrefix + target.endpoint);
    case Transport::Bolt:
        return !target.endpoint.empty() && Prefixed(id, boltPrefix) &&
            EqualName(PhysicalId(id, boltPrefix), target.endpoint);
    case Transport::Bluetooth: {
        if (!Prefixed(id, btPrefix)) return false;
        if (!target.endpoint.empty() && EqualName(source.bluetoothContainer, target.endpoint)) return true;
        if (target.bluetoothAddress.empty()) return false;
        if (!source.bluetoothAddress.empty()) return EqualName(source.bluetoothAddress, target.bluetoothAddress);
        // A saved Bluetooth endpoint can be absent from the live inventory while disconnected.
        const auto separator = id.rfind(L'-');
        return separator != id.npos &&
            EqualName(NormalizeBluetoothAddress(id.substr(separator + 1)), target.bluetoothAddress);
    }
    default:
        return false;
    }
}

std::vector<MouseLinkDisplay> PresenceMonitor::DisplayFor(const Mouse& mouse) const {
    constexpr auto unknown = LinkState::Unknown;
    if (!state_ || mouse.transport == Transport::Virtual) return {{L"", unknown}};

    if (mouse.transport == Transport::Bolt) {
        const auto receiver = std::find_if(state_->receivers.begin(), state_->receivers.end(),
            [&](const auto& item) { return EqualName(item.id, mouse.endpoint); });
        if (receiver == state_->receivers.end() || receiver->mice.empty()) return {{L"", unknown}};
        std::vector<MouseLinkDisplay> entries;
        for (const auto& paired : receiver->mice) {
            const auto item = state_->Find(BoltKey(receiver->id, paired));
            entries.push_back({L"罗技 " + paired.name,
                item != state_->sources.end() ? item->state : unknown});
        }
        return entries;
    }

    if (mouse.transport == Transport::Bluetooth) {
        bool found = false;
        bool hasUnknown = false;
        for (const auto& item : state_->sources) {
            if (!Prefixed(item.source.id, btPrefix)) continue;
            if (!IsControlledLinkSource(mouse, item)) continue;
            if (item.state == LinkState::Online) return {{L"", LinkState::Online}};
            found = true;
            hasUnknown |= item.state == unknown;
        }
        return {{L"", found && !hasUnknown ? LinkState::Offline : unknown}};
    }

    std::wstring key;
    if (mouse.transport == Transport::Usb) key = usbPrefix + mouse.endpoint;
    else if (mouse.transport == Transport::Mchose || mouse.transport == Transport::Receiver)
        key = radioPrefix + mouse.endpoint;
    else key = L"unknown:" + mouse.id;
    const auto item = state_->Find(key);
    return {{L"", item != state_->sources.end() ? item->state : unknown}};
}

LinkState PresenceMonitor::Evaluate(const Rule& rule) const {
    if (!state_) return LinkState::Unknown;
    const auto target = state_->ResolveTarget(rule.mouse);
    if (!target) return LinkState::Unknown;
    bool online = false, counted = false;
    bool unknown = state_->UncertainInventory(rule.scope);
    state_->ForEachSource(*target, rule.scope, rule.sources, [&](const MouseSource& source) {
        counted = true;
        online |= source.state == LinkState::Online;
        unknown |= source.state == LinkState::Unknown;
    });
    if (online) return LinkState::Online;
    return !unknown && (counted || rule.scope != LinkScope::Include) ? LinkState::Offline : LinkState::Unknown;
}

Truth PresenceMonitor::EvaluateMouseCondition(const Mouse& mouse, const Condition& condition) const {
    if (!state_) return Truth::Unknown;
    const auto target = state_->ResolveTarget(mouse);
    if (!target) return Truth::Unknown;
    MouseCount count;
    count.inventoryPending = state_->UncertainInventory(condition.scope);
    state_->ForEachSource(*target, condition.scope, condition.sources, [&](const MouseSource& source) {
        ++count.total;
        const auto result = state_->TestSource(source, condition.metric);
        if (result == Truth::True) ++count.confirmed;
        if (result == Truth::Unknown) ++count.unknown;
    });
    return CompareCount(condition, count);
}

std::wstring LinkStateLabel(const MouseSource& source) {
    if (source.state == LinkState::Online) return L"在线";
    if (source.state == LinkState::Offline) return L"离线";
    return source.reportsEvents ? L"状态未知" : L"连接状态不可监测";
}
