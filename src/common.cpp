#include "common.h"

#include <shlobj.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace rfw {
namespace {

constexpr std::uint32_t kRfwPidlMagic = 0x32574652u;  // "RFW2"

#pragma pack(push, 1)
struct RfwPidlHeader {
    USHORT cb;
    std::uint32_t magic;
    std::uint16_t path_chars;
};
#pragma pack(pop)

bool IsDriveLetter(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

std::wstring TrimWide(std::wstring_view s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) {
        ++a;
    }
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) {
        --b;
    }
    return std::wstring(s.substr(a, b - a));
}

std::string TrimAscii(std::string_view s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) {
        ++a;
    }
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) {
        --b;
    }
    return std::string(s.substr(a, b - a));
}

bool ParseUint(const std::string& s, unsigned long& out) {
    if (s.empty() || s[0] < '0' || s[0] > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long val = std::strtoul(s.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    out = val;
    return true;
}

std::vector<std::wstring> SplitSemicolonPaths(std::wstring_view raw) {
    std::vector<std::wstring> result;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::size_t sep = raw.find(L';', pos);
        if (sep == std::wstring_view::npos) {
            sep = raw.size();
        }
        const std::wstring norm = NormalizeFolderPath(raw.substr(pos, sep - pos));
        if (!norm.empty()) {
            result.push_back(norm);
        }
        pos = (sep < raw.size()) ? (sep + 1) : sep;
    }
    return result;
}

}  // namespace

std::wstring NormalizeFolderPath(std::wstring_view raw_path) {
    std::wstring p = TrimWide(raw_path);
    if (p.empty()) {
        return {};
    }

    if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') {
        p = TrimWide(std::wstring_view(p).substr(1, p.size() - 2));
        if (p.empty()) {
            return {};
        }
    }

    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        p = L"\\\\" + p.substr(8);
    } else if (p.rfind(L"\\\\?\\", 0) == 0) {
        p = p.substr(4);
    }

    if (p.rfind(L"::", 0) == 0 || p.rfind(L"shell:", 0) == 0) {
        return {};
    }

    std::replace(p.begin(), p.end(), L'/', L'\\');

    std::wstring collapsed;
    collapsed.reserve(p.size());
    const bool is_unc = (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\');
    std::size_t i = 0;
    if (is_unc) {
        collapsed.append(L"\\\\");
        i = 2;
    }
    for (; i < p.size(); ++i) {
        if (p[i] == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') {
            continue;
        }
        collapsed.push_back(p[i]);
    }
    p.swap(collapsed);

    if (is_unc) {
        const std::size_t server_end = p.find(L'\\', 2);
        if (server_end == std::wstring::npos || server_end == 2 || server_end + 1 >= p.size()) {
            return {};
        }
        while (p.size() > server_end + 1 && p.back() == L'\\') {
            p.pop_back();
        }
        return (p.size() > server_end + 1) ? p : std::wstring{};
    }

    if (p.size() < 2 || !IsDriveLetter(p[0]) || p[1] != L':') {
        return {};
    }
    p[0] = static_cast<wchar_t>(towupper(p[0]));
    if (p.size() == 2) {
        p.push_back(L'\\');
        return p;
    }
    if (p[2] != L'\\') {
        return {};
    }

    while (p.size() > 3 && p.back() == L'\\') {
        p.pop_back();
    }
    return p;
}

std::wstring FoldPathForCompare(std::wstring_view normalized_path) {
    if (normalized_path.empty()) {
        return {};
    }
    const int src_len = static_cast<int>(normalized_path.size());
    const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                     normalized_path.data(), src_len, nullptr, 0,
                                     nullptr, nullptr, 0);
    if (needed <= 0) {
        std::wstring fallback(normalized_path);
        std::transform(fallback.begin(), fallback.end(), fallback.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        return fallback;
    }
    std::wstring folded(static_cast<std::size_t>(needed), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                  normalized_path.data(), src_len, folded.data(), needed,
                  nullptr, nullptr, 0);
    return folded;
}

bool IsSubpathOrEqual(std::wstring_view folded_path, std::wstring_view folded_prefix) {
    if (folded_prefix.empty() || folded_path.size() < folded_prefix.size()) {
        return false;
    }
    if (folded_path.compare(0, folded_prefix.size(), folded_prefix) != 0) {
        return false;
    }
    if (folded_path.size() == folded_prefix.size() || folded_prefix.back() == L'\\') {
        return true;
    }
    return folded_path[folded_prefix.size()] == L'\\';
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        out.data(), needed);
    return out;
}

