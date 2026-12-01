#include "conditions.hpp"
#include "platform.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>

namespace {

bool ValidNode(const Condition& node, size_t depth, size_t& nodes) {
    if (depth >= maxConditionDepth || ++nodes > maxConditionNodes) return false;
    switch (node.kind) {
    case ConditionKind::All:
    case ConditionKind::Any:
        if (node.children.empty()) return false;
        break;
    case ConditionKind::Not:
        if (node.children.size() != 1) return false;
        break;
    case ConditionKind::Process:
    case ConditionKind::Fullscreen:
    case ConditionKind::AnyFullscreen:
        return !node.processes.empty();
    case ConditionKind::MouseCount:
        return node.scope != LinkScope::Include || !node.sources.empty();
    case ConditionKind::Always:
        return true;
    }
    return std::all_of(node.children.begin(), node.children.end(), [&](const auto& child) {
        return ValidNode(child, depth + 1, nodes);
    });
}

void WriteNode(std::wostream& stream, const Condition& node) {
    stream << static_cast<int>(node.kind) << L' ';
    switch (node.kind) {
    case ConditionKind::All:
    case ConditionKind::Any:
    case ConditionKind::Not:
        stream << node.children.size() << L' ';
        for (const auto& child : node.children) WriteNode(stream, child);
        break;
    case ConditionKind::Process:
    case ConditionKind::Fullscreen:
    case ConditionKind::AnyFullscreen:
        stream << std::quoted(JoinProcesses(node.processes)) << L' ';
        break;
    case ConditionKind::MouseCount:
        stream << static_cast<int>(node.scope) << L' ' << static_cast<int>(node.metric) << L' '
            << static_cast<int>(node.comparison) << L' ' << node.amount << L' ' << node.confirmedOnly
            << L' ' << node.sources.size() << L' ';
        for (const auto& item : node.sources)
            stream << std::quoted(item.id) << L' ' << std::quoted(item.name) << L' ';
        break;
    case ConditionKind::Always:
        break;
    }
}

bool ReadNode(std::wistream& stream, Condition& node, size_t depth, size_t& nodes) {
    if (depth >= maxConditionDepth || ++nodes > maxConditionNodes) return false;
    int kind = 0;
    if (!(stream >> kind) || kind < 0 || kind > static_cast<int>(ConditionKind::AnyFullscreen)) return false;
    node.kind = static_cast<ConditionKind>(kind);
    switch (node.kind) {
    case ConditionKind::All:
    case ConditionKind::Any:
    case ConditionKind::Not: {
        size_t count = 0;
        if (!(stream >> count) || !count || count > maxConditionNodes - nodes ||
            (node.kind == ConditionKind::Not && count != 1)) return false;
        for (size_t i = 0; i < count; ++i) {
            Condition child;
            if (!ReadNode(stream, child, depth + 1, nodes)) return false;
            node.children.push_back(std::move(child));
        }
        break;
    }
    case ConditionKind::Process:
    case ConditionKind::Fullscreen:
    case ConditionKind::AnyFullscreen: {
        std::wstring names;
        if (!(stream >> std::quoted(names))) return false;
        auto parsed = ParseProcesses(std::move(names));
        if (!parsed || parsed->empty()) return false;
        node.processes = std::move(*parsed);
        break;
    }
    case ConditionKind::MouseCount: {
        int scope = 0, metric = 0, comparison = 0;
        size_t count = 0;
        if (!(stream >> scope >> metric >> comparison >> node.amount >> node.confirmedOnly >> count) ||
            scope < 0 || scope > static_cast<int>(LinkScope::Exclude) ||
            metric < 0 || metric > static_cast<int>(MouseMetric::Usable) ||
            comparison < 0 || comparison > static_cast<int>(CountComparison::All) ||
            node.amount > 999 || count > maxConditionNodes) return false;
        node.scope = static_cast<LinkScope>(scope);
        node.metric = static_cast<MouseMetric>(metric);
        node.comparison = static_cast<CountComparison>(comparison);
        for (size_t i = 0; i < count; ++i) {
            SourceRef item;
            if (!(stream >> std::quoted(item.id) >> std::quoted(item.name)) || item.id.empty()) return false;
            node.sources.push_back(std::move(item));
        }
        return node.scope != LinkScope::Include || !node.sources.empty();
    }
    case ConditionKind::Always:
        break;
    }
    return true;
}

} // namespace

