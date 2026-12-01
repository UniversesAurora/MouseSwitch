#include "platform.hpp"
#include "diagnostics.hpp"
#include "fullscreen.hpp"
#include "process_monitor.hpp"
#include "presence.hpp"
#include "rules_dialog.hpp"
#include "resource.h"

#include <commctrl.h>
#include <dbt.h>
#include <objbase.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace {

constexpr auto windowClass = L"MouseSwitch.TrayWindow";
constexpr auto title = L"MouseSwitch";
constexpr UINT trayMessage = WM_APP + 1;
constexpr UINT showSettings = WM_APP + 2;
constexpr UINT processEvent = WM_APP + 3;
constexpr UINT presenceEvent = WM_APP + 4;
constexpr UINT refreshDevices = WM_APP + 5;
constexpr UINT fullscreenEvent = WM_APP + 6;
constexpr UINT trayId = 1;
constexpr GUID mouseInterface{0x378de44c, 0x56ef, 0x11d1, {0xbc, 0x8c, 0x00, 0xa0, 0xc9, 0x14, 0x05, 0xdd}};
enum MenuItem : UINT { Settings = 1, Automatic, Startup, Exit, FirstMouse = 100 };

struct DeviceAction {
    Mouse mouse;
    Action action;
    bool waitingForDevice = false;
};

const wchar_t* ActionLabel(Action action) {
    constexpr const wchar_t* labels[]{L"保持", L"启用", L"禁用"};
    return labels[static_cast<int>(action)];
}

const wchar_t* InputLabel(MouseState state) {
    constexpr const wchar_t* labels[]{L"已启用", L"已禁用", L"未连接", L"状态不可用", L"部分启用"};
    return labels[static_cast<int>(state)];
}

const wchar_t* TruthLabel(Truth truth) {
    constexpr const wchar_t* labels[]{L"未知", L"不满足", L"满足"};
    return labels[static_cast<int>(truth)];
}

void LogMouseAction(const wchar_t* origin, const Mouse& mouse, Action action, MouseState before,
        const std::wstring& error) {
    const auto after = ReadMouseGroup(mouse.id);
    LogEvent(std::wstring(origin) + L" · " + mouse.name + L" · 请求" + ActionLabel(action) +
        L" · 执行前 " + InputLabel(before) + L" · 执行后 " + InputLabel(after) +
        (error.empty() ? L" · Windows 返回成功" : L" · 失败 " + error));
}

bool ContainsName(const std::vector<std::wstring>& names, const std::wstring& name) {
    return std::any_of(names.begin(), names.end(), [&](const auto& item) { return EqualName(item, name); });
}

void AddWatchedNames(std::vector<std::wstring>& watched, const std::vector<std::wstring>& names) {
    for (const auto& name : names) {
        if (!ContainsName(watched, name)) watched.push_back(name);
    }
}

void CollectWatchedNames(std::vector<std::wstring>& watched, std::vector<std::wstring>& games,
        const Condition& node) {
    if (node.kind == ConditionKind::Process) AddWatchedNames(watched, node.processes);
    if (node.kind == ConditionKind::Fullscreen || node.kind == ConditionKind::AnyFullscreen) {
        AddWatchedNames(games, node.processes);
        AddWatchedNames(watched, node.processes);
    }
    for (const auto& child : node.children) CollectWatchedNames(watched, games, child);
}

std::wstring MenuText(const std::wstring& name) {
    std::wstring text;
    for (auto c : name) {
        if (c == L'&') text += c;
        text += c;
    }
    return text;
}

HBITMAP LinkDot(LinkState state, UINT dpi) {
    const int size = MulDiv(11, static_cast<int>(dpi), 96);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    const auto bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return nullptr;
    auto pixels = static_cast<DWORD*>(bits);
    const double center = size / 2.0;
    const double radius = size * 0.36;
    const auto color = state == LinkState::Online ? RGB(32, 160, 76) :
        state == LinkState::Offline ? RGB(220, 57, 68) : RGB(130, 139, 153);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const auto distance = std::hypot(x + 0.5 - center, y + 0.5 - center);
            const auto alpha = static_cast<DWORD>(255 * std::clamp(radius + 0.5 - distance, 0.0, 1.0));
            const auto red = GetRValue(color) * alpha / 255;
            const auto green = GetGValue(color) * alpha / 255;
            const auto blue = GetBValue(color) * alpha / 255;
            pixels[y * size + x] = (alpha << 24) | (red << 16) | (green << 8) | blue;
        }
    }
    return bitmap;
}

