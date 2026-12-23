#include "common.h"
#include "nse_folder.h"

#include <shlobj.h>

#include <atomic>
#include <new>
#include <string>

namespace rfw {

std::atomic<LONG> g_dll_ref_count{0};

namespace {

HMODULE g_dll_module = nullptr;

class RecentFoldersClassFactory final : public IClassFactory {
public:
    RecentFoldersClassFactory() { ++g_dll_ref_count; }
    ~RecentFoldersClassFactory() { --g_dll_ref_count; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_count_; }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG rc = --ref_count_;
        if (rc == 0) {
            delete this;
        }
        return rc;
    }

    IFACEMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (pUnkOuter) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* folder = new (std::nothrow) RecentFoldersShellFolder();
        if (!folder) {
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = folder->QueryInterface(riid, ppv);
        folder->Release();
        return hr;
    }

    IFACEMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) {
            ++g_dll_ref_count;
        } else {
            --g_dll_ref_count;
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_count_{1};
};

std::wstring GetDllPath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(g_dll_module, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0 || buf.size() >= 32768) {
            return {};
        }
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

bool IsInProtectedInstallDir(const std::wstring& dll_path) {
    const std::wstring norm = NormalizeFolderPath(dll_path);
    if (norm.empty()) {
        return false;
    }
    const std::wstring folded = FoldPathForCompare(norm);
    const KNOWNFOLDERID kProtectedRoots[] = {
        FOLDERID_ProgramFiles,
        FOLDERID_ProgramFilesX86,
        FOLDERID_Windows,
    };
    for (const auto& id : kProtectedRoots) {
        ScopedCoTaskMem<wchar_t> dir;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, dir.Put())) && dir) {
            const std::wstring root_norm = NormalizeFolderPath(dir.Get());
            if (!root_norm.empty() && IsSubpathOrEqual(folded, FoldPathForCompare(root_norm))) {
                return true;
            }
        }
    }
    return false;
}

LSTATUS SetRegString(HKEY root,
                     const wchar_t* subkey,
                     const wchar_t* name,
                     DWORD type,
                     const std::wstring& value) {
    HKEY hkey = nullptr;
    LSTATUS st = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (st != ERROR_SUCCESS) {
        return st;
    }
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    st = RegSetValueExW(hkey, name, 0, type, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(hkey);
    return st;
}

LSTATUS SetRegDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD value) {
    HKEY hkey = nullptr;
    LSTATUS st = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (st != ERROR_SUCCESS) {
        return st;
    }
    st = RegSetValueExW(hkey, name, 0, REG_DWORD,
                        reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(hkey);
    return st;
}

}  // namespace
}  // namespace rfw

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        rfw::g_dll_module = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return (rfw::g_dll_ref_count.load() == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, rfw::kClsidRecentFoldersNse)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) rfw::RecentFoldersClassFactory();
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    const std::wstring dll_path = rfw::GetDllPath();
    if (dll_path.empty()) {
        return E_FAIL;
    }

    const std::wstring clsid_key =
        std::wstring(L"Software\\Classes\\CLSID\\") + rfw::kClsidRecentFoldersNseStr;
    const std::wstring inproc_key = clsid_key + L"\\InProcServer32";
    const std::wstring icon_key = clsid_key + L"\\DefaultIcon";
    const std::wstring sf_key = clsid_key + L"\\ShellFolder";
    const std::wstring ns_key =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\") +
        rfw::kClsidRecentFoldersNseStr;
    const wchar_t* hide_new =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";
    const wchar_t* hide_classic =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\ClassicStartMenu";

    auto merge_err = [](LSTATUS cur, LSTATUS next) -> LSTATUS {
        return (cur != ERROR_SUCCESS) ? cur : next;
    };

    auto register_clsid_in_root = [&](HKEY root) -> LSTATUS {
        LSTATUS r = ERROR_SUCCESS;
        r = merge_err(r, rfw::SetRegString(root, clsid_key.c_str(), nullptr, REG_SZ, rfw::kNseDisplayName));
        r = merge_err(r, rfw::SetRegDword(root, clsid_key.c_str(), L"System.IsPinnedToNameSpaceTree", 1));
        r = merge_err(r, rfw::SetRegDword(root, clsid_key.c_str(), L"SortOrderIndex", 0x41));
        r = merge_err(r, rfw::SetRegString(root, icon_key.c_str(), nullptr, REG_EXPAND_SZ,
                                           L"%SystemRoot%\\System32\\shell32.dll,-51380"));
        r = merge_err(r, rfw::SetRegString(root, inproc_key.c_str(), nullptr, REG_SZ, dll_path));
        r = merge_err(r, rfw::SetRegString(root, inproc_key.c_str(), L"ThreadingModel", REG_SZ, L"Apartment"));
        r = merge_err(r, rfw::SetRegDword(root, sf_key.c_str(), L"Attributes", 0xB080004Du));
        r = merge_err(r, rfw::SetRegDword(root, sf_key.c_str(), L"FolderValueFlags", 0x28u));
        return r;
    };

    LSTATUS st = register_clsid_in_root(HKEY_CURRENT_USER);
    // Only write HKLM when the DLL resides in an admin-protected system directory.
    if (rfw::IsInProtectedInstallDir(dll_path)) {
        (void)register_clsid_in_root(HKEY_LOCAL_MACHINE);
    }

    st = merge_err(st, rfw::SetRegString(HKEY_CURRENT_USER, ns_key.c_str(), nullptr, REG_SZ, rfw::kNseDisplayName));
    st = merge_err(st, rfw::SetRegDword(HKEY_CURRENT_USER, hide_new, rfw::kClsidRecentFoldersNseStr, 1));
    st = merge_err(st, rfw::SetRegDword(HKEY_CURRENT_USER, hide_classic, rfw::kClsidRecentFoldersNseStr, 1));

    if (st != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(st);
    }

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

STDAPI DllUnregisterServer() {
    const std::wstring clsid_key =
        std::wstring(L"Software\\Classes\\CLSID\\") + rfw::kClsidRecentFoldersNseStr;
    const std::wstring ns_key =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\") +
        rfw::kClsidRecentFoldersNseStr;
    const wchar_t* hide_new =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";
    const wchar_t* hide_classic =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\ClassicStartMenu";

    auto normalize_del = [](LSTATUS s) -> LSTATUS {
        return (s == ERROR_FILE_NOT_FOUND || s == ERROR_PATH_NOT_FOUND) ? ERROR_SUCCESS : s;
    };

    LSTATUS st = normalize_del(RegDeleteTreeW(HKEY_CURRENT_USER, clsid_key.c_str()));
    const LSTATUS st_ns = normalize_del(RegDeleteTreeW(HKEY_CURRENT_USER, ns_key.c_str()));
    if (st == ERROR_SUCCESS) {
        st = st_ns;
    }

    HKEY hlm_check = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, clsid_key.c_str(), 0, KEY_READ, &hlm_check) ==
        ERROR_SUCCESS) {
        RegCloseKey(hlm_check);
        const LSTATUS st_lm = normalize_del(RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsid_key.c_str()));
        if (st == ERROR_SUCCESS) {
            st = st_lm;
        }
    }

    auto del_val = [](const wchar_t* subkey) {
        HKEY hkey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_SET_VALUE, &hkey) == ERROR_SUCCESS) {
            RegDeleteValueW(hkey, rfw::kClsidRecentFoldersNseStr);
            RegCloseKey(hkey);
        }
    };
    del_val(hide_new);
    del_val(hide_classic);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return (st == ERROR_SUCCESS) ? S_OK : HRESULT_FROM_WIN32(st);
}
