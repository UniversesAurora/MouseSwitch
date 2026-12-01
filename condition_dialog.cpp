#include "condition_dialog.hpp"
#include "presence.hpp"
#include "resource.h"
#include "rules_dialog.hpp"

#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
#include <initializer_list>

namespace {

constexpr auto title = L"MouseSwitch";
constexpr const wchar_t* kinds[]{
    L"全部满足（与）", L"任一满足（或）", L"取反（非）", L"进程正在运行", L"鼠标数量", L"始终满足",
    L"游戏前台全屏", L"游戏正在全屏"
};

LRESULT Choice(HWND dialog, int id) { return SendDlgItemMessageW(dialog, id, CB_GETCURSEL, 0, 0); }

void AddChoice(HWND dialog, int id, const wchar_t* label) {
    SendDlgItemMessageW(dialog, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
}

void Choices(HWND dialog, int id, std::initializer_list<const wchar_t*> labels, int current) {
    for (const auto* label : labels) AddChoice(dialog, id, label);
    SendDlgItemMessageW(dialog, id, CB_SETCURSEL, current, 0);
}

bool Group(ConditionKind kind) {
    return kind == ConditionKind::All || kind == ConditionKind::Any || kind == ConditionKind::Not;
}

bool UsesExecutable(ConditionKind kind) {
    return kind == ConditionKind::Process || kind == ConditionKind::Fullscreen || kind == ConditionKind::AnyFullscreen;
}

void EnableSources(HWND dialog) {
    EnableWindow(GetDlgItem(dialog, IDC_SOURCES), Choice(dialog, IDC_SCOPE) != static_cast<int>(LinkScope::All));
}

void Info(HWND dialog, const wchar_t* message) {
    MessageBoxW(dialog, message, title, MB_OK | MB_ICONINFORMATION);
}

void ChooseExecutable(HWND dialog) {
    wchar_t file[32768]{};
    OPENFILENAMEW chooser{sizeof(chooser)};
    chooser.hwndOwner = dialog;
    chooser.lpstrFilter = L"可执行文件 (*.exe)\0*.exe\0\0";
    chooser.lpstrFile = file;
    chooser.nMaxFile = ARRAYSIZE(file);
    chooser.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&chooser)) return;
    wchar_t existing[2049]{};
    GetDlgItemTextW(dialog, IDC_PROCESSES, existing, ARRAYSIZE(existing));
    std::wstring names(existing);
    if (!names.empty()) names += L", ";
    names += file + chooser.nFileOffset;
    if (auto parsed = ParseProcesses(std::move(names)); parsed && !parsed->empty()) {
        const auto list = JoinProcesses(*parsed);
        if (list.size() <= 2048) {
            SetDlgItemTextW(dialog, IDC_PROCESSES, list.c_str());
            return;
        }
    }
    Info(dialog, L"无法添加这个 EXE。请检查已有的文件名和列表长度。");
}

INT_PTR CALLBACK ProcessDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        const auto node = reinterpret_cast<Condition*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        if (node->kind == ConditionKind::Fullscreen) {
            SetWindowTextW(dialog, L"游戏前台全屏");
            SetDlgItemTextW(dialog, IDC_PROCESS_PROMPT, L"以下任一游戏窗口位于前台且覆盖整个屏幕(&P)");
        } else if (node->kind == ConditionKind::AnyFullscreen) {
            SetWindowTextW(dialog, L"游戏正在全屏");
            SetDlgItemTextW(dialog, IDC_PROCESS_PROMPT, L"以下任一游戏窗口覆盖整个屏幕，允许切到后台(&P)");
        }
        SendDlgItemMessageW(dialog, IDC_PROCESSES, EM_SETLIMITTEXT, 2048, 0);
        SetDlgItemTextW(dialog, IDC_PROCESSES, JoinProcesses(node->processes).c_str());
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wParam) == IDCANCEL) { EndDialog(dialog, IDCANCEL); return TRUE; }
    if (LOWORD(wParam) == IDC_CHOOSE_EXE) { ChooseExecutable(dialog); return TRUE; }
    if (LOWORD(wParam) != IDOK) return FALSE;
    wchar_t names[2049]{};
    GetDlgItemTextW(dialog, IDC_PROCESSES, names, ARRAYSIZE(names));
    auto parsed = ParseProcesses(names);
    if (!parsed || parsed->empty()) {
        Info(dialog, L"请填写至少一个有效的进程文件名。");
        return TRUE;
    }
    auto node = reinterpret_cast<Condition*>(GetWindowLongPtrW(dialog, DWLP_USER));
    node->processes = std::move(*parsed);
    EndDialog(dialog, IDOK);
    return TRUE;
}