struct MouseMenuItem {
    const Mouse* mouse;
    std::wstring label;
    LinkState link;
    MouseState input;
};

struct MouseMenuGroup {
    std::wstring endpoint;
    std::wstring title;
    std::vector<MouseMenuItem> items;
};

std::vector<MouseMenuGroup> BuildMouseGroups(const std::vector<Mouse>& mice, const PresenceMonitor& presence) {
    std::vector<MouseMenuGroup> groups(1);
    const auto labels = MouseLabels(mice);
    for (size_t i = 0; i < mice.size(); ++i) {
        const auto& mouse = mice[i];
        const auto receiverTitle = ReceiverTitle(mouse);
        auto group = groups.begin();
        if (!receiverTitle.empty()) {
            const auto& endpoint = mouse.endpoint.empty() ? mouse.id : mouse.endpoint;
            group = std::find_if(groups.begin() + 1, groups.end(), [&](const auto& item) {
                return EqualName(item.endpoint, endpoint);
            });
            if (group == groups.end()) {
                groups.push_back({endpoint, receiverTitle, {}});
                group = groups.end() - 1;
            }
        }
        const auto displays = presence.DisplayFor(mouse);
        const auto input = ReadMouseGroup(mouse.id);
        for (const auto& display : displays) {
            auto label = display.name.empty() ? labels[i] : display.name;
            if (displays.size() > 1) label += L" · 共用开关";
            group->items.push_back({&mouse, std::move(label), display.state, input});
        }
    }
    return groups;
}

class TrayApp {
public:
    explicit TrayApp(HINSTANCE instance) : instance_(instance) {}
    bool Start(bool openSettings);
    static LRESULT CALLBACK HandleMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

private:
    void AddIcon();
    void ShowSettings();
    void Menu(POINT location);
    void Manual(const Mouse& mouse);
    void StartMonitoring();
    void StartProcessMonitor();
    void ReconcileConditions();
    void DiscardPending(const Mouse& mouse);
    void ProcessEvents();
    void MonitorFailed();
    void LinkChanges();
    void ObserveRuleTargets();
    void QueueAction(const Rule& rule, Action action);
    void ApplyPending();
    bool RuleRunning(const Rule& rule) const;

    HINSTANCE instance_;
    HWND window_ = nullptr;
    HWND settingsWindow_ = nullptr;
    HDEVNOTIFY deviceNotification_ = nullptr;
    UINT explorerRestart_ = 0;
    bool editing_ = false;
    bool menuOpen_ = false;
    bool applying_ = false;
    bool refreshPosted_ = false;
    bool monitorAvailable_ = true;
    bool processSnapshotReady_ = false;
    Config config_ = LoadConfig();
    ProcessMonitor monitor_;
    FullscreenMonitor fullscreen_;
    PresenceMonitor presence_;
    std::vector<LinkState> ruleLinks_;
    std::vector<std::wstring> watched_;
    std::vector<RunningProcess> running_;
    std::vector<bool> ruleRunning_;
    std::vector<DeviceAction> pending_;
    std::vector<Action> decisions_;
    std::vector<std::wstring> conditionLog_;
    std::vector<std::pair<Mouse, MouseState>> observedTargets_;
    std::vector<std::vector<Action>> conditionHistory_;
    std::wstring lastError_;
};

bool TrayApp::Start(bool openSettings) {
    explorerRestart_ = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSW type{};
    type.lpfnWndProc = HandleMessage;
    type.hInstance = instance_;
    type.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_MOUSE));
    type.lpszClassName = windowClass;
    if (!RegisterClassW(&type)) return false;
    window_ = CreateWindowExW(WS_EX_TOOLWINDOW, windowClass, title, WS_OVERLAPPED,
        0, 0, 0, 0, nullptr, nullptr, instance_, this);
    if (!window_) return false;

    // Explorer runs at medium integrity and sends tray callbacks to this elevated window.
    if (explorerRestart_) ChangeWindowMessageFilterEx(window_, explorerRestart_, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(window_, trayMessage, MSGFLT_ALLOW, nullptr);
    DEV_BROADCAST_DEVICEINTERFACE_W filter{};
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = mouseInterface;
    deviceNotification_ = RegisterDeviceNotificationW(window_, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);

    AddIcon();
    LogEvent(L"MouseSwitch 启动 · PID " + std::to_wstring(GetCurrentProcessId()));
    if (!deviceNotification_) LogEvent(L"鼠标设备通知注册失败");
    presence_.Start(window_, presenceEvent);
    presence_.Drain();
    StartMonitoring();
    if (openSettings) PostMessageW(window_, showSettings, 0, 0);
    return true;
}