MruStore::MruStore(std::size_t max_entries) {
    SetMaxEntries(max_entries);
}

void MruStore::SetMaxEntries(std::size_t max_entries) {
    max_entries_ = std::clamp<std::size_t>(max_entries, 1, 100);
    if (entries_.size() > max_entries_) {
        entries_.resize(max_entries_);
    }
}

void MruStore::SetExcludedPrefixes(const std::vector<std::wstring>& prefixes) {
    excluded_folded_.clear();
    for (const auto& raw : prefixes) {
        const std::wstring norm = NormalizeFolderPath(raw);
        if (!norm.empty()) {
            excluded_folded_.push_back(FoldPathForCompare(norm));
        }
    }
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
                       [this](const MruEntry& e) { return IsExcluded(e.path); }),
        entries_.end());
}

bool MruStore::IsExcluded(std::wstring_view normalized_path) const {
    if (excluded_folded_.empty()) {
        return false;
    }
    const std::wstring folded = FoldPathForCompare(normalized_path);
    for (const auto& ex : excluded_folded_) {
        if (IsSubpathOrEqual(folded, ex)) {
            return true;
        }
    }
    return false;
}

bool MruStore::RecordVisit(std::wstring_view raw_path, std::uint64_t timestamp_unix_ms) {
    const std::wstring norm = NormalizeFolderPath(raw_path);
    if (norm.empty() || IsExcluded(norm)) {
        return false;
    }

    const std::wstring key = FoldPathForCompare(norm);

    if (!entries_.empty() && FoldPathForCompare(entries_.front().path) == key) {
        const bool casing_changed = (entries_.front().path != norm);
        entries_.front().path = norm;
        if (timestamp_unix_ms > entries_.front().last_used_unix_ms) {
            entries_.front().last_used_unix_ms = timestamp_unix_ms;
        }
        return casing_changed;
    }

    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [&key](const MruEntry& e) { return FoldPathForCompare(e.path) == key; });
    if (it != entries_.end()) {
        entries_.erase(it);
    }

    if (!entries_.empty() && timestamp_unix_ms <= entries_.front().last_used_unix_ms) {
        timestamp_unix_ms = entries_.front().last_used_unix_ms + 1;
    }

    entries_.insert(entries_.begin(), MruEntry{norm, timestamp_unix_ms});
    if (entries_.size() > max_entries_) {
        entries_.resize(max_entries_);
    }
    return true;
}

void MruStore::Clear() {
    entries_.clear();
}

std::string MruStore::SerializeTsv() const {
    std::string out;
    out.reserve(entries_.size() * 80);
    for (const auto& e : entries_) {
        out.append(std::to_string(e.last_used_unix_ms));
        out.push_back('\t');
        out.append(WideToUtf8(e.path));
        out.push_back('\n');
    }
    return out;
}

bool MruStore::DeserializeTsv(std::string_view utf8_content) {
    if (utf8_content.size() >= 3 &&
        static_cast<unsigned char>(utf8_content[0]) == 0xEF &&
        static_cast<unsigned char>(utf8_content[1]) == 0xBB &&
        static_cast<unsigned char>(utf8_content[2]) == 0xBF) {
        utf8_content.remove_prefix(3);
    }

    std::vector<MruEntry> loaded;
    std::unordered_set<std::wstring> seen;

    std::size_t pos = 0;
    while (pos < utf8_content.size()) {
        std::size_t nl = utf8_content.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = utf8_content.size();
        }
        std::string_view line = utf8_content.substr(pos, nl - pos);
        pos = (nl < utf8_content.size()) ? (nl + 1) : nl;

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || tab == 0 || tab + 1 >= line.size()) {
            continue;
        }

        std::uint64_t ts = 0;
        bool ts_ok = true;
        for (std::size_t i = 0; i < tab; ++i) {
            const char ch = line[i];
            if (ch < '0' || ch > '9') {
                ts_ok = false;
                break;
            }
            const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
            if (ts > (UINT64_MAX - digit) / 10) {
                ts_ok = false;
                break;
            }
            ts = ts * 10 + digit;
        }
        if (!ts_ok) {
            continue;
        }

        const std::wstring norm = NormalizeFolderPath(Utf8ToWide(line.substr(tab + 1)));
        if (norm.empty() || IsExcluded(norm)) {
            continue;
        }
        const std::wstring key = FoldPathForCompare(norm);
        if (!seen.insert(key).second) {
            continue;
        }

        loaded.push_back(MruEntry{norm, ts});
        if (loaded.size() >= max_entries_) {
            break;
        }
    }

    entries_ = std::move(loaded);
    return true;
}

