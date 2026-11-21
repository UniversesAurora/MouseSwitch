#pragma once

#include "platform.hpp"
#include <memory>

struct MouseLinkDisplay {
    std::wstring name;
    LinkState state;
};

class PresenceMonitor {
public:
    PresenceMonitor();
    ~PresenceMonitor();
    void Start(HWND window, UINT message);
    void Stop();
    void Refresh();
    bool Drain();
    const std::vector<MouseSource>& Sources() const;
    LinkState Evaluate(const Rule& rule) const;
    Truth EvaluateMouseCondition(const Mouse& mouse, const Condition& condition) const;
    std::vector<MouseLinkDisplay> DisplayFor(const Mouse& mouse) const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

bool IsControlledLinkSource(const Mouse& target, const MouseSource& source);
std::wstring LinkStateLabel(const MouseSource& source);