void TrayApp::AddIcon() {
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = window_;
    icon.uID = trayId;
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    icon.uCallbackMessage = trayMessage;
    icon.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_MOUSE));
    wcscpy_s(icon.szTip, title);
    if (Shell_NotifyIconW(NIM_ADD, &icon)) {
        icon.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &icon);
    }
}

bool TrayApp::RuleRunning(const Rule& rule) const {
    return std::any_of(running_.begin(), running_.end(), [&](const auto& process) {
        return ContainsName(rule.processes, process.name);
    });
}

void TrayApp::StartMonitoring() {
    monitor_.Stop();
    fullscreen_.Stop();
    watched_.clear();
    running_.clear();
    ruleRunning_.assign(config_.rules.size(), false);
    ruleLinks_.assign(config_.rules.size(), LinkState::Unknown);
    conditionLog_.assign(config_.rules.size(), {});
    observedTargets_.clear();
    decisions_.clear();
    conditionHistory_.clear();
    pending_.clear();
    lastError_.clear();
    monitorAvailable_ = true;
    processSnapshotReady_ = false;
    LogEvent(std::wstring(L"自动规则 · ") + (config_.automatic ? L"启用" : L"暂停") +
        L" · 规则数 " + std::to_wstring(config_.rules.size()));
    if (!config_.automatic) return;
    std::vector<std::wstring> games;
    for (const auto& rule : config_.rules) {
        if (std::none_of(observedTargets_.begin(), observedTargets_.end(), [&](const auto& target) {
                return SameMouse(target.first.id, rule.mouse.id);
            })) observedTargets_.emplace_back(rule.mouse, MouseState::Unavailable);
        if (rule.trigger == Trigger::Process) AddWatchedNames(watched_, rule.processes);
        if (rule.trigger == Trigger::Condition) CollectWatchedNames(watched_, games, rule.condition);
    }
    ObserveRuleTargets();
    fullscreen_.Start(window_, fullscreenEvent, std::move(games));
    StartProcessMonitor();
    fullscreen_.UpdateProcesses(running_, processSnapshotReady_);
    LinkChanges();
}

void TrayApp::StartProcessMonitor() {
    if (watched_.empty()) return;
    monitorAvailable_ = monitor_.Start(window_, processEvent, watched_);
    if (!monitorAvailable_) {
        LogEvent(L"进程通知订阅失败 · " + JoinProcesses(watched_));
        return;
    }
    auto existing = FindRunningProcesses(watched_);
    if (!existing) {
        MonitorFailed();
        return;
    }
    running_ = std::move(*existing);
    for (const auto& process : running_) {
        if (!monitor_.WatchExit(process)) {
            MonitorFailed();
            return;
        }
    }
    processSnapshotReady_ = true;
    std::vector<std::wstring> runningNames;
    for (const auto& process : running_) {
        if (!ContainsName(runningNames, process.name)) runningNames.push_back(process.name);
    }
    LogEvent(L"进程监听 · " + JoinProcesses(watched_) + L" · 当前运行 " +
        (runningNames.empty() ? L"无" : JoinProcesses(runningNames)));
    for (size_t i = 0; i < config_.rules.size(); ++i)
        ruleRunning_[i] = RuleRunning(config_.rules[i]);
}

void TrayApp::MonitorFailed() {
    LogEvent(L"进程监听已中断或无法读取进程状态");
    monitor_.Stop();
    monitorAvailable_ = false;
    processSnapshotReady_ = false;
    fullscreen_.UpdateProcesses(running_, processSnapshotReady_);
    conditionHistory_.clear();
    decisions_.clear();
    pending_.clear();
    ReconcileConditions();
    ApplyPending();
}