std::wstring GetAppDataDir() {
    ScopedCoTaskMem<wchar_t> local_app_data;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, local_app_data.Put())) &&
        local_app_data) {
        return std::wstring(local_app_data.Get()) + L"\\RecentFoldersWatcher";
    }
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    return std::wstring(temp) + L"RecentFoldersWatcher";
}

std::wstring GetHistoryFilePath() {
    return GetAppDataDir() + L"\\history.tsv";
}

bool SaveDefaultConfigIfMissing(const AppConfig& cfg) {
    if (GetFileAttributesW(cfg.config_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    CreateDirectoryW(cfg.app_data_dir.c_str(), nullptr);

    std::ofstream f(cfg.config_file, std::ios::binary | std::ios::trunc);
    if (!f) {
        return false;
    }

    f << "# RecentFoldersWatcher configuration (UTF-8)\n"
      << "# Restart the app after editing.\n\n"
      << "max_entries=" << cfg.max_entries << "\n"
      << "poll_interval_ms=" << cfg.poll_interval_ms << "\n"
      << "# Semicolon-separated folder prefixes to ignore\n"
      << "exclude_prefixes=\n";

    return f.good();
}

AppConfig LoadOrCreateConfig() {
    AppConfig cfg;
    cfg.app_data_dir = GetAppDataDir();
    cfg.history_file = cfg.app_data_dir + L"\\history.tsv";
    cfg.config_file = cfg.app_data_dir + L"\\config.ini";

    CreateDirectoryW(cfg.app_data_dir.c_str(), nullptr);
    SaveDefaultConfigIfMissing(cfg);

    std::ifstream f(cfg.config_file, std::ios::binary);
    if (f) {
        std::string line;
        bool first_line = true;
        while (std::getline(f, line)) {
            if (first_line) {
                first_line = false;
                if (line.size() >= 3 &&
                    static_cast<unsigned char>(line[0]) == 0xEF &&
                    static_cast<unsigned char>(line[1]) == 0xBB &&
                    static_cast<unsigned char>(line[2]) == 0xBF) {
                    line.erase(0, 3);
                }
            }
            const std::string trimmed = TrimAscii(line);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
                continue;
            }
            const std::size_t eq = trimmed.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            const std::string key = TrimAscii(std::string_view(trimmed).substr(0, eq));
            const std::string val = TrimAscii(std::string_view(trimmed).substr(eq + 1));
            unsigned long num = 0;

            if (key == "max_entries" && ParseUint(val, num)) {
                cfg.max_entries = std::clamp<std::size_t>(num, 1, 100);
            } else if (key == "poll_interval_ms" && ParseUint(val, num)) {
                cfg.poll_interval_ms = std::clamp<std::uint32_t>(num, 100, 5000);
            } else if (key == "exclude_prefixes" && !val.empty()) {
                cfg.exclude_prefixes = SplitSemicolonPaths(Utf8ToWide(val));
            }
        }
    }

    ScopedCoTaskMem<wchar_t> recent_dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Recent, 0, nullptr, recent_dir.Put())) && recent_dir) {
        cfg.exclude_prefixes.push_back(recent_dir.Get());
    }

    return cfg;
}

bool DirectoryExists(std::wstring_view path) {
    if (path.empty()) {
        return false;
    }
    const std::wstring p(path);
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

bool DirectoryExistsFast(std::wstring_view path) {
    if (path.empty()) {
        return false;
    }
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        return true;
    }
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
        const wchar_t root[4] = {path[0], L':', L'\\', L'\0'};
        if (GetDriveTypeW(root) == DRIVE_REMOTE) {
            return true;
        }
    }
    return DirectoryExists(path);
}

bool LoadHistoryFile(std::wstring_view file_path, MruStore& store) {
    const std::wstring path(file_path);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    constexpr std::size_t kMaxHistoryBytes = 4ULL * 1024 * 1024;
    std::string content;
    LARGE_INTEGER file_size{};
    if (GetFileSizeEx(h, &file_size) && file_size.QuadPart > 0 &&
        static_cast<std::uint64_t>(file_size.QuadPart) <= kMaxHistoryBytes) {
        content.reserve(static_cast<std::size_t>(file_size.QuadPart));
    }

    char buf[4096];
    DWORD bytes_read = 0;
    bool read_ok = true;
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &bytes_read, nullptr)) {
            read_ok = false;
            break;
        }
        if (bytes_read == 0) {
            break;
        }
        content.append(buf, bytes_read);
        if (content.size() > kMaxHistoryBytes) {
            read_ok = false;
            break;
        }
    }
    CloseHandle(h);
    if (!read_ok) {
        return false;
    }
    return store.DeserializeTsv(content);
}

