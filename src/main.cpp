#include "common.h"
#include "shell_watcher.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace rfw {
namespace {

constexpr const wchar_t* kWindowClassName = L"RecentFoldersWatcherHiddenWindow";
constexpr const wchar_t* kSingleInstanceMutex = L"Local\\RecentFoldersWatcher_SingleInstance_v1";
constexpr const wchar_t* kRunKeyPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName = L"RecentFoldersWatcher";

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT kTrayIconId = 1;

constexpr UINT_PTR kTimerPollId = 100;
constexpr UINT_PTR kTimerDebounceId = 101;
constexpr UINT_PTR kTimerRestoreScrollId = 102;
constexpr UINT kDebounceDelayMs = 70;
constexpr UINT kRestoreScrollDelayMs = 140;

struct TreeScrollState {
    HWND tree_hwnd = nullptr;
    int scroll_pos = 0;
    HTREEITEM first_visible = nullptr;
    HTREEITEM next_visible = nullptr;
    ULONGLONG lock_until_tick = 0;
};

HWND FindNavPaneTreeView(HWND explorer_hwnd) {
    if (!explorer_hwnd || !IsWindow(explorer_hwnd)) {
        return nullptr;
    }
    HWND found = nullptr;
    EnumChildWindows(
        explorer_hwnd,
        [](HWND child, LPARAM lp) -> BOOL {
            wchar_t cls[64]{};
            if (GetClassNameW(child, cls, 64) > 0 && wcscmp(cls, L"SysTreeView32") == 0) {
                HWND parent = GetParent(child);
                wchar_t pcls[64]{};
                if (parent && GetClassNameW(parent, pcls, 64) > 0 &&
                    wcscmp(pcls, L"NamespaceTreeControl") == 0) {
                    *reinterpret_cast<HWND*>(lp) = child;
                    return FALSE;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}

int GetTreeVertScrollPos(HWND htree) {
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_POS;
    return GetScrollInfo(htree, SB_VERT, &si) ? si.nPos : 0;
}

bool IsTreeFocused(HWND explorer_hwnd, HWND htree) {
    if (!explorer_hwnd || !htree) {
        return false;
    }
    const DWORD tid = GetWindowThreadProcessId(explorer_hwnd, nullptr);
    if (tid == 0) {
        return false;
    }
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (!GetGUIThreadInfo(tid, &gti)) {
        return false;
    }
    return gti.hwndFocus == htree;
}

void RestoreTreeScrollPosition(HWND htree, const TreeScrollState& saved) {
    if (!htree || !IsWindow(htree)) {
        return;
    }
    int cur_pos = GetTreeVertScrollPos(htree);
    if (cur_pos == saved.scroll_pos) {
        return;
    }

    if (saved.scroll_pos <= 0) {
        SendMessageW(htree, WM_VSCROLL, SB_TOP, 0);
        return;
    }

    if (saved.first_visible) {
        SendMessageW(htree, TVM_SELECTITEM, TVGN_FIRSTVISIBLE,
                     reinterpret_cast<LPARAM>(saved.first_visible));
        cur_pos = GetTreeVertScrollPos(htree);
        if (cur_pos == saved.scroll_pos) {
            return;
        }
    }

    if (saved.next_visible) {
        SendMessageW(htree, TVM_SELECTITEM, TVGN_FIRSTVISIBLE,
                     reinterpret_cast<LPARAM>(saved.next_visible));
        SendMessageW(htree, WM_VSCROLL, SB_LINEUP, 0);
        cur_pos = GetTreeVertScrollPos(htree);
        if (cur_pos == saved.scroll_pos) {
            return;
        }
    }

    // Fallback: step exact row delta with SB_LINEUP/SB_LINEDOWN (reliable on ComCtl32 v6 SysTreeView32).
    int delta = cur_pos - saved.scroll_pos;
    if (delta > 60) {
        delta = 60;
    } else if (delta < -60) {
        delta = -60;
    }
    const WPARAM step_cmd = (delta > 0) ? SB_LINEUP : SB_LINEDOWN;
    const int steps = std::abs(delta);
    for (int i = 0; i < steps; ++i) {
        SendMessageW(htree, WM_VSCROLL, step_cmd, 0);
    }
}

constexpr UINT kCmdToggleAutoStart = 1001;
constexpr UINT kCmdOpenConfig = 1002;
constexpr UINT kCmdClearHistory = 1003;
constexpr UINT kCmdExit = 1004;

std::uint64_t NowUnixMs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

bool IsAutoStartEnabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    const LSTATUS st = RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &bytes);
    RegCloseKey(hkey);
    return st == ERROR_SUCCESS && type == REG_SZ && bytes > sizeof(wchar_t);
}

bool SetAutoStartEnabled(bool enable) {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }

    LSTATUS st = ERROR_SUCCESS;
    if (enable) {
        std::wstring exe(MAX_PATH, L'\0');
        for (;;) {
            const DWORD written = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
            if (written == 0 || exe.size() >= 32768) {
                RegCloseKey(hkey);
                return false;
            }
            if (written < exe.size() - 1) {
                exe.resize(written);
                break;
            }
            exe.resize(exe.size() * 2);
        }
        const std::wstring value = L"\"" + exe + L"\"";
        const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
        st = RegSetValueExW(hkey, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    } else {
        st = RegDeleteValueW(hkey, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) {
            st = ERROR_SUCCESS;
        }
    }

    RegCloseKey(hkey);
    return st == ERROR_SUCCESS;
}

class App {
public:
    bool Init(HINSTANCE hinstance) {
        hinstance_ = hinstance;
        config_ = LoadOrCreateConfig();
        store_.SetMaxEntries(config_.max_entries);
        store_.SetExcludedPrefixes(config_.exclude_prefixes);

        LoadHistoryFile(config_.history_file, store_);
        store_.Prune([](const std::wstring& p) { return DirectoryExists(p); });

        wm_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &App::StaticWndProc;
        wc.hInstance = hinstance_;
        wc.lpszClassName = kWindowClassName;
        if (!RegisterClassExW(&wc)) {
            return false;
        }

        hwnd_ = CreateWindowExW(0, kWindowClassName, L"RecentFoldersWatcher", 0,
                                0, 0, 0, 0, nullptr, nullptr, hinstance_, this);
        if (!hwnd_) {
            return false;
        }

        LoadTrayIcon();
        AddTrayIcon();

        instance_for_hook_ = this;
        fg_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                   &App::WinEventProc, 0, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        name_hook_ = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, nullptr,
                                     &App::WinEventProc, 0, 0,
                                     WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        scroll_hook_ = SetWinEventHook(EVENT_OBJECT_VALUECHANGE, EVENT_OBJECT_VALUECHANGE, nullptr,
                                       &App::WinEventProc, 0, 0,
                                       WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        sel_hook_ = SetWinEventHook(EVENT_OBJECT_SELECTION, EVENT_OBJECT_SELECTION, nullptr,
                                    &App::WinEventProc, 0, 0,
                                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

        SweepAndNotify(true);
        SetTimer(hwnd_, kTimerPollId, config_.poll_interval_ms, nullptr);
        return true;
    }

    int Run() {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

    void Shutdown() {
        if (shutdown_done_) {
            return;
        }
        shutdown_done_ = true;

        if (hwnd_) {
            KillTimer(hwnd_, kTimerPollId);
            KillTimer(hwnd_, kTimerDebounceId);
            KillTimer(hwnd_, kTimerRestoreScrollId);
            RemoveTrayIcon();
        }

        if (fg_hook_) {
            UnhookWinEvent(fg_hook_);
            fg_hook_ = nullptr;
        }
        if (name_hook_) {
            UnhookWinEvent(name_hook_);
            name_hook_ = nullptr;
        }
        if (scroll_hook_) {
            UnhookWinEvent(scroll_hook_);
            scroll_hook_ = nullptr;
        }
        if (sel_hook_) {
            UnhookWinEvent(sel_hook_);
            sel_hook_ = nullptr;
        }
        instance_for_hook_ = nullptr;

        SaveHistoryFile(config_.history_file, store_);

        if (tray_icon_) {
            DestroyIcon(tray_icon_);
            tray_icon_ = nullptr;
        }
    }

private:
    static App* instance_for_hook_;

    static void CALLBACK WinEventProc(HWINEVENTHOOK,
                                      DWORD event,
                                      HWND hwnd,
                                      LONG id_object,
                                      LONG,
                                      DWORD,
                                      DWORD) {
        if (!instance_for_hook_ || !instance_for_hook_->hwnd_) {
            return;
        }
        if (event == EVENT_OBJECT_SELECTION) {
            if (id_object == OBJID_CLIENT && hwnd) {
                wchar_t cls[64]{};
                if (GetClassNameW(hwnd, cls, 64) > 0 && wcscmp(cls, L"SysTreeView32") == 0) {
                    HWND top = GetAncestor(hwnd, GA_ROOT);
                    if (top) {
                        instance_for_hook_->OnTreeSelectionChanged(top, hwnd);
                    }
                }
            }
            return;
        }
        if (event == EVENT_OBJECT_VALUECHANGE) {
            if (id_object == OBJID_VSCROLL && hwnd) {
                wchar_t cls[64]{};
                if (GetClassNameW(hwnd, cls, 64) > 0 && wcscmp(cls, L"SysTreeView32") == 0) {
                    HWND top = GetAncestor(hwnd, GA_ROOT);
                    if (top) {
                        instance_for_hook_->OnTreeScrolled(top, hwnd);
                    }
                }
            }
            return;
        }
        if (event == EVENT_OBJECT_NAMECHANGE && id_object != OBJID_WINDOW) {
            return;
        }
        if (hwnd) {
            wchar_t cls[64]{};
            if (GetClassNameW(hwnd, cls, 64) > 0 &&
                (wcscmp(cls, L"CabinetWClass") == 0 || wcscmp(cls, L"ExploreWClass") == 0)) {
                if (event == EVENT_OBJECT_NAMECHANGE) {
                    instance_for_hook_->LockTreeScrollOnNavStart(hwnd);
                }
                SetTimer(instance_for_hook_->hwnd_, kTimerDebounceId, kDebounceDelayMs, nullptr);
            }
        }
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        App* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<App*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->WndProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (wm_taskbar_created_ != 0 && msg == wm_taskbar_created_) {
            watcher_.ResetCom();
            AddTrayIcon();
            return 0;
        }

        switch (msg) {
            case WM_TIMER:
                if (wp == kTimerDebounceId) {
                    KillTimer(hwnd, kTimerDebounceId);
                    SweepAndNotify(false);
                } else if (wp == kTimerPollId) {
                    SweepAndNotify(false);
                } else if (wp == kTimerRestoreScrollId) {
                    KillTimer(hwnd, kTimerRestoreScrollId);
                    if (pending_restore_explorer_) {
                        auto it = tree_scroll_.find(pending_restore_explorer_);
                        if (it != tree_scroll_.end()) {
                            RestoreTreeScrollPosition(it->second.tree_hwnd, it->second);
                        }
                        pending_restore_explorer_ = nullptr;
                    }
                }
                return 0;

            case WM_TRAYICON:
                if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP || lp == WM_CONTEXTMENU) {
                    ShowTrayContextMenu();
                }
                return 0;

            case WM_QUERYENDSESSION:
                SaveHistoryFile(config_.history_file, store_);
                return TRUE;

            case WM_ENDSESSION:
                if (wp) {
                    Shutdown();
                }
                return 0;

            case WM_CLOSE:
                DestroyWindow(hwnd);
                return 0;

            case WM_DESTROY:
                Shutdown();
                PostQuitMessage(0);
                return 0;

            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    void LoadTrayIcon() {
        SHSTOCKICONINFO sii{};
        sii.cbSize = sizeof(sii);
        if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDEROPEN, SHGSI_ICON | SHGSI_SMALLICON, &sii)) &&
            sii.hIcon) {
            tray_icon_ = sii.hIcon;
        } else {
            tray_icon_ = LoadIconW(nullptr, IDI_APPLICATION);
        }
    }

    void AddTrayIcon() {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon = tray_icon_;
        wcscpy_s(nid.szTip, L"Recent Folders Watcher");
        Shell_NotifyIconW(NIM_ADD, &nid);
    }

    void RemoveTrayIcon() {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }

    static bool IsNavPaneTree(HWND htree) {
        if (!htree || !IsWindow(htree)) {
            return false;
        }
        HWND parent = GetParent(htree);
        wchar_t pcls[64]{};
        return parent && GetClassNameW(parent, pcls, 64) > 0 &&
               wcscmp(pcls, L"NamespaceTreeControl") == 0;
    }

    void OnTreeSelectionChanged(HWND explorer_hwnd, HWND htree) {
        if (!IsNavPaneTree(htree)) {
            return;
        }
        auto it = tree_scroll_.find(explorer_hwnd);
        const ULONGLONG now = GetTickCount64();
        if (it == tree_scroll_.end() || it->second.tree_hwnd != htree) {
            CaptureTreeScrollIfUnlocked(explorer_hwnd, htree);
            return;
        }

        // Only arm scroll lock when the selection came from a mouse click inside the tree
        // (not keyboard arrow navigation at the bottom edge of the tree).
        POINT cursor{};
        RECT tree_rc{};
        const bool cursor_in_tree =
            GetCursorPos(&cursor) && GetWindowRect(htree, &tree_rc) && PtInRect(&tree_rc, cursor);
        if (!cursor_in_tree && now >= it->second.lock_until_tick) {
            return;
        }

        const int cur_pos = GetTreeVertScrollPos(htree);
        const bool already_locked = (now < it->second.lock_until_tick);
        if (!already_locked) {
            if (std::abs(cur_pos - it->second.scroll_pos) < 4) {
                // Capture exact pre-navigation scroll position on the user's initial click.
                it->second.scroll_pos = cur_pos;
                it->second.first_visible = reinterpret_cast<HTREEITEM>(
                    SendMessageW(htree, TVM_GETNEXTITEM, TVGN_FIRSTVISIBLE, 0));
                it->second.next_visible =
                    it->second.first_visible
                        ? reinterpret_cast<HTREEITEM>(SendMessageW(
                              htree, TVM_GETNEXTITEM, TVGN_NEXTVISIBLE,
                              reinterpret_cast<LPARAM>(it->second.first_visible)))
                        : nullptr;
            }
            it->second.lock_until_tick = now + 400;
        }

        if (GetTreeVertScrollPos(htree) != it->second.scroll_pos) {
            RestoreTreeScrollPosition(htree, it->second);
        }
        pending_restore_explorer_ = explorer_hwnd;
        SetTimer(hwnd_, kTimerRestoreScrollId, kRestoreScrollDelayMs, nullptr);
    }

    void OnTreeScrolled(HWND explorer_hwnd, HWND htree) {
        if (!IsNavPaneTree(htree)) {
            return;
        }
        auto it = tree_scroll_.find(explorer_hwnd);
        const ULONGLONG now = GetTickCount64();
        if (it != tree_scroll_.end() && it->second.tree_hwnd == htree &&
            now < it->second.lock_until_tick) {
            if (GetTreeVertScrollPos(htree) != it->second.scroll_pos) {
                RestoreTreeScrollPosition(htree, it->second);
            }
            return;
        }
        CaptureTreeScrollIfUnlocked(explorer_hwnd, htree, true);
    }

    void LockTreeScrollOnNavStart(HWND explorer_hwnd) {
        auto it = tree_scroll_.find(explorer_hwnd);
        if (it == tree_scroll_.end() || !it->second.tree_hwnd || !IsWindow(it->second.tree_hwnd)) {
            return;
        }
        if (IsTreeFocused(explorer_hwnd, it->second.tree_hwnd)) {
            const ULONGLONG until = GetTickCount64() + 450;
            if (until > it->second.lock_until_tick) {
                it->second.lock_until_tick = until;
            }
        }
    }

    void CaptureTreeScrollIfUnlocked(HWND explorer_hwnd,
                                     HWND known_tree = nullptr,
                                     bool from_scroll_event = false) {
        if (!explorer_hwnd || !IsWindow(explorer_hwnd)) {
            return;
        }
        auto& st = tree_scroll_[explorer_hwnd];
        const ULONGLONG now = GetTickCount64();
        if (now < st.lock_until_tick) {
            return;
        }
        HWND htree = known_tree ? known_tree : FindNavPaneTreeView(explorer_hwnd);
        if (!htree || !IsWindow(htree)) {
            return;
        }
        const int new_pos = GetTreeVertScrollPos(htree);
        if (from_scroll_event && st.tree_hwnd == htree && std::abs(new_pos - st.scroll_pos) >= 6) {
            // Ignore sudden programmatic jump unless the user is dragging the scrollbar track.
            POINT cursor{};
            RECT tree_rc{};
            const int sb_w = GetSystemMetrics(SM_CXVSCROLL) + 4;
            if (GetCursorPos(&cursor) && GetWindowRect(htree, &tree_rc) &&
                cursor.x < tree_rc.right - sb_w) {
                return;
            }
        }
        st.tree_hwnd = htree;
        st.scroll_pos = new_pos;
        st.first_visible = reinterpret_cast<HTREEITEM>(
            SendMessageW(htree, TVM_GETNEXTITEM, TVGN_FIRSTVISIBLE, 0));
        st.next_visible = st.first_visible
                              ? reinterpret_cast<HTREEITEM>(SendMessageW(
                                    htree, TVM_GETNEXTITEM, TVGN_NEXTVISIBLE,
                                    reinterpret_cast<LPARAM>(st.first_visible)))
                              : nullptr;
    }

    void MaybeRestoreNavPaneScroll(HWND explorer_hwnd) {
        if (!explorer_hwnd || !IsWindow(explorer_hwnd)) {
            return;
        }
        auto it = tree_scroll_.find(explorer_hwnd);
        if (it == tree_scroll_.end() || !it->second.tree_hwnd || !IsWindow(it->second.tree_hwnd)) {
            return;
        }

        if (!IsTreeFocused(explorer_hwnd, it->second.tree_hwnd)) {
            return;
        }

        it->second.lock_until_tick = GetTickCount64() + 350;
        RestoreTreeScrollPosition(it->second.tree_hwnd, it->second);
        pending_restore_explorer_ = explorer_hwnd;
        SetTimer(hwnd_, kTimerRestoreScrollId, kRestoreScrollDelayMs, nullptr);
    }

    void SweepAndNotify(bool force_notify) {
        const HWND fg_hwnd = GetForegroundWindow();
        const auto visited = watcher_.PollVisitedFolders();

        std::vector<std::wstring> prev_paths;
        prev_paths.reserve(store_.Entries().size());
        for (const auto& e : store_.Entries()) {
            prev_paths.push_back(e.path);
        }

        bool changed = false;
        std::uint64_t ts = NowUnixMs();
        for (const auto& path : visited) {
            if (DirectoryExists(path) && store_.RecordVisit(path, ts++)) {
                changed = true;
            }
        }

        if (changed || force_notify) {
            store_.Prune([](const std::wstring& p) { return DirectoryExists(p); });
            SaveHistoryFile(config_.history_file, store_);
            if (force_notify) {
                NotifyShellNamespaceUpdated();
            } else {
                std::vector<std::wstring> new_paths;
                new_paths.reserve(store_.Entries().size());
                for (const auto& e : store_.Entries()) {
                    new_paths.push_back(e.path);
                }
                NotifyShellNamespaceDiff(prev_paths, new_paths);
            }
        }

        if (!force_notify && !visited.empty()) {
            MaybeRestoreNavPaneScroll(fg_hwnd);
        } else if (fg_hwnd) {
            wchar_t cls[64]{};
            if (GetClassNameW(fg_hwnd, cls, 64) > 0 &&
                (wcscmp(cls, L"CabinetWClass") == 0 || wcscmp(cls, L"ExploreWClass") == 0)) {
                CaptureTreeScrollIfUnlocked(fg_hwnd);
            }
        }

        for (auto it = tree_scroll_.begin(); it != tree_scroll_.end();) {
            if (!IsWindow(it->first)) {
                it = tree_scroll_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ShowTrayContextMenu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }

        const bool autostart = IsAutoStartEnabled();
        AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED),
                    kCmdToggleAutoStart, L"Start with Windows");
        AppendMenuW(menu, MF_STRING, kCmdOpenConfig, L"Open config.ini");
        AppendMenuW(menu, MF_STRING, kCmdClearHistory, L"Clear History");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExit, L"Exit");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);
        const UINT cmd = static_cast<UINT>(
            TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd_, nullptr));
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);

