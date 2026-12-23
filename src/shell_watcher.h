#pragma once

#include "common.h"

#include <exdisp.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace rfw {

class ShellWatcher {
public:
    std::vector<std::wstring> PollVisitedFolders();
    void ResetCom();

private:
    bool EnsureShellWindows();
    static bool IsExplorerWindow(HWND hwnd);
    static std::wstring ExtractFolderPath(IWebBrowserApp* browser, HWND top_hwnd, HWND* out_tab_hwnd);

    ComPtr<IShellWindows> shell_windows_;
    std::unordered_map<HWND, std::wstring> window_paths_;
    HWND last_foreground_tab_ = nullptr;
};

}  // namespace rfw
