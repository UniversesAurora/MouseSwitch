#pragma once

#include "conditions.hpp"
#include "process_monitor.hpp"
#include <windows.h>

class FullscreenMonitor {
public:
    ~FullscreenMonitor();
    void Start(HWND target, UINT message, std::vector<std::wstring> programs);
    void Stop();
    void UpdateProcesses(const std::vector<RunningProcess>& running, bool snapshotReady);
    bool Refresh();
    Truth Evaluate(const std::vector<std::wstring>& programs, bool foregroundOnly) const;

private:
    struct Game {
        RunningProcess process;
        HWINEVENTHOOK hook = nullptr;
        Truth fullscreen = Truth::Unknown;
        Truth foreground = Truth::Unknown;
    };

    static void CALLBACK OnWindowEvent(HWINEVENTHOOK, DWORD event, HWND window, LONG object,
        LONG child, DWORD, DWORD);

    HWND target_ = nullptr;
    UINT message_ = 0;
    HWINEVENTHOOK foregroundHook_ = nullptr;
    bool posted_ = false;
    bool snapshotReady_ = false;
    std::vector<std::wstring> programs_;
    std::vector<Game> games_;
};
