#include "nse_folder.h"

#include <propkey.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <new>

namespace rfw {
namespace {

constexpr SFGAOF kChildFolderAttrs =
    SFGAO_FOLDER | SFGAO_FILESYSTEM | SFGAO_FILESYSANCESTOR | SFGAO_STORAGEANCESTOR |
    SFGAO_DROPTARGET | SFGAO_HASPROPSHEET | SFGAO_STORAGE | SFGAO_CANLINK | SFGAO_CANCOPY;

HRESULT SetStrRetW(STRRET* sr, std::wstring_view text) {
    if (!sr) {
        return E_POINTER;
    }
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    auto* dup = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
    if (!dup) {
        return E_OUTOFMEMORY;
    }
    std::memcpy(dup, text.data(), text.size() * sizeof(wchar_t));
    dup[text.size()] = L'\0';
    sr->uType = STRRET_WSTR;
    sr->pOleStr = dup;
    return S_OK;
}

std::wstring GetFriendlyFolderName(const std::wstring& full_path) {
    if (full_path.size() == 3 && full_path[1] == L':' && full_path[2] == L'\\') {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(full_path.c_str(), FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
                           SHGFI_DISPLAYNAME) &&
            sfi.szDisplayName[0] != L'\0') {
            return std::wstring(sfi.szDisplayName);
        }
        return full_path;
    }

    const std::size_t slash = full_path.rfind(L'\\');
    if (slash != std::wstring::npos && slash + 1 < full_path.size()) {
        return full_path.substr(slash + 1);
    }
    return full_path;
}

FILETIME UnixMsToFileTime(std::uint64_t unix_ms) {
    constexpr std::uint64_t kEpochDiffMs = 11644473600000ULL;
    const std::uint64_t ticks = (unix_ms + kEpochDiffMs) * 10000ULL;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    return ft;
}

std::wstring FormatTimestampLocal(std::uint64_t unix_ms) {
    if (unix_ms == 0) {
        return {};
    }
    const FILETIME utc_ft = UnixMsToFileTime(unix_ms);
    FILETIME local_ft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utc_ft, &local_ft) || !FileTimeToSystemTime(&local_ft, &st)) {
        return {};
    }
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%04u-%02u-%02u %02u:%02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::wstring(buf);
}

class RecentFoldersEnumIDList final : public IEnumIDList {
public:
    explicit RecentFoldersEnumIDList(std::vector<MruEntry> entries)
        : entries_(std::move(entries)) {
        ++g_dll_ref_count;
    }

