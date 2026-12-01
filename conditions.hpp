#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

enum class LinkScope { All, Include, Exclude };
struct SourceRef {
    std::wstring id;
    std::wstring name;
};

enum class Truth { Unknown, False, True };
enum class ConditionKind { All, Any, Not, Process, MouseCount, Always, Fullscreen, AnyFullscreen };
enum class MouseMetric { Online, Offline, Usable };
enum class CountComparison { AtLeast, AtMost, Exactly, All };

struct Condition {
    ConditionKind kind = ConditionKind::All;
    std::vector<Condition> children;
    std::vector<std::wstring> processes;
    LinkScope scope = LinkScope::All;
    std::vector<SourceRef> sources;
    MouseMetric metric = MouseMetric::Usable;
    CountComparison comparison = CountComparison::AtLeast;
    unsigned amount = 1;
    bool confirmedOnly = false;
};

struct MouseCount {
    unsigned confirmed = 0;
    unsigned unknown = 0;
    unsigned total = 0;
    bool inventoryPending = false;
};

constexpr size_t maxConditionDepth = 32;
constexpr size_t maxConditionNodes = 512;

Truth EvaluateCondition(const Condition& node, const std::function<Truth(const Condition&)>& fact);
Truth CompareCount(const Condition& node, const MouseCount& count);
bool ValidCondition(const Condition& root);
std::wstring SerializeCondition(const Condition& root);
std::optional<Condition> DeserializeCondition(const std::wstring& text);
std::wstring ConditionLabel(const Condition& node);