INT_PTR CALLBACK GroupDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        const auto node = reinterpret_cast<Condition*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        Choices(dialog, IDC_NODE_KIND, {kinds[0], kinds[1], kinds[2]}, static_cast<int>(node->kind));
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wParam) == IDCANCEL) { EndDialog(dialog, IDCANCEL); return TRUE; }
    if (LOWORD(wParam) != IDOK) return FALSE;
    auto node = reinterpret_cast<Condition*>(GetWindowLongPtrW(dialog, DWLP_USER));
    const auto kind = static_cast<ConditionKind>(Choice(dialog, IDC_NODE_KIND));
    if (kind == ConditionKind::Not && node->children.size() > 1) {
        Info(dialog, L"「非」只接受一个子条件。多条子条件可以先放进同一个「与」或「或」分组。");
        return TRUE;
    }
    node->kind = kind;
    EndDialog(dialog, IDOK);
    return TRUE;
}

struct CountEditor {
    Condition& node;
    const Mouse* target;
    std::vector<MouseSource> sources;
    std::vector<size_t> visible;
};

INT_PTR CALLBACK CountDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto state = reinterpret_cast<CountEditor*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<CountEditor*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        const auto& node = state->node;
        InitializeSourcePicker(dialog, node.scope);
        state->visible = FillSourcePicker(dialog, state->sources, state->target, node.sources);
        Choices(dialog, IDC_MOUSE_METRIC, {L"在线", L"离线", L"可用（在线且已启用）"}, static_cast<int>(node.metric));
        Choices(dialog, IDC_COUNT_COMPARE, {L"至少", L"至多", L"正好", L"全部"}, static_cast<int>(node.comparison));
        SetDlgItemInt(dialog, IDC_COUNT_AMOUNT, node.amount, FALSE);
        SendDlgItemMessageW(dialog, IDC_COUNT_AMOUNT, EM_SETLIMITTEXT, 3, 0);
        EnableWindow(GetDlgItem(dialog, IDC_COUNT_AMOUNT), node.comparison != CountComparison::All);
        CheckDlgButton(dialog, IDC_CONFIRMED_ONLY, node.confirmedOnly ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    if (!state || message != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDC_SCOPE:
        if (HIWORD(wParam) == CBN_SELCHANGE) EnableSources(dialog);
        return TRUE;
    case IDC_COUNT_COMPARE:
        if (HIWORD(wParam) == CBN_SELCHANGE)
            EnableWindow(GetDlgItem(dialog, IDC_COUNT_AMOUNT), Choice(dialog, IDC_COUNT_COMPARE) != static_cast<int>(CountComparison::All));
        return TRUE;
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK: {
        const auto scope = static_cast<LinkScope>(Choice(dialog, IDC_SCOPE));
        auto selected = scope == LinkScope::All ? std::vector<SourceRef>{} :
            CheckedSourcePicker(dialog, state->sources, state->visible);
        if (scope == LinkScope::Include && selected.empty()) {
            Info(dialog, L"请勾选至少一只其他鼠标。");
            return TRUE;
        }
        BOOL valid = FALSE;
        const auto amount = GetDlgItemInt(dialog, IDC_COUNT_AMOUNT, &valid, FALSE);
        const auto comparison = static_cast<CountComparison>(Choice(dialog, IDC_COUNT_COMPARE));
        if (comparison != CountComparison::All && (!valid || amount > 999)) {
            Info(dialog, L"请填写 0 到 999 之间的数量。");
            return TRUE;
        }
        auto& node = state->node;
        node.scope = scope;
        node.sources = std::move(selected);
        node.metric = static_cast<MouseMetric>(Choice(dialog, IDC_MOUSE_METRIC));
        node.comparison = comparison;
        if (valid) node.amount = amount;
        node.confirmedOnly = IsDlgButtonChecked(dialog, IDC_CONFIRMED_ONLY) == BST_CHECKED;
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

using Path = std::vector<size_t>;

struct TreeEditor {
    HINSTANCE instance;
    Rule& draft;
    const std::vector<Mouse>& mice;
    const std::vector<MouseSource>& sources;
    std::vector<Path> paths;
};

const Mouse* Target(HWND dialog, const TreeEditor& state) {
    const auto picked = Choice(dialog, IDC_DEVICE);
    return picked >= 0 && static_cast<size_t>(picked) < state.mice.size() ? &state.mice[picked] : nullptr;
}

Condition& NodeAt(Condition& root, const Path& path) {
    auto node = &root;
    for (auto index : path) node = &node->children[index];
    return *node;
}

Path SelectedPath(HWND tree, const TreeEditor& state) {
    TVITEMW item{};
    item.mask = TVIF_PARAM;
    item.hItem = TreeView_GetSelection(tree);
    if (!item.hItem || !TreeView_GetItem(tree, &item)) return {};
    const auto index = static_cast<size_t>(item.lParam);
    return index < state.paths.size() ? state.paths[index] : Path{};
}

void InsertNode(HWND tree, TreeEditor& state, const Condition& node, HTREEITEM parent, Path& path,
        const Path& selected, HTREEITEM& focus) {
    auto text = ConditionLabel(node);
    TVINSERTSTRUCTW item{};
    item.hParent = parent;
    item.hInsertAfter = TVI_LAST;
    item.item.mask = TVIF_TEXT | TVIF_PARAM;
    item.item.pszText = text.data();
    item.item.lParam = static_cast<LPARAM>(state.paths.size());
    auto added = TreeView_InsertItem(tree, &item);
    if (!added) return;
    state.paths.push_back(path);
    if (path == selected) focus = added;
    for (size_t i = 0; i < node.children.size(); ++i) {
        path.push_back(i);
        InsertNode(tree, state, node.children[i], added, path, selected, focus);
        path.pop_back();
    }
    if (!node.children.empty()) TreeView_Expand(tree, added, TVE_EXPAND);
}

void RefreshTree(HWND tree, TreeEditor& state, const Path& selected) {
    TreeView_DeleteAllItems(tree);
    state.paths.clear();
    Path path;
    HTREEITEM focus = nullptr;
    InsertNode(tree, state, state.draft.condition, TVI_ROOT, path, selected, focus);
    TreeView_SelectItem(tree, focus ? focus : TreeView_GetRoot(tree));
}

bool EditNode(HWND dialog, const TreeEditor& state, Condition& node) {
    if (UsesExecutable(node.kind))
        return DialogBoxParamW(state.instance, MAKEINTRESOURCEW(IDD_CONDITION_PROCESS), dialog,
            ProcessDialog, reinterpret_cast<LPARAM>(&node)) == IDOK;
    if (node.kind == ConditionKind::MouseCount) {
        CountEditor count{node, Target(dialog, state), state.sources};
        for (const auto& source : node.sources) {
            if (std::none_of(count.sources.begin(), count.sources.end(), [&](const auto& item) {
                    return EqualName(source.id, item.source.id);
                })) count.sources.push_back({source, LinkState::Unknown, true});
        }
        return DialogBoxParamW(state.instance, MAKEINTRESOURCEW(IDD_CONDITION_COUNT), dialog,
            CountDialog, reinterpret_cast<LPARAM>(&count)) == IDOK;
    }
    if (Group(node.kind))
        return DialogBoxParamW(state.instance, MAKEINTRESOURCEW(IDD_CONDITION_GROUP), dialog,
            GroupDialog, reinterpret_cast<LPARAM>(&node)) == IDOK;
    return false;
}

void RemoveTargetSources(Condition& node, const Mouse& target, const std::vector<MouseSource>& sources) {
    if (node.kind == ConditionKind::MouseCount) {
        node.sources.erase(std::remove_if(node.sources.begin(), node.sources.end(), [&](const SourceRef& ref) {
            const auto live = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
                return EqualName(item.source.id, ref.id);
            });
            return live != sources.end() ? IsControlledLinkSource(target, *live) :
                IsControlledLinkSource(target, {ref, LinkState::Unknown, false});
        }), node.sources.end());
    }
    for (auto& child : node.children) RemoveTargetSources(child, target, sources);
}

void TreeAction(HWND dialog, TreeEditor& state, int control) {
    HWND tree = GetDlgItem(dialog, IDC_CONDITION_TREE);
    auto path = SelectedPath(tree, state);
    auto& root = state.draft.condition;
    if (control == IDC_NODE_EDIT) {
        if (EditNode(dialog, state, NodeAt(root, path))) RefreshTree(tree, state, path);
        return;
    }
    if (control == IDC_NODE_REMOVE) {
        if (path.empty()) {
            root = {};
        } else {
            const auto index = path.back();
            path.pop_back();
            auto& children = NodeAt(root, path).children;
            children.erase(children.begin() + index);
        }
        RefreshTree(tree, state, path);
        return;
    }
    if (state.paths.size() >= maxConditionNodes) {
        Info(dialog, L"条件节点已达上限。");
        return;
    }
    const auto kind = static_cast<ConditionKind>(Choice(dialog, IDC_NODE_KIND));
    Condition added;
    added.kind = kind;
    if (control == IDC_NODE_WRAP) {
        if (!Group(kind)) {
            Info(dialog, L"请选择「与」「或」或「非」作为外层分组。");
            return;
        }
        if (std::any_of(state.paths.begin(), state.paths.end(), [&](const auto& candidate) {
                return candidate.size() + 1 >= maxConditionDepth && candidate.size() >= path.size() &&
                    std::equal(path.begin(), path.end(), candidate.begin());
            })) {
            Info(dialog, L"条件分组已达到最大嵌套层数。");
            return;
        }
        auto& picked = NodeAt(root, path);
        added.children.push_back(std::move(picked));
        picked = std::move(added);
    } else {
        if (!Group(NodeAt(root, path).kind) && !path.empty()) path.pop_back();
        auto& parent = NodeAt(root, path);
        if (!Group(parent.kind)) {
            Info(dialog, L"请先给当前条件外套一个分组。");
            return;
        }
        if (parent.kind == ConditionKind::Not && !parent.children.empty()) {
            Info(dialog, L"「非」只接受一个子条件。");
            return;
        }
        if (path.size() + 1 >= maxConditionDepth) {
            Info(dialog, L"条件分组已达到最大嵌套层数。");
            return;
        }
        if ((UsesExecutable(kind) || kind == ConditionKind::MouseCount) &&
            !EditNode(dialog, state, added)) return;
        parent.children.push_back(std::move(added));
        path.push_back(parent.children.size() - 1);
    }
    RefreshTree(tree, state, path);
}

INT_PTR CALLBACK ConditionDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto state = reinterpret_cast<TreeEditor*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<TreeEditor*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        const auto labels = MouseLabels(state->mice);
        for (size_t i = 0; i < labels.size(); ++i) {
            AddChoice(dialog, IDC_DEVICE, labels[i].c_str());
            if (EqualName(state->mice[i].id, state->draft.mouse.id))
                SendDlgItemMessageW(dialog, IDC_DEVICE, CB_SETCURSEL, i, 0);
        }
        Choices(dialog, IDC_ON_START, {L"保持当前状态", L"启用", L"禁用"}, static_cast<int>(state->draft.onStart));
        for (const auto* label : kinds) AddChoice(dialog, IDC_NODE_KIND, label);
        SendDlgItemMessageW(dialog, IDC_NODE_KIND, CB_SETCURSEL, static_cast<int>(ConditionKind::Process), 0);
        RefreshTree(GetDlgItem(dialog, IDC_CONDITION_TREE), *state, {});
        return TRUE;
    }
    if (!state) return FALSE;
    if (message == WM_NOTIFY) {
        const auto notice = reinterpret_cast<NMHDR*>(lParam);
        if (notice->idFrom == IDC_CONDITION_TREE && notice->code == NM_DBLCLK) {
            TreeAction(dialog, *state, IDC_NODE_EDIT);
            return TRUE;
        }
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDC_NODE_ADD:
    case IDC_NODE_WRAP:
    case IDC_NODE_EDIT:
    case IDC_NODE_REMOVE:
        TreeAction(dialog, *state, LOWORD(wParam));
        return TRUE;
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK: {
        const auto mouse = Target(dialog, *state);
        if (!mouse) { Info(dialog, L"请先选择要控制的鼠标。"); return TRUE; }
        auto candidate = state->draft.condition;
        RemoveTargetSources(candidate, *mouse, state->sources);
        if (!ValidCondition(candidate)) {
            Info(dialog, L"请补全条件。分组需要子条件，「非」只能有一个，指定鼠标范围时至少选择一只其他鼠标。");
            return TRUE;
        }
        state->draft.condition = std::move(candidate);
        state->draft.mouse = *mouse;
        state->draft.onStart = static_cast<Action>(Choice(dialog, IDC_ON_START));
        state->draft.onStop = Action::None;
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

} // namespace

void InitializeSourcePicker(HWND dialog, LinkScope scope) {
    Choices(dialog, IDC_SCOPE, {L"全部其他实体鼠标", L"只检测所选鼠标", L"排除所选鼠标"}, static_cast<int>(scope));
    HWND list = GetDlgItem(dialog, IDC_SOURCES);
    ListView_SetExtendedListViewStyle(list,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_CHECKBOXES | LVS_EX_LABELTIP);
    RECT area{};
    GetClientRect(list, &area);
    const int available = area.right - GetSystemMetrics(SM_CXVSCROLL);
    const wchar_t* headers[]{L"监测鼠标", L"连接状态"};
    for (int i = 0; i < 2; ++i) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH;
        column.cx = available * (i == 0 ? 68 : 32) / 100;
        column.pszText = const_cast<wchar_t*>(headers[i]);
        ListView_InsertColumn(list, i, &column);
    }
    EnableSources(dialog);
}