void TrayApp::ProcessEvents() {
    bool failed = false;
    bool snapshotRequired = false;
    auto events = monitor_.Drain(failed, snapshotRequired);
    if (failed) {
        MonitorFailed();
        return;
    }
    if (snapshotRequired) {
        LogEvent(L"内核进程通知报告事件缺失 · 重新核对进程");
        const auto current = FindRunningProcesses(watched_);
        if (!current) {
            MonitorFailed();
            return;
        }
        const auto contains = [](const auto& list, const auto& process) {
            return std::any_of(list.begin(), list.end(), [&](const auto& item) {
                return item.pid == process.pid && EqualName(item.name, process.name);
            });
        };
        events.clear();
        for (const auto& process : running_)
            if (!contains(*current, process)) events.push_back({false, process, ProcessEventSource::Snapshot});
        for (const auto& process : *current)
            if (!contains(running_, process)) events.push_back({true, process, ProcessEventSource::Snapshot});
    }
    if (!events.empty()) conditionHistory_.clear();
    for (const auto& event : events) {
        const auto& process = event.process;
        if (!ContainsName(watched_, process.name)) continue;
        auto active = std::find_if(running_.begin(), running_.end(), [&](const auto& item) {
            return item.pid == process.pid;
        });
        if (event.started) {
            if (active != running_.end() && EqualName(active->name, process.name)) continue;
            if (!monitor_.WatchExit(process)) {
                MonitorFailed();
                return;
            }
            if (active == running_.end()) running_.push_back(process);
            else *active = process;
        } else {
            if (active == running_.end() || !EqualName(active->name, process.name)) continue;
            running_.erase(active);
        }
        constexpr const wchar_t* startLabels[]{L"进程启动（WMI） · ", L"进程启动（ETW） · ",
            L"前台窗口确认进程 · ", L"进程快照确认启动 · "};
        const auto eventLabel = event.started ? startLabels[static_cast<int>(event.source)] : L"进程退出 · ";
        LogEvent(std::wstring(eventLabel) + process.name +
            L" · PID " + std::to_wstring(process.pid));

        for (size_t i = 0; i < config_.rules.size(); ++i) {
            const auto& rule = config_.rules[i];
            if (rule.trigger != Trigger::Process) continue;
            const auto nowRunning = RuleRunning(rule);
            if (ruleRunning_[i] == nowRunning) continue;
            ruleRunning_[i] = nowRunning;
            QueueAction(rule, nowRunning ? rule.onStart : rule.onStop);
        }
        ApplyPending();
    }
    if (!events.empty()) fullscreen_.UpdateProcesses(running_, processSnapshotReady_);
    ReconcileConditions();
    ApplyPending();
}

void TrayApp::QueueAction(const Rule& rule, Action action) {
    if (action == Action::None) return;
    if (rule.trigger != Trigger::Condition && std::any_of(config_.rules.begin(), config_.rules.end(),
        [&](const auto& policy) {
            return policy.trigger == Trigger::Condition && SameMouse(rule.mouse.id, policy.mouse.id);
        })) return;
    auto prior = std::find_if(pending_.begin(), pending_.end(), [&](const auto& item) {
        return SameMouse(item.mouse.id, rule.mouse.id);
    });
    constexpr const wchar_t* triggers[]{L"进程", L"连接", L"条件"};
    LogEvent(std::wstring(L"自动规则入队 · ") + triggers[static_cast<int>(rule.trigger)] +
        L" · " + rule.mouse.name + L" · " + ActionLabel(action));
    if (prior == pending_.end()) pending_.push_back({rule.mouse, action});
    else {
        prior->action = action;
        prior->waitingForDevice = false;
    }
}

void TrayApp::ObserveRuleTargets() {
    for (auto& [mouse, known] : observedTargets_) {
        const auto state = ReadMouseGroup(mouse.id);
        if (state == known) continue;
        known = state;
        LogEvent(L"Windows 输入状态 · " + mouse.name + L" · " + InputLabel(state));
    }
}

void TrayApp::LinkChanges() {
    if (!config_.automatic || ruleLinks_.size() != config_.rules.size()) return;
    for (size_t i = 0; i < config_.rules.size(); ++i) {
        const auto& rule = config_.rules[i];
        if (rule.trigger != Trigger::MouseLink) continue;
        const auto now = presence_.Evaluate(rule);
        if (now == LinkState::Unknown) continue;
        const auto old = ruleLinks_[i];
        ruleLinks_[i] = now;
        if (old != LinkState::Unknown && old != now)
            QueueAction(rule, now == LinkState::Online ? rule.onStart : rule.onStop);
    }
    ReconcileConditions();
    ApplyPending();
}