bool SaveHistoryFile(std::wstring_view file_path, const MruStore& store) {
    const std::wstring target(file_path);

    ULARGE_INTEGER prev_mtime{};
    WIN32_FILE_ATTRIBUTE_DATA prev_fad{};
    if (GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &prev_fad)) {
        prev_mtime.LowPart = prev_fad.ftLastWriteTime.dwLowDateTime;
        prev_mtime.HighPart = prev_fad.ftLastWriteTime.dwHighDateTime;
    }

    const std::wstring tmp = target + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    const std::string data = store.SerializeTsv();
    const char* ptr = data.data();
    std::size_t remaining = data.size();
    bool write_ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 65536));
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
            write_ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }

    if (write_ok && prev_mtime.QuadPart != 0) {
        FILETIME new_ft{};
        if (GetFileTime(h, nullptr, nullptr, &new_ft)) {
            ULARGE_INTEGER new_mtime{};
            new_mtime.LowPart = new_ft.dwLowDateTime;
            new_mtime.HighPart = new_ft.dwHighDateTime;
            if (new_mtime.QuadPart <= prev_mtime.QuadPart) {
                new_mtime.QuadPart = prev_mtime.QuadPart + 10000ULL;
                new_ft.dwLowDateTime = new_mtime.LowPart;
                new_ft.dwHighDateTime = new_mtime.HighPart;
                SetFileTime(h, nullptr, nullptr, &new_ft);
            }
        }
    }

    CloseHandle(h);
    if (!write_ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    constexpr DWORD kRetryDelaysMs[] = {5, 10, 20};
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (MoveFileExW(tmp.c_str(), target.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        const DWORD err = GetLastError();
        if ((err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) || attempt == 3) {
            break;
        }
        Sleep(kRetryDelaysMs[attempt]);
    }

    DeleteFileW(tmp.c_str());
    return false;
}

bool ReadHistoryReadOnly(std::wstring_view file_path,
                         std::vector<MruEntry>& out_entries,
                         std::size_t max_entries) {
    MruStore store(max_entries);
    if (!LoadHistoryFile(file_path, store)) {
        return false;
    }
    store.Prune([](const std::wstring& p) { return DirectoryExistsFast(p); });
    out_entries = store.Entries();
    return true;
}

PITEMID_CHILD CreateChildPidl(std::wstring_view normalized_path) {
    if (normalized_path.empty() || normalized_path.size() > 4096) {
        return nullptr;
    }
    const std::size_t path_bytes = (normalized_path.size() + 1) * sizeof(wchar_t);
    const std::size_t item_bytes = sizeof(RfwPidlHeader) + path_bytes;
    if (item_bytes > 0xFFFCu) {
        return nullptr;
    }

    const std::size_t total_bytes = item_bytes + sizeof(USHORT);
    auto* raw = static_cast<std::uint8_t*>(CoTaskMemAlloc(total_bytes));
    if (!raw) {
        return nullptr;
    }
    std::memset(raw, 0, total_bytes);

    auto* hdr = reinterpret_cast<RfwPidlHeader*>(raw);
    hdr->cb = static_cast<USHORT>(item_bytes);
    hdr->magic = kRfwPidlMagic;
    hdr->path_chars = static_cast<std::uint16_t>(normalized_path.size());

    wchar_t* dst = reinterpret_cast<wchar_t*>(raw + sizeof(RfwPidlHeader));
    std::memcpy(dst, normalized_path.data(), normalized_path.size() * sizeof(wchar_t));
    dst[normalized_path.size()] = L'\0';

    return reinterpret_cast<PITEMID_CHILD>(raw);
}

bool ParseChildPidl(PCUIDLIST_RELATIVE pidl, std::wstring& out_path) {
    if (!pidl) {
        return false;
    }
    const auto* raw = reinterpret_cast<const std::uint8_t*>(pidl);
    const USHORT cb = pidl->mkid.cb;
    if (cb < sizeof(RfwPidlHeader) + sizeof(wchar_t)) {
        return false;
    }

    RfwPidlHeader hdr{};
    std::memcpy(&hdr, raw, sizeof(RfwPidlHeader));
    if (hdr.magic != kRfwPidlMagic) {
        return false;
    }

    const std::size_t expected_bytes =
        sizeof(RfwPidlHeader) + (static_cast<std::size_t>(hdr.path_chars) + 1) * sizeof(wchar_t);
    if (hdr.path_chars == 0 || expected_bytes > cb) {
        return false;
    }

    const auto* chars = reinterpret_cast<const wchar_t*>(raw + sizeof(RfwPidlHeader));
    if (chars[hdr.path_chars] != L'\0') {
        return false;
    }

    out_path.assign(chars, hdr.path_chars);
    return true;
}

void NotifyShellNamespaceUpdated() {
    const std::wstring parse_name = std::wstring(L"shell:::") + kClsidRecentFoldersNseStr;
    ScopedCoTaskMem<ITEMIDLIST_ABSOLUTE> pidl;
    if (SUCCEEDED(SHParseDisplayName(parse_name.c_str(), nullptr, pidl.Put(), 0, nullptr)) && pidl) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, pidl.Get(), nullptr);
    }
}