std::vector<size_t> FillSourcePicker(HWND dialog, const std::vector<MouseSource>& sources,
        const Mouse* target, const std::vector<SourceRef>& checked) {
    HWND list = GetDlgItem(dialog, IDC_SOURCES);
    ListView_DeleteAllItems(list);
    std::vector<size_t> visible;
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& source = sources[i];
        if (target && IsControlledLinkSource(*target, source)) continue;
        auto status = LinkStateLabel(source);
        LVITEMW row{};
        row.mask = LVIF_TEXT;
        row.iItem = static_cast<int>(visible.size());
        row.pszText = const_cast<wchar_t*>(source.source.name.c_str());
        const auto index = ListView_InsertItem(list, &row);
        if (index < 0) continue;
        visible.push_back(i);
        ListView_SetItemText(list, index, 1, status.data());
        if (std::any_of(checked.begin(), checked.end(), [&](const auto& selected) {
                return EqualName(selected.id, source.source.id);
            })) ListView_SetCheckState(list, index, TRUE);
    }
    return visible;
}

std::vector<SourceRef> CheckedSourcePicker(HWND dialog, const std::vector<MouseSource>& sources,
        const std::vector<size_t>& visible) {
    HWND list = GetDlgItem(dialog, IDC_SOURCES);
    std::vector<SourceRef> selected;
    for (size_t i = 0; i < visible.size(); ++i) {
        if (ListView_GetCheckState(list, static_cast<int>(i))) selected.push_back(sources[visible[i]].source);
    }
    return selected;
}

bool EditConditionRule(HINSTANCE instance, HWND owner, Rule& draft,
        const std::vector<Mouse>& mice, const std::vector<MouseSource>& sources) {
    TreeEditor state{instance, draft, mice, sources};
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_CONDITION_RULE), owner,
        ConditionDialog, reinterpret_cast<LPARAM>(&state));
    if (result == -1) Info(owner, ErrorText(GetLastError()).c_str());
    return result == IDOK;
}
