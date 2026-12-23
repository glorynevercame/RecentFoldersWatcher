#pragma once

#include "common.h"

#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace rfw {

extern std::atomic<LONG> g_dll_ref_count;

class RecentFoldersShellFolder final : public IShellFolder2,
                                       public IPersistFolder2,
                                       public IPersistIDList {
public:
    RecentFoldersShellFolder();
    ~RecentFoldersShellFolder();

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    IFACEMETHODIMP_(ULONG) AddRef() override;
    IFACEMETHODIMP_(ULONG) Release() override;

    // IShellFolder
    IFACEMETHODIMP ParseDisplayName(HWND hwnd,
                                    IBindCtx* pbc,
                                    LPWSTR pszDisplayName,
                                    ULONG* pchEaten,
                                    PIDLIST_RELATIVE* ppidl,
                                    ULONG* pdwAttributes) override;
    IFACEMETHODIMP EnumObjects(HWND hwnd, SHCONTF grfFlags, IEnumIDList** ppenumIDList) override;
    IFACEMETHODIMP BindToObject(PCUIDLIST_RELATIVE pidl,
                                IBindCtx* pbc,
                                REFIID riid,
                                void** ppv) override;
    IFACEMETHODIMP BindToStorage(PCUIDLIST_RELATIVE pidl,
                                 IBindCtx* pbc,
                                 REFIID riid,
                                 void** ppv) override;
    IFACEMETHODIMP CompareIDs(LPARAM lParam,
                              PCUIDLIST_RELATIVE pidl1,
                              PCUIDLIST_RELATIVE pidl2) override;
    IFACEMETHODIMP CreateViewObject(HWND hwndOwner, REFIID riid, void** ppv) override;
    IFACEMETHODIMP GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) override;
    IFACEMETHODIMP GetUIObjectOf(HWND hwndOwner,
                                 UINT cidl,
                                 PCUITEMID_CHILD_ARRAY apidl,
                                 REFIID riid,
                                 UINT* rgfReserved,
                                 void** ppv) override;
    IFACEMETHODIMP GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF uFlags, STRRET* pName) override;
    IFACEMETHODIMP SetNameOf(HWND hwnd,
                             PCUITEMID_CHILD pidl,
                             LPCWSTR pszName,
                             SHGDNF uFlags,
                             PITEMID_CHILD* ppidlOut) override;

    // IShellFolder2
    IFACEMETHODIMP GetDefaultSearchGUID(GUID* pguid) override;
    IFACEMETHODIMP EnumSearches(IEnumExtraSearch** ppenum) override;
    IFACEMETHODIMP GetDefaultColumn(DWORD dwRes, ULONG* pSort, ULONG* pDisplay) override;
    IFACEMETHODIMP GetDefaultColumnState(UINT iColumn, SHCOLSTATEF* pcsFlags) override;
    IFACEMETHODIMP GetDetailsEx(PCUITEMID_CHILD pidl,
                                const SHCOLUMNID* pscid,
                                VARIANT* pv) override;
    IFACEMETHODIMP GetDetailsOf(PCUITEMID_CHILD pidl,
                                UINT iColumn,
                                SHELLDETAILS* psd) override;
    IFACEMETHODIMP MapColumnToSCID(UINT iColumn, SHCOLUMNID* pscid) override;

    // IPersist / IPersistFolder / IPersistFolder2 / IPersistIDList
    IFACEMETHODIMP GetClassID(CLSID* pclsid) override;
    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE pidl) override;
    IFACEMETHODIMP GetCurFolder(PIDLIST_ABSOLUTE* ppidl) override;
    IFACEMETHODIMP SetIDList(PCIDLIST_ABSOLUTE pidl) override;
    IFACEMETHODIMP GetIDList(PIDLIST_ABSOLUTE* ppidl) override;

private:
    struct EntryMeta {
        std::uint32_t rank = UINT32_MAX;
        std::uint64_t timestamp_unix_ms = 0;
        std::wstring display_name;
    };

    void RefreshCacheLocked() const;
    EntryMeta LookupMetaLocked(const std::wstring& folded_key) const;
    std::wstring ResolveDisplayName(const std::wstring& path) const;

    std::atomic<ULONG> ref_count_{1};
    PIDLIST_ABSOLUTE root_pidl_ = nullptr;

    mutable std::mutex cache_mutex_;
    mutable bool cache_loaded_ = false;
    mutable FILETIME cached_mtime_{};
    mutable DWORD cached_size_low_ = 0;
    mutable std::vector<MruEntry> cached_entries_;
    mutable std::unordered_map<std::wstring, EntryMeta> cached_meta_;
};

}  // namespace rfw
