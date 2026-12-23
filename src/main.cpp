#include "common.h"
#include "shell_watcher.h"

#include <shellapi.h>
#include <shlobj.h>

#include <chrono>
#include <cstdint>
#include <string>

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
constexpr UINT kDebounceDelayMs = 70;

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
        store_.Prune([](const std::wstring& p) { return DirectoryExistsFast(p); });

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
        if (event == EVENT_OBJECT_NAMECHANGE && id_object != OBJID_WINDOW) {
            return;
        }
        if (hwnd) {
            wchar_t cls[64]{};
            if (GetClassNameW(hwnd, cls, 64) > 0 &&
                (wcscmp(cls, L"CabinetWClass") == 0 || wcscmp(cls, L"ExploreWClass") == 0)) {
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

    void SweepAndNotify(bool force_notify) {
        const auto visited = watcher_.PollVisitedFolders();

        std::vector<std::wstring> prev_paths;
        prev_paths.reserve(store_.Entries().size());
        for (const auto& e : store_.Entries()) {
            prev_paths.push_back(e.path);
        }

        bool changed = false;
        std::uint64_t ts = NowUnixMs();
        for (const auto& path : visited) {
            if (DirectoryExistsFast(path) && store_.RecordVisit(path, ts++)) {
                changed = true;
            }
        }

        if (changed || force_notify) {
            store_.Prune([](const std::wstring& p) { return DirectoryExistsFast(p); });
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
