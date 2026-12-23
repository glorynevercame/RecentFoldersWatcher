#pragma once

#include <windows.h>
#include <guiddef.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace rfw {

// {A7B4F2E1-6C39-4D8A-9E15-3F8B2C1D4E90}
inline constexpr GUID kClsidRecentFoldersNse = {
    0xA7B4F2E1, 0x6C39, 0x4D8A, {0x9E, 0x15, 0x3F, 0x8B, 0x2C, 0x1D, 0x4E, 0x90}};

inline constexpr const wchar_t* kClsidRecentFoldersNseStr =
    L"{A7B4F2E1-6C39-4D8A-9E15-3F8B2C1D4E90}";

inline constexpr const wchar_t* kNseDisplayName = L"Recent Folders";

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T* Get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T** Put() noexcept {
        Reset();
        return &ptr_;
    }

    void** PutVoid() noexcept {
        Reset();
        return reinterpret_cast<void**>(&ptr_);
    }

    void Reset() noexcept {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

template <typename T>
class ScopedCoTaskMem {
public:
    ScopedCoTaskMem() = default;
    ~ScopedCoTaskMem() { Reset(); }

    ScopedCoTaskMem(const ScopedCoTaskMem&) = delete;
    ScopedCoTaskMem& operator=(const ScopedCoTaskMem&) = delete;

    T* Get() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T** Put() noexcept {
        Reset();
        return &ptr_;
    }

    void Reset() noexcept {
        if (ptr_) {
            CoTaskMemFree(ptr_);
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

class ScopedComInit {
public:
    explicit ScopedComInit(DWORD flags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)
        : hr_(CoInitializeEx(nullptr, flags)) {}
    ~ScopedComInit() {
        if (SUCCEEDED(hr_)) {
            CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    bool Ok() const noexcept { return SUCCEEDED(hr_); }

private:
    HRESULT hr_ = E_FAIL;
};

struct MruEntry {
    std::wstring path;
    std::uint64_t last_used_unix_ms = 0;
};

struct AppConfig {
    std::size_t max_entries = 25;
    std::uint32_t poll_interval_ms = 350;
    std::wstring app_data_dir;
    std::wstring history_file;
    std::wstring config_file;
    std::vector<std::wstring> exclude_prefixes;
};

std::wstring NormalizeFolderPath(std::wstring_view raw_path);
std::wstring FoldPathForCompare(std::wstring_view normalized_path);
bool IsSubpathOrEqual(std::wstring_view folded_path, std::wstring_view folded_prefix);
std::string WideToUtf8(std::wstring_view text);
std::wstring Utf8ToWide(std::string_view text);

class MruStore {
public:
    explicit MruStore(std::size_t max_entries = 25);

    void SetMaxEntries(std::size_t max_entries);
    void SetExcludedPrefixes(const std::vector<std::wstring>& prefixes);
    bool IsExcluded(std::wstring_view normalized_path) const;

    // Returns true if the ordered list changed (new entry, promoted, or path casing updated).
    bool RecordVisit(std::wstring_view raw_path, std::uint64_t timestamp_unix_ms);
    void Clear();

    template <typename Pred>
    std::size_t Prune(Pred&& keep_predicate) {
        const std::size_t before = entries_.size();
        entries_.erase(
            std::remove_if(entries_.begin(), entries_.end(),
                           [&keep_predicate](const MruEntry& e) { return !keep_predicate(e.path); }),
            entries_.end());
        return before - entries_.size();
    }

    const std::vector<MruEntry>& Entries() const noexcept { return entries_; }

    std::string SerializeTsv() const;
    bool DeserializeTsv(std::string_view utf8_content);

private:
    std::size_t max_entries_ = 25;
    std::vector<MruEntry> entries_;
    std::vector<std::wstring> excluded_folded_;
};

std::wstring GetAppDataDir();
std::wstring GetHistoryFilePath();
AppConfig LoadOrCreateConfig();
bool SaveDefaultConfigIfMissing(const AppConfig& cfg);

bool DirectoryExists(std::wstring_view path);
bool DirectoryExistsFast(std::wstring_view path);
bool LoadHistoryFile(std::wstring_view file_path, MruStore& store);
bool SaveHistoryFile(std::wstring_view file_path, const MruStore& store);
bool ReadHistoryReadOnly(std::wstring_view file_path,
                         std::vector<MruEntry>& out_entries,
                         std::size_t max_entries = 100);

// Stable path-only child PIDL shared between watcher notifications and the Shell Namespace Extension.
PITEMID_CHILD CreateChildPidl(std::wstring_view normalized_path);
bool ParseChildPidl(PCUIDLIST_RELATIVE pidl, std::wstring& out_path);

void NotifyShellNamespaceUpdated();
void NotifyShellNamespaceDiff(const std::vector<std::wstring>& prev_paths,
                              const std::vector<std::wstring>& new_paths);

}  // namespace rfw
