#include "rules_dialog.hpp"
#include "condition_dialog.hpp"
#include "presence.hpp"
#include "resource.h"
#include <commctrl.h>
#include <algorithm>

namespace {

constexpr const wchar_t* actions[] = {L"不操作", L"启用", L"禁用"};
constexpr auto caption = L"MouseSwitch";

struct RuleEditor {
    Rule rule;
    std::vector<Mouse> mice;
    std::vector<MouseSource> sources;
    std::vector<size_t> visibleSources;
};

struct RulesEditor {
    HINSTANCE instance;
    HWND& window;
    Config config;
    std::vector<Mouse> mice;
    std::vector<MouseSource> sources;
};

std::wstring ControlText(HWND dialog, int id) {
    HWND control = GetDlgItem(dialog, id);
    int length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    value.resize(GetWindowTextW(control, value.data(), length + 1));
    return value;
}

void FillTargetAndActions(HWND dialog, RuleEditor& state) {
    const auto labels = MouseLabels(state.mice);
    SendDlgItemMessageW(dialog, IDC_DEVICE, CB_SETDROPPEDWIDTH, 400, 0);
    for (size_t i = 0; i < state.mice.size(); ++i) {
        SendDlgItemMessageW(dialog, IDC_DEVICE, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(labels[i].c_str()));
        if (EqualName(state.mice[i].id, state.rule.mouse.id))
            SendDlgItemMessageW(dialog, IDC_DEVICE, CB_SETCURSEL, i, 0);
    }
    for (int control : {IDC_ON_START, IDC_ON_STOP}) {
        for (const auto* action : actions)
            SendDlgItemMessageW(dialog, control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(action));
    }
    SendDlgItemMessageW(dialog, IDC_ON_START, CB_SETCURSEL, static_cast<int>(state.rule.onStart), 0);
    SendDlgItemMessageW(dialog, IDC_ON_STOP, CB_SETCURSEL, static_cast<int>(state.rule.onStop), 0);
}

const Mouse* SelectedTarget(HWND dialog, const RuleEditor& state) {
    const auto selection = SendDlgItemMessageW(dialog, IDC_DEVICE, CB_GETCURSEL, 0, 0);
    if (selection < 0 || static_cast<size_t>(selection) >= state.mice.size()) return nullptr;
    return &state.mice[selection];
}

std::optional<Rule> ReadTargetAndActions(HWND dialog, const RuleEditor& state) {
    const auto target = SelectedTarget(dialog, state);
    if (!target) {
        MessageBoxW(dialog, L"请选择这条规则要控制的鼠标。", caption, MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(dialog, IDC_DEVICE));
        return std::nullopt;
    }
    const auto start = static_cast<Action>(SendDlgItemMessageW(dialog, IDC_ON_START, CB_GETCURSEL, 0, 0));
    const auto stop = static_cast<Action>(SendDlgItemMessageW(dialog, IDC_ON_STOP, CB_GETCURSEL, 0, 0));
    if (start == Action::None && stop == Action::None) {
        MessageBoxW(dialog, L"请至少选择一个要执行的动作。", caption, MB_OK | MB_ICONWARNING);
        return std::nullopt;
    }
    return Rule{*target, {}, start, stop};
}

INT_PTR CALLBACK RuleDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto state = reinterpret_cast<RuleEditor*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<RuleEditor*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        FillTargetAndActions(dialog, *state);
        SendDlgItemMessageW(dialog, IDC_PROCESSES, EM_SETLIMITTEXT, 2048, 0);
        SetDlgItemTextW(dialog, IDC_PROCESSES, JoinProcesses(state->rule.processes).c_str());
        return TRUE;
    }
    if (message != WM_COMMAND || !state) return FALSE;
    switch (LOWORD(wParam)) {
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK: {
        auto rule = ReadTargetAndActions(dialog, *state);
        if (!rule) return TRUE;
        auto names = ParseProcesses(ControlText(dialog, IDC_PROCESSES));
        if (!names || names->empty()) {
            MessageBoxW(dialog, L"请填写 EXE 文件名。多个名称用逗号分隔。", caption, MB_OK | MB_ICONWARNING);
            SetFocus(GetDlgItem(dialog, IDC_PROCESSES));
            return TRUE;
        }
        rule->processes = std::move(*names);
        state->rule = std::move(*rule);
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

INT_PTR CALLBACK LinkRuleDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto state = reinterpret_cast<RuleEditor*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<RuleEditor*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        FillTargetAndActions(dialog, *state);
        InitializeSourcePicker(dialog, state->rule.scope);
        state->visibleSources = FillSourcePicker(dialog, state->sources, SelectedTarget(dialog, *state),
            state->rule.sources);
        return TRUE;
    }
    if (message != WM_COMMAND || !state) return FALSE;
    switch (LOWORD(wParam)) {
    case IDC_DEVICE:
        if (HIWORD(wParam) == CBN_SELCHANGE) {
            const auto checked = CheckedSourcePicker(dialog, state->sources, state->visibleSources);
            state->visibleSources = FillSourcePicker(dialog, state->sources, SelectedTarget(dialog, *state), checked);
        }
        return TRUE;
    case IDC_SCOPE:
        if (HIWORD(wParam) == CBN_SELCHANGE)
            EnableWindow(GetDlgItem(dialog, IDC_SOURCES),
                SendDlgItemMessageW(dialog, IDC_SCOPE, CB_GETCURSEL, 0, 0) != static_cast<int>(LinkScope::All));
        return TRUE;
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK: {
        auto rule = ReadTargetAndActions(dialog, *state);
        if (!rule) return TRUE;
        rule->trigger = Trigger::MouseLink;
        rule->scope = static_cast<LinkScope>(SendDlgItemMessageW(dialog, IDC_SCOPE, CB_GETCURSEL, 0, 0));
        HWND list = GetDlgItem(dialog, IDC_SOURCES);
        if (rule->scope != LinkScope::All) rule->sources = CheckedSourcePicker(dialog, state->sources, state->visibleSources);
        if (rule->scope == LinkScope::Include && rule->sources.empty()) {
            MessageBoxW(dialog, L"请勾选至少一只其他鼠标。", caption, MB_OK | MB_ICONWARNING);
            SetFocus(list);
            return TRUE;
        }
        state->rule = std::move(*rule);
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

std::wstring BriefCondition(const Condition& node) {
    if (node.kind == ConditionKind::Not && !node.children.empty())
        return L"非（" + BriefCondition(node.children.front()) + L"）";
    if (node.kind != ConditionKind::All && node.kind != ConditionKind::Any) return ConditionLabel(node);
    const auto join = node.kind == ConditionKind::All ? L" 且 " : L" 或 ";
    std::wstring text;
    for (const auto& child : node.children) {
        if (!text.empty()) text += join;
        text += BriefCondition(child);
    }
    return node.children.size() > 1 ? L"（" + text + L"）" : text;
}

std::wstring RuleDescription(const Rule& rule) {
    if (rule.trigger == Trigger::Condition) return L"条件 · " + BriefCondition(rule.condition);
    if (rule.trigger == Trigger::Process) return JoinProcesses(rule.processes);
    if (rule.scope == LinkScope::All || (rule.scope == LinkScope::Exclude && rule.sources.empty())) return L"全部其他实体鼠标";
    std::vector<std::wstring> names;
    for (const auto& source : rule.sources) names.push_back(source.name);
    return (rule.scope == LinkScope::Exclude ? L"排除 " : L"仅检测 ") + JoinProcesses(names);
}

void UpdateButtons(HWND dialog, size_t count) {
    int selected = ListView_GetNextItem(GetDlgItem(dialog, IDC_RULES), -1, LVNI_SELECTED);
    EnableWindow(GetDlgItem(dialog, IDC_RULE_EDIT), selected >= 0);
    EnableWindow(GetDlgItem(dialog, IDC_RULE_REMOVE), selected >= 0);
    EnableWindow(GetDlgItem(dialog, IDC_RULE_UP), selected > 0);
    EnableWindow(GetDlgItem(dialog, IDC_RULE_DOWN), selected >= 0 && static_cast<size_t>(selected + 1) < count);
}

void FillRules(HWND dialog, RulesEditor& state, int selected) {
    HWND list = GetDlgItem(dialog, IDC_RULES);
    ListView_DeleteAllItems(list);
    for (size_t i = 0; i < state.config.rules.size(); ++i) {
        auto& rule = state.config.rules[i];
        auto names = RuleDescription(rule);
        if (rule.trigger != Trigger::Condition &&
            std::any_of(state.config.rules.begin(), state.config.rules.end(), [&](const auto& other) {
                return other.trigger == Trigger::Condition && SameMouse(rule.mouse.id, other.mouse.id);
            })) names += L" · 由条件规则接管";
        LVITEMW row{};
        row.mask = LVIF_TEXT;
        row.iItem = static_cast<int>(i);
        row.pszText = rule.mouse.name.data();
        const auto index = ListView_InsertItem(list, &row);
        ListView_SetItemText(list, index, 1, names.data());
        ListView_SetItemText(list, index, 2, const_cast<wchar_t*>(actions[static_cast<int>(rule.onStart)]));
        const auto secondary = rule.trigger == Trigger::Condition ? L"—" : actions[static_cast<int>(rule.onStop)];
        ListView_SetItemText(list, index, 3, const_cast<wchar_t*>(secondary));
    }
    if (selected >= 0) {
        ListView_SetItemState(list, selected, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, selected, FALSE);
    }
    UpdateButtons(dialog, state.config.rules.size());
}

void OpenRule(HWND dialog, RulesEditor& state, int selected, Trigger trigger = Trigger::Process) {
    RuleEditor editor{selected >= 0 ? state.config.rules[selected] : Rule{}, state.mice, state.sources};
    if (selected < 0) {
        editor.rule.trigger = trigger;
        if (trigger == Trigger::MouseLink) editor.rule.scope = LinkScope::Include;
    }
    const bool link = editor.rule.trigger == Trigger::MouseLink;
    if (link) {
        for (const auto& source : editor.rule.sources) {
            if (std::none_of(editor.sources.begin(), editor.sources.end(), [&](const auto& choice) {
                    return EqualName(source.id, choice.source.id);
                })) editor.sources.push_back({source, LinkState::Unknown, true});
        }
    }
    if (editor.rule.trigger == Trigger::Condition) {
        if (!EditConditionRule(state.instance, dialog, editor.rule, editor.mice, editor.sources)) return;
    } else if (DialogBoxParamW(state.instance, MAKEINTRESOURCEW(link ? IDD_LINK_RULE : IDD_RULE), dialog,
            link ? LinkRuleDialog : RuleDialog, reinterpret_cast<LPARAM>(&editor)) != IDOK) return;
    if (selected >= 0) {
        state.config.rules[selected] = std::move(editor.rule);
    } else {
        selected = static_cast<int>(state.config.rules.size());
        state.config.rules.push_back(std::move(editor.rule));
    }
    FillRules(dialog, state, selected);
    SetFocus(GetDlgItem(dialog, IDC_RULES));
}

INT_PTR CALLBACK RulesDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto state = reinterpret_cast<RulesEditor*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<RulesEditor*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        state->window = dialog;
        const auto icon = LoadIconW(state->instance, MAKEINTRESOURCEW(IDI_MOUSE));
        SendMessageW(dialog, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(dialog, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        HWND list = GetDlgItem(dialog, IDC_RULES);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        RECT area{};
        GetClientRect(list, &area);
        const int widths[] = {32, 40, 14, 14};
        const wchar_t* headers[] = {L"要控制的鼠标", L"触发条件", L"满足／启动", L"退出／离线"};
        const int total = area.right - GetSystemMetrics(SM_CXVSCROLL);
        for (int i = 0; i < 4; ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = const_cast<wchar_t*>(headers[i]);
            column.cx = total * widths[i] / 100;
            ListView_InsertColumn(list, i, &column);
        }
        CheckDlgButton(dialog, IDC_AUTO, state->config.automatic ? BST_CHECKED : BST_UNCHECKED);
        FillRules(dialog, *state, state->config.rules.empty() ? -1 : 0);
        return TRUE;
    }
    if (!state) return FALSE;
    if (message == WM_DESTROY) {
        state->window = nullptr;
        return FALSE;
    }
    HWND list = GetDlgItem(dialog, IDC_RULES);
    int selected = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (message == WM_NOTIFY) {
        const auto* notification = reinterpret_cast<NMHDR*>(lParam);
        if (notification->idFrom == IDC_RULES && notification->code == LVN_ITEMCHANGED)
            UpdateButtons(dialog, state->config.rules.size());
        if (notification->idFrom == IDC_RULES && notification->code == NM_DBLCLK && selected >= 0)
            OpenRule(dialog, *state, selected);
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDC_RULE_ADD:
        OpenRule(dialog, *state, -1);
        return TRUE;
    case IDC_LINK_ADD:
        OpenRule(dialog, *state, -1, Trigger::MouseLink);
        return TRUE;
    case IDC_CONDITION_ADD:
        OpenRule(dialog, *state, -1, Trigger::Condition);
        return TRUE;
    case IDC_RULE_EDIT:
        if (selected >= 0) OpenRule(dialog, *state, selected);
        return TRUE;
    case IDC_RULE_REMOVE:
        if (selected >= 0) {
            state->config.rules.erase(state->config.rules.begin() + selected);
            const int last = static_cast<int>(state->config.rules.size()) - 1;
            FillRules(dialog, *state, (std::min)(selected, last));
        }
        return TRUE;
    case IDC_RULE_UP:
    case IDC_RULE_DOWN: {
        if (selected < 0) return TRUE;
        const int destination = selected + (LOWORD(wParam) == IDC_RULE_UP ? -1 : 1);
        if (destination >= 0 && static_cast<size_t>(destination) < state->config.rules.size()) {
            std::swap(state->config.rules[selected], state->config.rules[destination]);
            FillRules(dialog, *state, destination);
        }
        return TRUE;
    }
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK: {
        state->config.automatic = IsDlgButtonChecked(dialog, IDC_AUTO) == BST_CHECKED;
        const auto error = SaveConfig(state->config);
        if (error != ERROR_SUCCESS) {
            MessageBoxW(dialog, ErrorText(error).c_str(), caption, MB_OK | MB_ICONERROR);
            return TRUE;
        }
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

} // namespace

bool EditRules(HINSTANCE instance, HWND owner, HWND& window, Config& config, const std::vector<Mouse>& mice, const std::vector<MouseSource>& sources) {
    RulesEditor state{instance, window, config, mice, sources};
    for (auto& rule : state.config.rules) {
        auto found = std::find_if(mice.begin(), mice.end(), [&](const auto& mouse) {
            return SameMouse(mouse.id, rule.mouse.id);
        });
        if (found != mice.end()) rule.mouse = *found;
        if (std::none_of(state.mice.begin(), state.mice.end(), [&](const auto& mouse) {
                return SameMouse(mouse.id, rule.mouse.id);
            })) state.mice.push_back(rule.mouse);
    }
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETTINGS), nullptr,
        RulesDialog, reinterpret_cast<LPARAM>(&state));
    if (result == -1) MessageBoxW(owner, ErrorText(GetLastError()).c_str(), caption, MB_OK | MB_ICONERROR);
    if (result != IDOK) return false;
    config = std::move(state.config);
    return true;
}

std::vector<std::wstring> MouseLabels(const std::vector<Mouse>& mice) {
    std::vector<std::wstring> labels;
    for (size_t i = 0; i < mice.size(); ++i) {
        auto label = mice[i].name;
        size_t matches = 0, ordinal = 0;
        for (size_t j = 0; j < mice.size(); ++j) {
            if (!EqualName(mice[i].name, mice[j].name)) continue;
            ++matches;
            if (j <= i) ++ordinal;
        }
        if (matches > 1) label += L"（" + std::to_wstring(ordinal) + L"）";
        if (ReadMouseGroup(mice[i].id) == MouseState::Missing) label += L" · 未连接";
        labels.push_back(std::move(label));
    }
    return labels;
}