void NotifyShellNamespaceDiff(const std::vector<std::wstring>& prev_paths,
                              const std::vector<std::wstring>& new_paths) {
    const std::wstring parse_name = std::wstring(L"shell:::") + kClsidRecentFoldersNseStr;
    ScopedCoTaskMem<ITEMIDLIST_ABSOLUTE> root_pidl;
    if (FAILED(SHParseDisplayName(parse_name.c_str(), nullptr, root_pidl.Put(), 0, nullptr)) ||
        !root_pidl) {
        return;
    }

    auto folded_leaf = [](const std::wstring& p) -> std::wstring {
        if (p.size() == 3 && p[1] == L':' && p[2] == L'\\') {
            return FoldPathForCompare(p);
        }
        const std::size_t slash = p.rfind(L'\\');
        return FoldPathForCompare((slash != std::wstring::npos && slash + 1 < p.size())
                                      ? std::wstring_view(p).substr(slash + 1)
                                      : std::wstring_view(p));
    };

    std::unordered_map<std::wstring, std::size_t> prev_rank;
    std::unordered_map<std::wstring, std::size_t> prev_leaf_counts;
    prev_rank.reserve(prev_paths.size());
    prev_leaf_counts.reserve(prev_paths.size());
    for (std::size_t i = 0; i < prev_paths.size(); ++i) {
        prev_rank.emplace(FoldPathForCompare(prev_paths[i]), i);
        ++prev_leaf_counts[folded_leaf(prev_paths[i])];
    }

    std::unordered_set<std::wstring> new_keys;
    std::unordered_map<std::wstring, std::size_t> new_leaf_counts;
    new_keys.reserve(new_paths.size());
    new_leaf_counts.reserve(new_paths.size());
    for (const auto& p : new_paths) {
        new_keys.insert(FoldPathForCompare(p));
        ++new_leaf_counts[folded_leaf(p)];
    }

    auto notify_child = [&](LONG event_id, UINT flags, const std::wstring& path) {
        PITEMID_CHILD child = CreateChildPidl(path);
        if (!child) {
            return;
        }
        PIDLIST_ABSOLUTE full = ILCombine(root_pidl.Get(), child);
        CoTaskMemFree(child);
        if (full) {
            SHChangeNotify(event_id, SHCNF_IDLIST | flags, full, nullptr);
            CoTaskMemFree(full);
        }
    };

    for (const auto& old_p : prev_paths) {
        if (new_keys.count(FoldPathForCompare(old_p)) == 0) {
            notify_child(SHCNE_RMDIR, SHCNF_FLUSHNOWAIT, old_p);
        }
    }

    // Iterate from lowest moved rank up to rank 0 so each insertion lands cleanly in final order.
    for (std::size_t idx = new_paths.size(); idx-- > 0;) {
        const auto& p = new_paths[idx];
        const std::wstring key = FoldPathForCompare(p);
        const auto it = prev_rank.find(key);
        if (it == prev_rank.end()) {
            notify_child(SHCNE_MKDIR, SHCNF_FLUSHNOWAIT, p);
        } else if (idx < it->second) {
            // Promoted upward: flush removal before re-insert so Explorer doesn't coalesce RMDIR+MKDIR.
            notify_child(SHCNE_RMDIR, SHCNF_FLUSH, p);
            notify_child(SHCNE_MKDIR, SHCNF_FLUSHNOWAIT, p);
        } else {
            const std::wstring leaf = folded_leaf(p);
            const std::size_t pc = prev_leaf_counts[leaf];
            const std::size_t nc = new_leaf_counts[leaf];
            if (pc != nc && (pc > 1 || nc > 1)) {
                notify_child(SHCNE_UPDATEITEM, SHCNF_FLUSHNOWAIT, p);
            }
        }
    }
}

}  // namespace rfw