void TrayApp::ReconcileConditions() {
    if (!config_.automatic) return;
    struct Decision {
        const Rule* rule;
        Action action = Action::None;
        bool matched = false;
    };
    std::vector<Decision> choices;
    for (size_t index = 0; index < config_.rules.size(); ++index) {
        const auto& rule = config_.rules[index];
        if (rule.trigger != Trigger::Condition) continue;
        auto entry = std::find_if(choices.begin(), choices.end(), [&](const auto& test) {
            return SameMouse(rule.mouse.id, test.rule->mouse.id);
        });
        if (entry == choices.end()) {
            choices.push_back({&rule});
            entry = choices.end() - 1;
        }
        if (entry->matched) {
            conditionLog_[index].clear();
            continue;
        }
        std::wstring facts;
        const auto outcome = EvaluateCondition(rule.condition, [&](const Condition& condition) {
            auto result = Truth::Unknown;
            if (condition.kind == ConditionKind::MouseCount)
                result = presence_.EvaluateMouseCondition(rule.mouse, condition);
            else if (condition.kind == ConditionKind::Fullscreen || condition.kind == ConditionKind::AnyFullscreen)
                result = fullscreen_.Evaluate(condition.processes, condition.kind == ConditionKind::Fullscreen);
            else if (processSnapshotReady_) {
                const auto running = std::any_of(running_.begin(), running_.end(), [&](const auto& process) {
                    return ContainsName(condition.processes, process.name);
                });
                result = running ? Truth::True : Truth::False;
            }
            facts += L" · " + ConditionLabel(condition) + L" = " + TruthLabel(result);
            return result;
        });
        auto description = std::wstring(TruthLabel(outcome)) + L" · 动作 " + ActionLabel(rule.onStart) + facts;
        if (conditionLog_[index] != description) {
            LogEvent(L"条件规则 " + std::to_wstring(index + 1) + L" · " + rule.mouse.name + L" · " + description);
            conditionLog_[index] = std::move(description);
        }
        if (outcome != Truth::True) continue;
        *entry = {&rule, rule.onStart, true};
    }

    std::vector<Action> next;
    for (const auto& choice : choices) next.push_back(choice.action);
    if (next == decisions_) return;

    // A chain of input changes initiated by the rules may return to an earlier decision.
    // Suspend that chain until a process, physical link, or manual input changes again.
    if (std::find(conditionHistory_.begin(), conditionHistory_.end(), next) != conditionHistory_.end() ||
        conditionHistory_.size() >= 32) {
        for (const auto& choice : choices) DiscardPending(choice.rule->mouse);
        lastError_ = L"条件规则相互触发，本轮自动切换已暂停";
        LogEvent(lastError_);
        return;
    }
    conditionHistory_.push_back(next);
    for (size_t i = 0; i < choices.size(); ++i) {
        if (i < decisions_.size() && decisions_[i] == choices[i].action) continue;
        if (choices[i].action == Action::None) DiscardPending(choices[i].rule->mouse);
        else QueueAction(*choices[i].rule, choices[i].action);
    }
    decisions_ = std::move(next);
}

void TrayApp::DiscardPending(const Mouse& mouse) {
    const auto count = pending_.size();
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const auto& item) {
        return SameMouse(item.mouse.id, mouse.id);
    }), pending_.end());
    if (pending_.size() != count) LogEvent(L"取消待执行动作 · " + mouse.name);
}

void TrayApp::ApplyPending() {
    if (applying_ || editing_ || menuOpen_) return;
    applying_ = true;
    for (auto action = pending_.begin(); action != pending_.end(); ) {
        const auto status = ReadMouseGroup(action->mouse.id);
        if (status == MouseState::Missing) {
            if (!action->waitingForDevice) {
                action->waitingForDevice = true;
                LogEvent(L"等待设备 · " + action->mouse.name + L" · " + ActionLabel(action->action));
            }
            ++action;
            continue;
        }
        const auto error = ChangeMouseGroup(action->mouse.id, action->action == Action::Enable);
        LogMouseAction(L"自动执行", action->mouse, action->action, status, error);
        if (!error.empty()) lastError_ = action->mouse.name + L" · " + error;
        action = pending_.erase(action);
    }
    applying_ = false;
}