    ~RecentFoldersEnumIDList() { --g_dll_ref_count; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumIDList)) {
            *ppv = static_cast<IEnumIDList*>(this);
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

    IFACEMETHODIMP Next(ULONG celt, PITEMID_CHILD* rgelt, ULONG* pceltFetched) override {
        try {
            if (!rgelt) {
                return E_POINTER;
            }
            if (celt > 1 && !pceltFetched) {
                return E_INVALIDARG;
            }
            ULONG fetched = 0;
            while (fetched < celt && index_ < entries_.size()) {
                PITEMID_CHILD item = CreateChildPidl(entries_[index_].path);
                ++index_;
                if (item) {
                    rgelt[fetched++] = item;
                }
            }
            if (pceltFetched) {
                *pceltFetched = fetched;
            }
            return (fetched == celt) ? S_OK : S_FALSE;
        } catch (...) {
            return E_FAIL;
        }
    }

    IFACEMETHODIMP Skip(ULONG celt) override {
        const std::size_t remaining = (index_ < entries_.size()) ? (entries_.size() - index_) : 0;
        if (celt <= remaining) {
            index_ += celt;
            return S_OK;
        }
        index_ = entries_.size();
        return S_FALSE;
    }

    IFACEMETHODIMP Reset() override {
        index_ = 0;
        return S_OK;
    }

    IFACEMETHODIMP Clone(IEnumIDList** ppenum) override {
        try {
            if (!ppenum) {
                return E_POINTER;
            }
            auto* copy = new (std::nothrow) RecentFoldersEnumIDList(entries_);
            if (!copy) {
                *ppenum = nullptr;
                return E_OUTOFMEMORY;
            }
            copy->index_ = index_;
            *ppenum = copy;
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

private:
    std::atomic<ULONG> ref_count_{1};
    std::vector<MruEntry> entries_;
    std::size_t index_ = 0;
};

}  // namespace

RecentFoldersShellFolder::RecentFoldersShellFolder() {
    ++g_dll_ref_count;
}

RecentFoldersShellFolder::~RecentFoldersShellFolder() {
    if (root_pidl_) {
        CoTaskMemFree(root_pidl_);
        root_pidl_ = nullptr;
    }
    --g_dll_ref_count;
}

void RecentFoldersShellFolder::RefreshCacheLocked() const {
    const std::wstring history_path = GetHistoryFilePath();
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(history_path.c_str(), GetFileExInfoStandard, &fad)) {
        if (cache_loaded_) {
            cached_entries_.clear();
            cached_meta_.clear();
            cached_mtime_ = {};
            cached_size_low_ = 0;
            cache_loaded_ = false;
        }
        return;
    }

    if (cache_loaded_ &&
        fad.ftLastWriteTime.dwLowDateTime == cached_mtime_.dwLowDateTime &&
        fad.ftLastWriteTime.dwHighDateTime == cached_mtime_.dwHighDateTime &&
        fad.nFileSizeLow == cached_size_low_) {
        return;
    }

    cached_entries_ = ReadHistoryReadOnly();
    cached_meta_.clear();
    cached_meta_.reserve(cached_entries_.size());
    for (std::size_t i = 0; i < cached_entries_.size(); ++i) {
        cached_meta_.emplace(FoldPathForCompare(cached_entries_[i].path),
                             EntryMeta{static_cast<std::uint32_t>(i),
                                       cached_entries_[i].last_used_unix_ms});
    }
    cached_mtime_ = fad.ftLastWriteTime;
    cached_size_low_ = fad.nFileSizeLow;
    cache_loaded_ = true;
}

RecentFoldersShellFolder::EntryMeta RecentFoldersShellFolder::LookupMetaLocked(
    const std::wstring& folded_key) const {
    const auto it = cached_meta_.find(folded_key);
    if (it != cached_meta_.end()) {
        return it->second;
    }
    return EntryMeta{};
}

