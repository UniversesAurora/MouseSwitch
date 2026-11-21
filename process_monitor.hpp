#pragma once

#include "platform.hpp"
#include <memory>

struct RunningProcess {
    DWORD pid;
    std::wstring name;
};

struct ProcessEvent {
    bool started;
    RunningProcess process;
};

class ProcessMonitor {
public:
    ProcessMonitor();
    ~ProcessMonitor();
    bool Start(HWND window, UINT message, const std::vector<std::wstring>& names);
    void Stop();
    bool WatchExit(const RunningProcess& process);
    std::vector<ProcessEvent> Drain(bool& failed);

private:
    struct Subscription;
    std::unique_ptr<Subscription> subscription_;
};

std::optional<std::vector<RunningProcess>> FindRunningProcesses(const std::vector<std::wstring>& names);