void TrayApp::Manual(const Mouse& mouse) {
    const auto status = ReadMouseGroup(mouse.id);
    if (status == MouseState::Missing || status == MouseState::Unavailable) return;
    const auto error = ChangeMouseGroup(mouse.id, status == MouseState::Disabled);
    LogMouseAction(L"手动执行", mouse, status == MouseState::Disabled ? Action::Enable : Action::Disable, status, error);
    if (!error.empty()) {
        MessageBoxW(window_, error.c_str(), title, MB_OK | MB_ICONERROR);
        return;
    }
    DiscardPending(mouse);
    conditionHistory_.clear();
    lastError_.clear();
    ReconcileConditions();
}

void TrayApp::ShowSettings() {
    if (editing_) {
        if (settingsWindow_) {
            if (IsIconic(settingsWindow_)) ShowWindow(settingsWindow_, SW_RESTORE);
            SetForegroundWindow(GetLastActivePopup(settingsWindow_));
        }
        return;
    }
    editing_ = true;
    if (EditRules(instance_, window_, settingsWindow_, config_, ListMice(), presence_.Sources())) StartMonitoring();
    editing_ = false;
    ApplyPending();
}

void TrayApp::Menu(POINT location) {
    if (editing_) {
        ShowSettings();
        return;
    }
    if (menuOpen_) return;
    menuOpen_ = true;
    if (presence_.Drain()) {
        conditionHistory_.clear();
        LinkChanges();
    }

    const auto mice = ListMice(false);
    const auto groups = BuildMouseGroups(mice, presence_);
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        menuOpen_ = false;
        return;
    }
    MENUINFO menuStyle{sizeof(menuStyle), MIM_STYLE, MNS_CHECKORBMP};
    SetMenuInfo(menu, &menuStyle);
    const auto dpi = GetDpiForWindow(WindowFromPoint(location));
    std::vector<HBITMAP> dots;
    bool scheduled = StartupEnabled();

    std::vector<const Mouse*> commands;
    for (const auto& group : groups) {
        if (!group.title.empty()) {
            if (GetMenuItemCount(menu) > 0) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, MenuText(group.title).c_str());
        }
        for (const auto& entry : group.items) {
            auto label = MenuText(entry.label);
            UINT flags = MF_STRING;
            switch (entry.input) {
            case MouseState::Enabled:
                label += L" · 已启用";
                break;
            case MouseState::Disabled:
                label += L" · 已禁用";
                break;
            case MouseState::Mixed:
                label += L" · 部分启用";
                break;
            case MouseState::Missing:
                flags |= MF_GRAYED;
                break;
            case MouseState::Unavailable:
                flags |= MF_GRAYED;
                label += L" · 暂不可用";
                break;
            }
            const auto command = FirstMouse + static_cast<UINT>(commands.size());
            if (!AppendMenuW(menu, flags, command, label.c_str())) continue;
            commands.push_back(entry.mouse);
            if (const auto bitmap = LinkDot(entry.link, dpi ? dpi : GetDpiForSystem())) {
                MENUITEMINFOW item{sizeof(item), MIIM_BITMAP};
                item.hbmpItem = bitmap;
                if (SetMenuItemInfoW(menu, command, FALSE, &item)) dots.push_back(bitmap);
                else DeleteObject(bitmap);
            }
        }
    }
    if (commands.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"未发现鼠标设备");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (!monitorAvailable_) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"进程通知不可用，手动开关可用");
    if (!lastError_.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, MenuText(lastError_).c_str());
    AppendMenuW(menu, MF_STRING, Settings, L"自动规则(&R)…");
    AppendMenuW(menu, MF_STRING | (config_.automatic ? MF_CHECKED : 0), Automatic, L"启用自动规则(&A)");
    AppendMenuW(menu, MF_STRING | (scheduled ? MF_CHECKED : 0), Startup, L"登录时以管理员身份启动(&L)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, Exit, L"退出(&X)");
    SetForegroundWindow(window_);
    const auto command = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        location.x, location.y, 0, window_, nullptr));
    PostMessageW(window_, WM_NULL, 0, 0);
    DestroyMenu(menu);
    for (const auto bitmap : dots) DeleteObject(bitmap);
    if (command >= FirstMouse && command - FirstMouse < commands.size()) Manual(*commands[command - FirstMouse]);
    menuOpen_ = false;
    switch (command) {
    case Settings:
        ShowSettings();
        break;
    case Automatic: {
        auto config = config_;
        config.automatic = !config.automatic;
        const auto result = SaveConfig(config);
        if (result != ERROR_SUCCESS) MessageBoxW(window_, ErrorText(result).c_str(), title, MB_OK | MB_ICONERROR);
        else {
            config_ = std::move(config);
            StartMonitoring();
        }
        break;
    }
    case Startup: {
        const auto result = SetStartup(!scheduled);
        if (!result.empty()) MessageBoxW(window_, result.c_str(), title, MB_OK | MB_ICONERROR);
        break;
    }
    case Exit:
        DestroyWindow(window_);
        return;
    }
    ApplyPending();
}

