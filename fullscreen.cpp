#include "fullscreen.hpp"
#include "diagnostics.hpp"
#include "platform.hpp"

#include <dwmapi.h>
#include <algorithm>
#include <cstdlib>

namespace {

thread_local FullscreenMonitor* monitor = nullptr;

bool Includes(const std::vector<std::wstring>& programs, const std::wstring& name) {
    return std::any_of(programs.begin(), programs.end(), [&](const auto& program) {
        return EqualName(program, name);
    });
}

const wchar_t* Status(Truth value) {
    return value == Truth::True ? L"是" : value == Truth::False ? L"否" : L"未知";
}

Truth IsFullscreen(HWND window) {
    if (!IsWindowVisible(window) || IsIconic(window)) return Truth::False;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return Truth::False;
    MONITORINFO display{sizeof(display)};
    RECT client{};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &display) ||
        !GetClientRect(window, &client)) return Truth::Unknown;
    POINT edges[]{{client.left, client.top}, {client.right, client.bottom}};
    SetLastError(ERROR_SUCCESS);
    if (!MapWindowPoints(window, nullptr, edges, ARRAYSIZE(edges)) && GetLastError() != ERROR_SUCCESS)
        return Truth::Unknown;
    const auto& screen = display.rcMonitor;
    constexpr LONG tolerance = 2;
    const bool coversScreen = std::abs(edges[0].x - screen.left) <= tolerance &&
        std::abs(edges[0].y - screen.top) <= tolerance && std::abs(edges[1].x - screen.right) <= tolerance &&
        std::abs(edges[1].y - screen.bottom) <= tolerance;
    return coversScreen ? Truth::True : Truth::False;
}

} // namespace

FullscreenMonitor::~FullscreenMonitor() { Stop(); }

void FullscreenMonitor::Start(HWND target, UINT message, std::vector<std::wstring> programs) {
    Stop();
    if (programs.empty()) return;
    target_ = target;
    message_ = message;
    programs_ = std::move(programs);
    monitor = this;
    foregroundHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        OnWindowEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (!foregroundHook_) LogEvent(L"游戏全屏监听 · 前台窗口通知注册失败");
    LogEvent(L"游戏全屏监听 · " + JoinProcesses(programs_));
}

void FullscreenMonitor::Stop() {
    for (const auto& game : games_)
        if (game.hook) UnhookWinEvent(game.hook);
    if (foregroundHook_) UnhookWinEvent(foregroundHook_);
    if (monitor == this) monitor = nullptr;
    foregroundHook_ = nullptr;
    target_ = nullptr;
    posted_ = false;
    snapshotReady_ = false;
    games_.clear();
    programs_.clear();
}

void FullscreenMonitor::UpdateProcesses(const std::vector<RunningProcess>& running, bool snapshotReady) {
    if (!target_) return;
    snapshotReady_ = snapshotReady;
    const auto matches = [](const RunningProcess& a, const RunningProcess& b) {
        return a.pid == b.pid && EqualName(a.name, b.name);
    };
    games_.erase(std::remove_if(games_.begin(), games_.end(), [&](const auto& game) {
        if (std::any_of(running.begin(), running.end(), [&](const auto& process) { return matches(game.process, process); }))
            return false;
        if (game.hook) UnhookWinEvent(game.hook);
        return true;
    }), games_.end());
    for (const auto& process : running) {
        if (!Includes(programs_, process.name) || std::any_of(games_.begin(), games_.end(), [&](const auto& game) {
                return matches(game.process, process);
            })) continue;
        const auto hook = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
            OnWindowEvent, process.pid, 0, WINEVENT_OUTOFCONTEXT);
        if (!hook) LogEvent(L"游戏全屏监听 · 窗口通知注册失败 · " + process.name);
        games_.push_back({process, hook});
    }
    Refresh();
}

void CALLBACK FullscreenMonitor::OnWindowEvent(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object,
        LONG child, DWORD, DWORD) {
    if (!monitor || monitor->posted_ || object != OBJID_WINDOW || child != CHILDID_SELF) return;
    if (event == EVENT_SYSTEM_FOREGROUND) {
        if (hook != monitor->foregroundHook_) return;
    } else {
        if (!window || (event != EVENT_OBJECT_DESTROY && event != EVENT_OBJECT_SHOW && event != EVENT_OBJECT_HIDE &&
                event != EVENT_OBJECT_STATECHANGE && event != EVENT_OBJECT_LOCATIONCHANGE)) return;
        if (event != EVENT_OBJECT_DESTROY && GetAncestor(window, GA_ROOT) != window) return;
    }
    monitor->posted_ = PostMessageW(monitor->target_, monitor->message_, 0, 0) != FALSE;
}

bool FullscreenMonitor::Refresh() {
    posted_ = false;
    if (games_.empty()) return false;
    struct Reading {
        Truth fullscreen = Truth::False;
        Truth foreground = Truth::False;
    };
    struct Scan {
        const std::vector<Game>& games;
        HWND foreground;
        std::vector<Reading> readings;
    } scan{games_, GetAncestor(GetForegroundWindow(), GA_ROOT), std::vector<Reading>(games_.size())};
    const auto complete = EnumWindows([](HWND window, LPARAM data) -> BOOL {
        if (!IsWindowVisible(window)) return TRUE;
        auto& scan = *reinterpret_cast<Scan*>(data);
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        const auto game = std::find_if(scan.games.begin(), scan.games.end(), [&](const auto& item) {
            return item.process.pid == pid;
        });
        if (game == scan.games.end()) return TRUE;
        auto& reading = scan.readings[game - scan.games.begin()];
        const auto state = IsFullscreen(window);
        if (state == Truth::True || reading.fullscreen == Truth::False) reading.fullscreen = state;
        if (window == scan.foreground) reading.foreground = state;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&scan));

    bool changed = false;
    for (size_t i = 0; i < games_.size(); ++i) {
        auto& game = games_[i];
        auto reading = scan.readings[i];
        if (!complete || !game.hook) {
            if (reading.fullscreen != Truth::True) reading.fullscreen = Truth::Unknown;
            if (reading.foreground != Truth::True) reading.foreground = Truth::Unknown;
        }
        if (game.fullscreen == reading.fullscreen && game.foreground == reading.foreground) continue;
        game.fullscreen = reading.fullscreen;
        game.foreground = reading.foreground;
        LogEvent(L"游戏窗口 · " + game.process.name + L" · 全屏 " + Status(game.fullscreen) +
            L" · 前台全屏 " + Status(game.foreground));
        changed = true;
    }
    return changed;
}

Truth FullscreenMonitor::Evaluate(const std::vector<std::wstring>& programs, bool foregroundOnly) const {
    if (foregroundOnly && !foregroundHook_) return Truth::Unknown;
    bool unknown = !snapshotReady_;
    for (const auto& game : games_) {
        if (!Includes(programs, game.process.name)) continue;
        const auto state = foregroundOnly ? game.foreground : game.fullscreen;
        if (state == Truth::True) return Truth::True;
        unknown |= state == Truth::Unknown;
    }
    return unknown ? Truth::Unknown : Truth::False;
}