Truth EvaluateCondition(const Condition& node, const std::function<Truth(const Condition&)>& fact) {
    switch (node.kind) {
    case ConditionKind::Always:
        return Truth::True;
    case ConditionKind::Process:
    case ConditionKind::Fullscreen:
    case ConditionKind::AnyFullscreen:
    case ConditionKind::MouseCount:
        return fact(node);
    case ConditionKind::Not: {
        if (node.children.size() != 1) return Truth::Unknown;
        const auto result = EvaluateCondition(node.children.front(), fact);
        if (result == Truth::Unknown) return result;
        return result == Truth::True ? Truth::False : Truth::True;
    }
    case ConditionKind::All:
    case ConditionKind::Any: {
        if (node.children.empty()) return Truth::Unknown;
        const bool all = node.kind == ConditionKind::All;
        const auto decisive = all ? Truth::False : Truth::True;
        bool unknown = false;
        for (const auto& child : node.children) {
            const auto result = EvaluateCondition(child, fact);
            if (result == decisive) return result;
            unknown |= result == Truth::Unknown;
        }
        return unknown ? Truth::Unknown : (all ? Truth::True : Truth::False);
    }
    }
    return Truth::Unknown;
}

Truth CompareCount(const Condition& node, const MouseCount& count) {
    const auto minimum = count.confirmed;
    const auto maximum = node.confirmedOnly ? minimum : count.inventoryPending ?
        (std::numeric_limits<unsigned>::max)() : minimum + count.unknown;
    switch (node.comparison) {
    case CountComparison::AtLeast:
        if (minimum >= node.amount) return Truth::True;
        if (maximum < node.amount) return Truth::False;
        break;
    case CountComparison::AtMost:
        if (maximum <= node.amount) return Truth::True;
        if (minimum > node.amount) return Truth::False;
        break;
    case CountComparison::Exactly:
        if (minimum == node.amount && maximum == node.amount) return Truth::True;
        if (minimum > node.amount || maximum < node.amount) return Truth::False;
        break;
    case CountComparison::All:
        if (minimum + count.unknown < count.total) return Truth::False;
        if (node.confirmedOnly) return minimum && minimum == count.total ? Truth::True : Truth::False;
        if (count.inventoryPending || count.unknown) return Truth::Unknown;
        return minimum && minimum == count.total ? Truth::True : Truth::False;
    }
    return Truth::Unknown;
}

bool ValidCondition(const Condition& root) {
    size_t count = 0;
    return ValidNode(root, 0, count);
}

std::wstring SerializeCondition(const Condition& root) {
    std::wostringstream stream;
    stream << L"1 ";
    WriteNode(stream, root);
    return stream.str();
}

std::optional<Condition> DeserializeCondition(const std::wstring& text) {
    std::wistringstream stream(text);
    int version = 0;
    size_t nodes = 0;
    Condition root;
    if (!(stream >> version) || version != 1 || !ReadNode(stream, root, 0, nodes)) return std::nullopt;
    stream >> std::ws;
    if (!stream.eof()) return std::nullopt;
    return root;
}

std::wstring ConditionLabel(const Condition& node) {
    switch (node.kind) {
    case ConditionKind::All: return L"全部满足（与）";
    case ConditionKind::Any: return L"任一满足（或）";
    case ConditionKind::Not: return L"取反（非）";
    case ConditionKind::Process:
        return node.processes.empty() ? L"任一进程正在运行" : L"正在运行 · " + JoinProcesses(node.processes);
    case ConditionKind::Fullscreen:
        return L"游戏前台全屏 · " + JoinProcesses(node.processes);
    case ConditionKind::AnyFullscreen:
        return L"游戏正在全屏 · " + JoinProcesses(node.processes);
    case ConditionKind::MouseCount: {
        const wchar_t* metrics[]{L"在线", L"离线", L"可用"};
        const wchar_t* comparisons[]{L"至少", L"至多", L"正好"};
        auto label = node.comparison == CountComparison::All ? std::wstring(L"全部") :
            comparisons[static_cast<int>(node.comparison)] + std::to_wstring(node.amount) + L" 只";
        if (node.confirmedOnly) label += L"确认";
        label += metrics[static_cast<int>(node.metric)];
        if (node.scope == LinkScope::All || node.sources.empty()) return L"其他鼠标 · " + label;
        std::vector<std::wstring> names;
        for (const auto& source : node.sources) names.push_back(source.name);
        return (node.scope == LinkScope::Exclude ? L"排除 " : L"仅检测 ") + JoinProcesses(names) + L" · " + label;
    }
    case ConditionKind::Always:
        return L"始终满足";
    }
    return {};
}