IFACEMETHODIMP RecentFoldersShellFolder::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IShellFolder) ||
        IsEqualIID(riid, IID_IShellFolder2)) {
        *ppv = static_cast<IShellFolder2*>(this);
    } else if (IsEqualIID(riid, IID_IPersist) || IsEqualIID(riid, IID_IPersistFolder) ||
               IsEqualIID(riid, IID_IPersistFolder2)) {
        *ppv = static_cast<IPersistFolder2*>(this);
    } else if (IsEqualIID(riid, IID_IPersistIDList)) {
        *ppv = static_cast<IPersistIDList*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

IFACEMETHODIMP_(ULONG) RecentFoldersShellFolder::AddRef() {
    return ++ref_count_;
}

IFACEMETHODIMP_(ULONG) RecentFoldersShellFolder::Release() {
    const ULONG rc = --ref_count_;
    if (rc == 0) {
        delete this;
    }
    return rc;
}

IFACEMETHODIMP RecentFoldersShellFolder::ParseDisplayName(HWND,
                                                          IBindCtx*,
                                                          LPWSTR pszDisplayName,
                                                          ULONG* pchEaten,
                                                          PIDLIST_RELATIVE* ppidl,
                                                          ULONG* pdwAttributes) {
    try {
        if (!pszDisplayName || !ppidl) {
            return E_INVALIDARG;
        }
        *ppidl = nullptr;

        const std::wstring norm_query = NormalizeFolderPath(pszDisplayName);
        const std::wstring folded_query =
            !norm_query.empty() ? FoldPathForCompare(norm_query) : FoldPathForCompare(pszDisplayName);

        std::wstring matched_path;
        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            RefreshCacheLocked();
            for (const auto& entry : cached_entries_) {
                if (FoldPathForCompare(entry.path) == folded_query ||
                    FoldPathForCompare(GetFriendlyFolderName(entry.path)) == folded_query) {
                    matched_path = entry.path;
                    break;
                }
            }
        }

        if (matched_path.empty() && !norm_query.empty() && DirectoryExists(norm_query)) {
            matched_path = norm_query;
        }
        if (matched_path.empty()) {
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }

        PITEMID_CHILD child = CreateChildPidl(matched_path);
        if (!child) {
            return E_OUTOFMEMORY;
        }
        *ppidl = child;
        if (pchEaten) {
            *pchEaten = static_cast<ULONG>(wcslen(pszDisplayName));
        }
        if (pdwAttributes) {
            *pdwAttributes &= kChildFolderAttrs;
        }
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::EnumObjects(HWND,
                                                     SHCONTF grfFlags,
                                                     IEnumIDList** ppenumIDList) {
    try {
        if (!ppenumIDList) {
            return E_POINTER;
        }
        *ppenumIDList = nullptr;

        if ((grfFlags & SHCONTF_FOLDERS) == 0) {
            return S_FALSE;
        }

        std::vector<MruEntry> snapshot;
        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            RefreshCacheLocked();
            snapshot = cached_entries_;
        }

        auto* enumerator = new (std::nothrow) RecentFoldersEnumIDList(std::move(snapshot));
        if (!enumerator) {
            return E_OUTOFMEMORY;
        }
        *ppenumIDList = enumerator;
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::BindToObject(PCUIDLIST_RELATIVE pidl,
                                                      IBindCtx* pbc,
                                                      REFIID riid,
                                                      void** ppv) {
    try {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;

        if (!pidl || ILIsEmpty(pidl)) {
            return QueryInterface(riid, ppv);
        }

        std::wstring path;
        if (!ParseChildPidl(pidl, path)) {
            return E_INVALIDARG;
        }

        ScopedCoTaskMem<ITEMIDLIST_ABSOLUTE> target_pidl;
        const HRESULT hr_parse =
            SHParseDisplayName(path.c_str(), pbc, target_pidl.Put(), 0, nullptr);
        if (FAILED(hr_parse) || !target_pidl) {
            return hr_parse;
        }

        PCUIDLIST_RELATIVE next = ILNext(pidl);
        if (next && !ILIsEmpty(next)) {
            ComPtr<IShellFolder> target_sf;
            const HRESULT hr_sf = SHBindToObject(nullptr, target_pidl.Get(), pbc,
                                                 IID_IShellFolder, target_sf.PutVoid());
            if (FAILED(hr_sf) || !target_sf) {
                return hr_sf;
            }
            return target_sf->BindToObject(next, pbc, riid, ppv);
        }

        return SHBindToObject(nullptr, target_pidl.Get(), pbc, riid, ppv);
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::BindToStorage(PCUIDLIST_RELATIVE pidl,
                                                       IBindCtx* pbc,
                                                       REFIID riid,
                                                       void** ppv) {
    return BindToObject(pidl, pbc, riid, ppv);
}

IFACEMETHODIMP RecentFoldersShellFolder::CompareIDs(LPARAM lParam,
                                                    PCUIDLIST_RELATIVE pidl1,
                                                    PCUIDLIST_RELATIVE pidl2) {
    try {
        std::wstring path1;
        std::wstring path2;
        if (!ParseChildPidl(pidl1, path1) || !ParseChildPidl(pidl2, path2)) {
            return E_INVALIDARG;
        }

        const std::wstring key1 = FoldPathForCompare(path1);
        const std::wstring key2 = FoldPathForCompare(path2);

        if ((lParam & SHCIDS_CANONICALONLY) != 0) {
            const int cmp = key1.compare(key2);
            const SHORT res = (cmp < 0) ? -1 : ((cmp > 0) ? 1 : 0);
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(res));
        }

        EntryMeta m1;
        EntryMeta m2;
        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            RefreshCacheLocked();
            m1 = LookupMetaLocked(key1);
            m2 = LookupMetaLocked(key2);
        }

        const USHORT col = static_cast<USHORT>(lParam & SHCIDS_COLUMNMASK);
        int cmp = 0;
        if (col == 0) {
            if (m1.rank < m2.rank) {
                cmp = -1;
            } else if (m1.rank > m2.rank) {
                cmp = 1;
            } else {
                cmp = key1.compare(key2);
            }
        } else if (col == 2) {
            if (m1.timestamp_unix_ms > m2.timestamp_unix_ms) {
                cmp = -1;
            } else if (m1.timestamp_unix_ms < m2.timestamp_unix_ms) {
                cmp = 1;
            } else {
                cmp = key1.compare(key2);
            }
        } else {
            cmp = key1.compare(key2);
        }

        const SHORT res = (cmp < 0) ? -1 : ((cmp > 0) ? 1 : 0);
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(res));
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::CreateViewObject(HWND, REFIID riid, void** ppv) {
    try {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IShellView)) {
            SFV_CREATE sfvc{};
            sfvc.cbSize = sizeof(sfvc);
            sfvc.pshf = static_cast<IShellFolder*>(this);
            return SHCreateShellFolderView(&sfvc, reinterpret_cast<IShellView**>(ppv));
        }

        return E_NOINTERFACE;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetAttributesOf(UINT cidl,
                                                         PCUITEMID_CHILD_ARRAY apidl,
                                                         SFGAOF* rgfInOut) {
    try {
        if (!rgfInOut) {
            return E_POINTER;
        }
        if (cidl == 0 || (cidl == 1 && apidl && (!apidl[0] || ILIsEmpty(apidl[0])))) {
            *rgfInOut &= (SFGAO_FOLDER | SFGAO_HASSUBFOLDER | SFGAO_STORAGEANCESTOR);
            return S_OK;
        }
        if (!apidl) {
            return E_INVALIDARG;
        }

        std::wstring path;
        for (UINT i = 0; i < cidl; ++i) {
            if (!ParseChildPidl(apidl[i], path)) {
                return E_INVALIDARG;
            }
        }

        *rgfInOut &= kChildFolderAttrs;
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetUIObjectOf(HWND hwndOwner,
                                                       UINT cidl,
                                                       PCUITEMID_CHILD_ARRAY apidl,
                                                       REFIID riid,
                                                       UINT*,
                                                       void** ppv) {
    try {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (cidl != 1 || !apidl) {
            return (cidl == 0 || !apidl) ? E_INVALIDARG : E_NOINTERFACE;
        }

        std::wstring path;
        if (!ParseChildPidl(apidl[0], path)) {
            return E_INVALIDARG;
        }

        ScopedCoTaskMem<ITEMIDLIST_ABSOLUTE> target_pidl;
        const HRESULT hr_parse =
            SHParseDisplayName(path.c_str(), nullptr, target_pidl.Put(), 0, nullptr);
        if (FAILED(hr_parse) || !target_pidl) {
            return hr_parse;
        }

        if (IsEqualIID(riid, IID_IShellLinkW) || IsEqualIID(riid, IID_IShellLink)) {
            ComPtr<IShellLinkW> link;
            const HRESULT hr_link = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                                     IID_IShellLinkW, link.PutVoid());
            if (FAILED(hr_link) || !link) {
                return hr_link;
            }
            link->SetIDList(target_pidl.Get());
            link->SetPath(path.c_str());
            return link->QueryInterface(riid, ppv);
        }

        ComPtr<IShellFolder> parent_sf;
        PCUITEMID_CHILD child_rel = nullptr;
        const HRESULT hr_parent = SHBindToParent(target_pidl.Get(), IID_IShellFolder,
                                                 parent_sf.PutVoid(), &child_rel);
        if (SUCCEEDED(hr_parent) && parent_sf && child_rel) {
            return parent_sf->GetUIObjectOf(hwndOwner, 1, &child_rel, riid, nullptr, ppv);
        }

        return E_NOINTERFACE;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDisplayNameOf(PCUITEMID_CHILD pidl,
                                                          SHGDNF uFlags,
                                                          STRRET* pName) {
    try {
        if (!pName) {
            return E_POINTER;
        }
        if (!pidl || ILIsEmpty(pidl)) {
            if ((uFlags & SHGDN_FORPARSING) != 0) {
                return SetStrRetW(pName, std::wstring(L"::") + kClsidRecentFoldersNseStr);
            }
            return SetStrRetW(pName, kNseDisplayName);
        }
        std::wstring path;
        if (!ParseChildPidl(pidl, path)) {
            return E_INVALIDARG;
        }

        if ((uFlags & SHGDN_FORPARSING) != 0 && (uFlags & SHGDN_INFOLDER) == 0) {
            return SetStrRetW(pName, path);
        }

        return SetStrRetW(pName, GetFriendlyFolderName(path));
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::SetNameOf(HWND,
                                                   PCUITEMID_CHILD,
                                                   LPCWSTR,
                                                   SHGDNF,
                                                   PITEMID_CHILD* ppidlOut) {
    if (ppidlOut) {
        *ppidlOut = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDefaultSearchGUID(GUID*) {
    return E_NOTIMPL;
}

IFACEMETHODIMP RecentFoldersShellFolder::EnumSearches(IEnumExtraSearch** ppenum) {
    if (ppenum) {
        *ppenum = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDefaultColumn(DWORD, ULONG* pSort, ULONG* pDisplay) {
    if (pSort) {
        *pSort = 0;
    }
    if (pDisplay) {
        *pDisplay = 0;
    }
    return S_OK;
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDefaultColumnState(UINT iColumn, SHCOLSTATEF* pcsFlags) {
    if (!pcsFlags) {
        return E_POINTER;
    }
    switch (iColumn) {
        case 0:
        case 1:
            *pcsFlags = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT;
            return S_OK;
        case 2:
            *pcsFlags = SHCOLSTATE_TYPE_DATE | SHCOLSTATE_ONBYDEFAULT;
            return S_OK;
        default:
            return E_INVALIDARG;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDetailsEx(PCUITEMID_CHILD pidl,
                                                      const SHCOLUMNID* pscid,
                                                      VARIANT* pv) {
    try {
        if (!pscid || !pv) {
            return E_POINTER;
        }
        VariantInit(pv);

        std::wstring path;
        if (!ParseChildPidl(pidl, path)) {
            return E_INVALIDARG;
        }

        if (IsEqualPropertyKey(*pscid, PKEY_ItemNameDisplay)) {
            const std::wstring name = GetFriendlyFolderName(path);
            pv->vt = VT_BSTR;
            pv->bstrVal = SysAllocString(name.c_str());
            return pv->bstrVal ? S_OK : E_OUTOFMEMORY;
        }
        if (IsEqualPropertyKey(*pscid, PKEY_ParsingPath) ||
            IsEqualPropertyKey(*pscid, PKEY_ItemPathDisplay) ||
            IsEqualPropertyKey(*pscid, PKEY_ItemFolderPathDisplay)) {
            pv->vt = VT_BSTR;
            pv->bstrVal = SysAllocString(path.c_str());
            return pv->bstrVal ? S_OK : E_OUTOFMEMORY;
        }
        if (IsEqualPropertyKey(*pscid, PKEY_SFGAOFlags)) {
            pv->vt = VT_UI4;
            pv->ulVal = kChildFolderAttrs;
            return S_OK;
        }
        if (IsEqualPropertyKey(*pscid, PKEY_DateModified)) {
            EntryMeta meta;
            {
                std::lock_guard<std::mutex> lock(cache_mutex_);
                RefreshCacheLocked();
                meta = LookupMetaLocked(FoldPathForCompare(path));
            }
            if (meta.timestamp_unix_ms != 0) {
                const FILETIME ft = UnixMsToFileTime(meta.timestamp_unix_ms);
                SYSTEMTIME st{};
                DOUBLE vt_date = 0.0;
                if (FileTimeToSystemTime(&ft, &st) && SystemTimeToVariantTime(&st, &vt_date)) {
                    pv->vt = VT_DATE;
                    pv->date = vt_date;
                    return S_OK;
                }
            }
        }
        return E_FAIL;
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetDetailsOf(PCUITEMID_CHILD pidl,
                                                      UINT iColumn,
                                                      SHELLDETAILS* psd) {
    try {
        if (!psd) {
            return E_POINTER;
        }
        psd->fmt = LVCFMT_LEFT;

        if (!pidl) {
            switch (iColumn) {
                case 0:
                    psd->cxChar = 28;
                    return SetStrRetW(&psd->str, L"Name");
                case 1:
                    psd->cxChar = 52;
                    return SetStrRetW(&psd->str, L"Folder path");
                case 2:
                    psd->cxChar = 22;
                    return SetStrRetW(&psd->str, L"Last used");
                default:
                    return E_INVALIDARG;
            }
        }

        std::wstring path;
        if (!ParseChildPidl(pidl, path)) {
            return E_INVALIDARG;
        }

        switch (iColumn) {
            case 0:
                return SetStrRetW(&psd->str, GetFriendlyFolderName(path));
            case 1:
                return SetStrRetW(&psd->str, path);
            case 2: {
                EntryMeta meta;
                {
                    std::lock_guard<std::mutex> lock(cache_mutex_);
                    RefreshCacheLocked();
                    meta = LookupMetaLocked(FoldPathForCompare(path));
                }
                return SetStrRetW(&psd->str, FormatTimestampLocal(meta.timestamp_unix_ms));
            }
            default:
                return E_INVALIDARG;
        }
    } catch (...) {
        return E_FAIL;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::MapColumnToSCID(UINT iColumn, SHCOLUMNID* pscid) {
    if (!pscid) {
        return E_POINTER;
    }
    switch (iColumn) {
        case 0:
            *pscid = PKEY_ItemNameDisplay;
            return S_OK;
        case 1:
            *pscid = PKEY_ItemPathDisplay;
            return S_OK;
        case 2:
            *pscid = PKEY_DateModified;
            return S_OK;
        default:
            return E_INVALIDARG;
    }
}

IFACEMETHODIMP RecentFoldersShellFolder::GetClassID(CLSID* pclsid) {
    if (!pclsid) {
        return E_POINTER;
    }
    *pclsid = kClsidRecentFoldersNse;
    return S_OK;
}

IFACEMETHODIMP RecentFoldersShellFolder::Initialize(PCIDLIST_ABSOLUTE pidl) {
    return SetIDList(pidl);
}

IFACEMETHODIMP RecentFoldersShellFolder::GetCurFolder(PIDLIST_ABSOLUTE* ppidl) {
    return GetIDList(ppidl);
}

IFACEMETHODIMP RecentFoldersShellFolder::SetIDList(PCIDLIST_ABSOLUTE pidl) {
    if (root_pidl_) {
        CoTaskMemFree(root_pidl_);
        root_pidl_ = nullptr;
    }
    if (pidl) {
        root_pidl_ = ILCloneFull(pidl);
        if (!root_pidl_) {
            return E_OUTOFMEMORY;
        }
    }
    return S_OK;
}

IFACEMETHODIMP RecentFoldersShellFolder::GetIDList(PIDLIST_ABSOLUTE* ppidl) {
    if (!ppidl) {
        return E_POINTER;
    }
    *ppidl = nullptr;
    if (!root_pidl_) {
        return S_FALSE;
    }
    *ppidl = ILCloneFull(root_pidl_);
    return (*ppidl != nullptr) ? S_OK : E_OUTOFMEMORY;
}

}  // namespace rfw