LRESULT CALLBACK TrayApp::HandleMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto app = reinterpret_cast<TrayApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!app) return DefWindowProcW(window, message, wParam, lParam);
    if (message == app->explorerRestart_ && app->explorerRestart_) {
        app->AddIcon();
        return 0;
    }
    switch (message) {
    case trayMessage:
        if (HIWORD(lParam) == trayId && (LOWORD(lParam) == WM_CONTEXTMENU ||
            LOWORD(lParam) == NIN_SELECT || LOWORD(lParam) == NIN_KEYSELECT)) {
            POINT position{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)};
            if (position.x == -1 && position.y == -1) {
                NOTIFYICONIDENTIFIER icon{sizeof(icon), window, trayId, {}};
                RECT area{};
                if (SUCCEEDED(Shell_NotifyIconGetRect(&icon, &area))) position = {area.left, area.top};
                else GetCursorPos(&position);
            }
            app->Menu(position);
        }
        return 0;
    case showSettings:
        app->ShowSettings();
        return 0;
    case processEvent:
        app->ProcessEvents();
        return 0;
    case fullscreenEvent:
    case WM_DISPLAYCHANGE:
        if (app->fullscreen_.Refresh()) {
            app->conditionHistory_.clear();
            app->ReconcileConditions();
            app->ApplyPending();
        }
        return 0;

    case presenceEvent:
        if (app->presence_.Drain()) {
            app->conditionHistory_.clear();
            app->LinkChanges();
        }
        return 0;
    case refreshDevices:
        app->refreshPosted_ = false;
        {
            const auto before = app->presence_.Sources();
            app->presence_.Refresh();
            const auto& after = app->presence_.Sources();
            const bool same = before.size() == after.size() && std::equal(before.begin(), before.end(), after.begin(),
                [](const auto& a, const auto& b) {
                    return EqualName(a.source.id, b.source.id) && a.state == b.state;
                });
            if (!same) app->conditionHistory_.clear();
        }
        app->ObserveRuleTargets();
        app->LinkChanges();
        app->ApplyPending();
        return 0;
    case WM_DEVICECHANGE:
        if (wParam == DBT_DEVNODES_CHANGED || wParam == DBT_DEVICEARRIVAL ||
                wParam == DBT_DEVICEREMOVECOMPLETE) {
            if (!app->refreshPosted_)
                app->refreshPosted_ = PostMessageW(window, refreshDevices, 0, 0) != FALSE;
        }
        return TRUE;
    case WM_DESTROY: {
        LogEvent(L"MouseSwitch 退出");
        app->fullscreen_.Stop();
        app->monitor_.Stop();
        app->presence_.Stop();
        if (app->deviceNotification_) UnregisterDeviceNotification(app->deviceNotification_);
        NOTIFYICONDATAW icon{};
        icon.cbSize = sizeof(icon);
        icon.hWnd = window;
        icon.uID = trayId;
        Shell_NotifyIconW(NIM_DELETE, &icon);
        PostQuitMessage(0);
        return 0;
    }
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int) {
    const bool startInTray = _wcsicmp(commandLine, L"--tray") == 0;
    HANDLE onlyInstance = CreateMutexW(nullptr, FALSE, L"Local\\MouseSwitch.TrayApp");
    if (!onlyInstance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!startInTray) {
            if (HWND existing = FindWindowW(windowClass, title)) PostMessageW(existing, showSettings, 0, 0);
        }
        CloseHandle(onlyInstance);
        return 0;
    }

    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (SUCCEEDED(com)) {
        CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_PKT_INTEGRITY,
            RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    int result = 1;
    {
        TrayApp app(instance);
        if (!app.Start(!startInTray)) {
            auto error = GetLastError();
            MessageBoxW(nullptr, ErrorText(error).c_str(), title, MB_OK | MB_ICONERROR);
        } else {
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            result = static_cast<int>(message.wParam);
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
    CloseHandle(onlyInstance);
    return result;
}