        switch (cmd) {
            case kCmdToggleAutoStart:
                SetAutoStartEnabled(!autostart);
                break;

            case kCmdOpenConfig:
                SaveDefaultConfigIfMissing(config_);
                ShellExecuteW(nullptr, L"open", config_.config_file.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
                break;

            case kCmdClearHistory:
                store_.Clear();
                SaveHistoryFile(config_.history_file, store_);
                NotifyShellNamespaceUpdated();
                break;

            case kCmdExit:
                DestroyWindow(hwnd_);
                break;

            default:
                break;
        }
    }

    HINSTANCE hinstance_ = nullptr;
    HWND hwnd_ = nullptr;
    HICON tray_icon_ = nullptr;
    UINT wm_taskbar_created_ = 0;
    bool shutdown_done_ = false;
    HWINEVENTHOOK fg_hook_ = nullptr;
    HWINEVENTHOOK name_hook_ = nullptr;
    HWINEVENTHOOK scroll_hook_ = nullptr;
    HWINEVENTHOOK sel_hook_ = nullptr;
    HWND pending_restore_explorer_ = nullptr;
    std::unordered_map<HWND, TreeScrollState> tree_scroll_;

    AppConfig config_;
    MruStore store_;
    ShellWatcher watcher_;
};

App* App::instance_for_hook_ = nullptr;

}  // namespace
}  // namespace rfw

int WINAPI wWinMain(HINSTANCE hinstance, HINSTANCE, PWSTR, int) {
    HANDLE single_mutex = CreateMutexW(nullptr, FALSE, rfw::kSingleInstanceMutex);
    if (!single_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (single_mutex) {
            CloseHandle(single_mutex);
        }
        return 0;
    }

    int rc = 1;
    {
        rfw::ScopedComInit com;
        if (com.Ok()) {
            rfw::App app;
            if (app.Init(hinstance)) {
                rc = app.Run();
            }
            app.Shutdown();
        }
    }

    CloseHandle(single_mutex);
    return rc;
}
