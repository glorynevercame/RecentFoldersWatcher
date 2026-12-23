#include "shell_watcher.h"

#include <servprov.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <unordered_set>

namespace rfw {

void ShellWatcher::ResetCom() {
    shell_windows_.Reset();
}

bool ShellWatcher::EnsureShellWindows() {
    if (shell_windows_) {
        return true;
    }
    const HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                        IID_IShellWindows, shell_windows_.PutVoid());
    return SUCCEEDED(hr) && static_cast<bool>(shell_windows_);
}

bool ShellWatcher::IsExplorerWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) {
        return false;
    }
    wchar_t cls[64]{};
    const int len = GetClassNameW(hwnd, cls, 64);
    if (len <= 0) {
        return false;
    }
    return wcscmp(cls, L"CabinetWClass") == 0 || wcscmp(cls, L"ExploreWClass") == 0;
}

std::wstring ShellWatcher::ExtractFolderPath(IWebBrowserApp* browser) {
    if (!browser) {
        return {};
    }

    ComPtr<IServiceProvider> sp;
    if (SUCCEEDED(browser->QueryInterface(IID_IServiceProvider, sp.PutVoid())) && sp) {
        ComPtr<IShellBrowser> shell_browser;
        if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser,
                                       shell_browser.PutVoid())) &&
            shell_browser) {
            ComPtr<IShellView> shell_view;
            if (SUCCEEDED(shell_browser->QueryActiveShellView(shell_view.Put())) && shell_view) {
                ComPtr<IFolderView> folder_view;
                if (SUCCEEDED(shell_view->QueryInterface(IID_IFolderView, folder_view.PutVoid())) &&
                    folder_view) {
                    ComPtr<IPersistFolder2> persist_folder;
                    if (SUCCEEDED(folder_view->GetFolder(IID_IPersistFolder2,
                                                         persist_folder.PutVoid())) &&
                        persist_folder) {
                        ScopedCoTaskMem<ITEMIDLIST_ABSOLUTE> pidl;
                        if (SUCCEEDED(persist_folder->GetCurFolder(pidl.Put())) && pidl) {
                            ScopedCoTaskMem<wchar_t> fs_path;
                            if (SUCCEEDED(SHGetNameFromIDList(pidl.Get(), SIGDN_FILESYSPATH,
                                                              fs_path.Put())) &&
                                fs_path) {
                                return NormalizeFolderPath(fs_path.Get());
                            }
                            return {};
                        }
                    }
                }
            }
        }
    }

    BSTR url_bstr = nullptr;
    if (SUCCEEDED(browser->get_LocationURL(&url_bstr)) && url_bstr) {
        std::wstring result;
        if (wcsncmp(url_bstr, L"file://", 7) == 0) {
            DWORD cap = MAX_PATH * 4;
            std::wstring buf(cap, L'\0');
            if (SUCCEEDED(PathCreateFromUrlW(url_bstr, buf.data(), &cap, 0))) {
                buf.resize(wcslen(buf.c_str()));
                result = NormalizeFolderPath(buf);
            }
        }
        SysFreeString(url_bstr);
        return result;
    }

    return {};
}

std::vector<std::wstring> ShellWatcher::PollVisitedFolders() {
    std::vector<std::wstring> visited;
    if (!EnsureShellWindows()) {
        return visited;
    }

    long count = 0;
    if (FAILED(shell_windows_->get_Count(&count))) {
        ResetCom();
        return visited;
    }
    if (count < 0) {
        count = 0;
    } else if (count > 512) {
        count = 512;
    }

    const HWND fg_hwnd = GetForegroundWindow();
    std::unordered_set<HWND> alive_windows;
    std::wstring fg_path_to_promote;

    for (long i = 0; i < count; ++i) {
        VARIANT idx;
        VariantInit(&idx);
        idx.vt = VT_I4;
        idx.lVal = i;

        ComPtr<IDispatch> disp;
        if (FAILED(shell_windows_->Item(idx, disp.Put())) || !disp) {
            continue;
        }

        ComPtr<IWebBrowserApp> browser;
        if (FAILED(disp->QueryInterface(IID_IWebBrowserApp, browser.PutVoid())) || !browser) {
            continue;
        }

        SHANDLE_PTR raw_hwnd = 0;
        if (FAILED(browser->get_HWND(&raw_hwnd))) {
            continue;
        }
        const HWND hwnd = reinterpret_cast<HWND>(raw_hwnd);
        if (!IsExplorerWindow(hwnd)) {
            continue;
        }

        alive_windows.insert(hwnd);
        const std::wstring current_path = ExtractFolderPath(browser.Get());
        if (current_path.empty()) {
            window_paths_[hwnd].clear();
            continue;
        }

        const auto prev_it = window_paths_.find(hwnd);
        const bool is_new_or_changed =
            (prev_it == window_paths_.end()) ||
            (FoldPathForCompare(prev_it->second) != FoldPathForCompare(current_path));

        if (is_new_or_changed) {
            window_paths_[hwnd] = current_path;
            if (hwnd == fg_hwnd) {
                fg_path_to_promote = current_path;
            } else {
                visited.push_back(current_path);
            }
        } else if (hwnd == fg_hwnd && last_foreground_explorer_ != fg_hwnd) {
            fg_path_to_promote = current_path;
        }
    }

    for (auto it = window_paths_.begin(); it != window_paths_.end();) {
        if (alive_windows.count(it->first) == 0) {
            it = window_paths_.erase(it);
        } else {
            ++it;
        }
    }

    last_foreground_explorer_ = (alive_windows.count(fg_hwnd) > 0) ? fg_hwnd : nullptr;

    if (!fg_path_to_promote.empty()) {
        visited.push_back(std::move(fg_path_to_promote));
    }

    return visited;
}

}  // namespace rfw
