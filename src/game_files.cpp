// ---------------------------------------------------------------------------
// game_files.cpp — access to files in the player's X4 profile folder
// ---------------------------------------------------------------------------
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>     // SHGetKnownFolderPath, FOLDERID_Documents

#include <x4native.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "game_files.h"

namespace x4mcp {
namespace {

// The folders in use. Written on the UI thread, read by HTTP threads.
std::mutex g_mutex;
std::wstring g_profile_dir;     // <Documents>\Egosoft\X4\<profile id>
std::wstring g_save_dir;        // <profile>\save
bool g_from_game = false;       // reported by the game (not guessed)
bool g_fallback_logged = false;

constexpr size_t kReadWindow = 1024 * 1024;  // bytes read from the end of a log
constexpr size_t kMaxOutput  = 64 * 1024;    // bytes of log text returned
constexpr int    kMaxLines   = 2000;

std::wstring to_wide(const std::string& s, UINT codepage) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(codepage, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(codepage, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool is_directory(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool is_file(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring strip_trailing_separators(std::wstring p) {
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

std::wstring parent_of(const std::wstring& p) {
    auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : p.substr(0, pos);
}

// Fallback while the game has not reported its save folder: the most
// recently modified folder under <Documents>\Egosoft\X4. On a machine with
// several profiles this can be the wrong one.
std::wstring most_recent_profile() {
    PWSTR docs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) return {};
    std::wstring base = std::wstring(docs) + L"\\Egosoft\\X4";
    CoTaskMemFree(docs);

    std::wstring best;
    FILETIME best_time{};
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.') continue;
        if (CompareFileTime(&fd.ftLastWriteTime, &best_time) > 0) {
            best_time = fd.ftLastWriteTime;
            best = fd.cFileName;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best.empty() ? std::wstring{} : base + L"\\" + best;
}

// The profile and save folders to use now.
void folders(std::wstring& profile, std::wstring& save) {
    std::lock_guard lock(g_mutex);
    if (!g_from_game && g_profile_dir.empty()) {
        g_profile_dir = most_recent_profile();
        g_save_dir = g_profile_dir.empty() ? L"" : g_profile_dir + L"\\save";
        if (!g_fallback_logged) {
            g_fallback_logged = true;
            x4n::log::warn("The game has not reported its save folder yet; using the most recently "
                           "used profile folder until it does");
        }
    }
    profile = g_profile_dir;
    save = g_save_dir;
}

// Windows device names: "nul.log" opens the device NUL, not a file.
bool is_device_name(const std::string& name) {
    std::string stem = name.substr(0, name.find('.'));
    for (auto& c : stem) c = (char)std::tolower((unsigned char)c);
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    return stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
           stem[3] >= '0' && stem[3] <= '9';
}

// A name that cannot leave its folder: ASCII letters, digits, '_', '-' and
// '.', not starting with '.', no "..", at most 64 characters, and not a
// device name. This rules out separators, drive letters, ".." and devices.
bool is_plain_name(const std::string& s) {
    if (s.empty() || s.size() > 64 || s[0] == '.') return false;
    if (s.find("..") != std::string::npos) return false;
    for (char c : s) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return !is_device_name(s);
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           std::equal(suffix.rbegin(), suffix.rend(), s.rbegin(),
                      [](char a, char b) { return std::tolower((unsigned char)a) == b; });
}

uint64_t to_ticks(const FILETIME& ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// Reads the last kReadWindow bytes of `path`, a disk file. The log writers
// keep their files open, so the file is opened with every sharing flag.
// `shown` names the file in messages.
bool read_tail_bytes(const std::wstring& path, const std::string& shown, std::string& data,
                     bool& from_start, std::string& err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        err = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            ? "not found: " + shown
            : "cannot open " + shown + " (Windows error " + std::to_string(e) + ")";
        return false;
    }
    if (GetFileType(h) != FILE_TYPE_DISK) {
        CloseHandle(h);
        err = shown + " is not a file";
        return false;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    uint64_t total = (uint64_t)size.QuadPart;
    uint64_t start = total > kReadWindow ? total - kReadWindow : 0;
    LARGE_INTEGER pos{};
    pos.QuadPart = (LONGLONG)start;
    SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);

    data.resize((size_t)(total - start));
    size_t got = 0;
    while (got < data.size()) {
        DWORD n = 0;
        if (!ReadFile(h, data.data() + got, (DWORD)(data.size() - got), &n, nullptr) || n == 0)
            break;
        got += n;
    }
    CloseHandle(h);
    data.resize(got);
    from_start = (start == 0);
    return true;
}

} // namespace

bool set_save_folder(const char* save_folder) {
    if (!save_folder || !save_folder[0]) return false;
    // The game's string is UTF-8 in practice; fall back to the ANSI code page
    // for builds that hand out a narrow system path.
    for (UINT cp : {CP_UTF8, CP_ACP}) {
        std::wstring save = strip_trailing_separators(to_wide(save_folder, cp));
        if (!save.empty() && is_directory(save)) {
            std::lock_guard lock(g_mutex);
            bool changed = !g_from_game;
            g_save_dir = save;
            g_profile_dir = parent_of(save);
            g_from_game = true;
            if (changed && g_fallback_logged)
                x4n::log::info("The game reported its save folder; using that profile folder now");
            return true;
        }
    }
    return false;
}

bool save_folder_known() {
    std::lock_guard lock(g_mutex);
    return g_from_game;
}

bool save_slot_file_exists(const std::string& slot) {
    return save_slot_write_time(slot) != 0;
}

uint64_t save_slot_write_time(const std::string& slot) {
    std::wstring profile, save;
    folders(profile, save);
    if (save.empty() || !is_plain_name(slot)) return 0;
    uint64_t newest = 0;
    for (const wchar_t* ext : {L".xml.gz", L".xml"}) {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        std::wstring path = save + L"\\" + to_wide(slot, CP_UTF8) + ext;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) &&
            !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            newest = std::max(newest, to_ticks(a.ftLastWriteTime));
    }
    return newest;
}

uint64_t now_filetime() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return to_ticks(ft);
}

bool is_plain_log_name(const std::string& name) {
    return is_plain_name(name) && (ends_with(name, ".log") || ends_with(name, ".txt"));
}

std::string read_log_tail(const std::string& source, const std::string& extension,
                          const std::string& file, int lines) {
    std::wstring profile, save;
    folders(profile, save);
    if (profile.empty()) return "error:the X4 profile folder is unknown";
    lines = std::clamp(lines, 1, kMaxLines);

    // Path inside the profile folder. Only this relative path is shown to
    // the client: the full path contains the Windows user name.
    std::string relative;
    if (source == "x4native") {
        relative = "x4native\\x4native.log";
    } else if (source == "game") {
        relative = "debuglog.txt";
        if (!is_file(profile + L"\\debuglog.txt"))
            return "error:no debuglog.txt in the profile folder; start X4 with "
                   "\"-logfile debuglog.txt\" to get the game's debug log";
    } else if (source == "extension") {
        std::string ext = extension.empty() ? "x4mcp" : extension;
        if (!is_plain_name(ext)) return "error:invalid extension id";
        std::string name = file.empty() ? ext + ".log" : file;
        if (!is_plain_log_name(name))
            return "error:invalid file name (a plain *.log or *.txt name is required)";
        relative = "x4native\\" + ext + "\\" + name;
    } else {
        return "error:unknown source (use x4native, extension or game)";
    }

    std::string data, err;
    bool from_start = false;
    if (!read_tail_bytes(profile + L"\\" + to_wide(relative, CP_UTF8), relative, data,
                         from_start, err))
        return "error:" + err;

    // Split into lines. When the window starts mid-file its first line is
    // partial and is dropped.
    std::vector<std::string_view> all;
    std::string_view rest(data);
    if (!from_start) {
        auto nl = rest.find('\n');
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
    }
    while (!rest.empty()) {
        auto nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        all.push_back(line);
        if (nl == std::string_view::npos) break;
        rest = rest.substr(nl + 1);
    }

    size_t first = all.size() > (size_t)lines ? all.size() - lines : 0;
    // Keep the output under kMaxOutput by dropping the oldest lines.
    size_t bytes = 0;
    size_t keep_from = all.size();
    while (keep_from > first && bytes + all[keep_from - 1].size() + 1 <= kMaxOutput) {
        bytes += all[keep_from - 1].size() + 1;
        --keep_from;
    }
    bool truncated = keep_from > first;

    std::string out = "# <profile>\\" + relative + " — last " + std::to_string(all.size() - keep_from) +
                      " line(s)" + (truncated ? " (older lines cut to stay under 64 KiB)" : "") + "\n";
    for (size_t i = keep_from; i < all.size(); ++i) {
        out.append(all[i]);
        out.push_back('\n');
    }
    return out;
}

} // namespace x4mcp
