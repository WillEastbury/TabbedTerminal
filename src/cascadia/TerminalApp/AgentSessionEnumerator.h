// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// Shared header-only enumerator for local sessions across all 5 agent CLIs:
//   - Grok Build CLI     (%USERPROFILE%\.grok\sessions\*\*\summary.json)
//   - Antigravity CLI    (%USERPROFILE%\.gemini\antigravity-cli\conversation_summaries.db)
//   - OpenCode CLI       (%USERPROFILE%\.local\share\opencode\opencode.db)
//   - Codex CLI          (%USERPROFILE%\.codex\state_5.sqlite)
//   - GitHub Copilot CLI (%USERPROFILE%\.copilot\session-state\*\workspace.yaml)
//
// Header-only with no pch.h dependency so both TerminalAppLib and wt-launcher
// can include it directly. Uses dynamic winsqlite3.dll loading (read-only) so
// no import library is required and agent DBs are never modified.

#pragma once

#include <windows.h>
#include <objbase.h>
#pragma comment(lib, "ole32.lib")

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <execution>
#include <filesystem>
#include <future>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace AgentSessionEnumerator
{
    enum class AgentKind : int
    {
        Grok = 0,
        Antigravity = 1,
        OpenCode = 2,
        Codex = 3,
        Copilot = 4,
        Claude = 5
    };

    enum class AgentTurnState : int
    {
        Unknown = 0,
        Working = 1,
        Completed = 2,
        WaitingOnUser = 3
    };

    struct RepoInfo
    {
        std::wstring name;
        std::wstring fullPath;
        bool hasAgentsMd{ false };
    };

    struct AgentSessionInfo
    {
        AgentKind agent{ AgentKind::Copilot };
        std::wstring agentLabel;
        std::wstring agentShort;
        std::wstring id;
        std::wstring title;
        std::wstring workingDir;
        std::wstring sourceWorkspaceDir;
        std::wstring repoOrFolder;
        std::wstring issueHint;
        std::wstring resumeCommand;
        std::wstring yoloFlag;
        std::wstring updatedDisplay;
        std::wstring model;
        std::wstring gitBranch;
        int64_t sortEpochSeconds{ 0 };
        AgentTurnState turnState{ AgentTurnState::Unknown };

        std::wstring BuildLaunchCommand(bool yolo) const;
    };

    namespace detail
    {
        namespace fs = std::filesystem;

        inline std::wstring GetUserProfile()
        {
            wchar_t* buf = nullptr;
            size_t len = 0;
            if (_wdupenv_s(&buf, &len, L"USERPROFILE") != 0 || !buf)
            {
                return {};
            }
            std::wstring out(buf);
            std::free(buf);
            return out;
        }

        inline std::wstring Utf8ToWide(std::string_view s)
        {
            if (s.empty())
            {
                return {};
            }
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (n <= 0)
            {
                return {};
            }
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        }

        inline std::string WideToUtf8(std::wstring_view w)
        {
            if (w.empty())
            {
                return {};
            }
            const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (n <= 0)
            {
                return {};
            }
            std::string s(static_cast<size_t>(n), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
            return s;
        }

        inline std::string ReadSmallFileBytes(const std::wstring& path, size_t maxBytes = 256 * 1024)
        {
            HANDLE h = CreateFileW(path.c_str(),
                                   GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr,
                                   OPEN_EXISTING,
                                   FILE_FLAG_SEQUENTIAL_SCAN,
                                   nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                return {};
            }
            std::string out;
            char buf[16384];
            DWORD rd = 0;
            while (out.size() < maxBytes && ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0)
            {
                out.append(buf, rd);
            }
            CloseHandle(h);
            return out;
        }

        inline std::wstring TrimW(std::wstring_view sv)
        {
            while (!sv.empty() && std::iswspace(sv.front()))
            {
                sv.remove_prefix(1);
            }
            while (!sv.empty() && std::iswspace(sv.back()))
            {
                sv.remove_suffix(1);
            }
            return std::wstring(sv);
        }

        inline std::wstring CleanPath(std::wstring_view raw)
        {
            auto s = TrimW(raw);
            if (s.size() >= 4 && s.substr(0, 4) == L"\\\\?\\")
            {
                s = s.substr(4);
            }
            std::replace(s.begin(), s.end(), L'/', L'\\');
            while (s.size() > 3 && s.back() == L'\\')
            {
                s.pop_back();
            }
            return s;
        }

        inline std::wstring ToLowerW(std::wstring_view sv)
        {
            std::wstring out(sv);
            std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
                return static_cast<wchar_t>(std::towlower(ch));
            });
            return out;
        }

        inline std::wstring ShortFolderName(std::wstring_view rawPath)
        {
            auto path = CleanPath(rawPath);
            if (path.empty())
            {
                return {};
            }
            const auto lastSlash = path.find_last_of(L'\\');
            if (lastSlash == std::wstring::npos || lastSlash + 1 >= path.size())
            {
                return path;
            }
            const std::wstring leaf = path.substr(lastSlash + 1);
            const std::wstring parentPath = path.substr(0, lastSlash);
            const auto prevSlash = parentPath.find_last_of(L'\\');
            if (prevSlash != std::wstring::npos && prevSlash + 1 < parentPath.size())
            {
                const std::wstring parentName = parentPath.substr(prevSlash + 1);
                const std::wstring parentLower = ToLowerW(parentName);
                const std::wstring gpPath = parentPath.substr(0, prevSlash);
                const auto gpSlash = gpPath.find_last_of(L'\\');
                const std::wstring gpName = (gpSlash != std::wstring::npos) ? gpPath.substr(gpSlash + 1) : gpPath;
                const std::wstring gpLower = ToLowerW(gpName);
                if (gpLower == L"worktrees" || gpLower == L".worktrees" ||
                    parentLower == L"worktrees" || parentLower == L".worktrees" ||
                    (parentLower.size() >= 3 && parentLower.substr(parentLower.size() - 3) == L"-wt"))
                {
                    return parentName + L"\\" + leaf;
                }
            }
            return leaf;
        }

        inline std::wstring FirstLineTrimmed(std::wstring_view text, size_t maxLen = 80)
        {
            std::wstring line;
            size_t pos = 0;
            while (pos < text.size())
            {
                auto eol = text.find(L'\n', pos);
                if (eol == std::wstring_view::npos)
                {
                    eol = text.size();
                }
                auto candidate = TrimW(text.substr(pos, eol - pos));
                pos = eol + 1;
                if (!candidate.empty())
                {
                    line = std::move(candidate);
                    break;
                }
            }
            if (line.size() > maxLen)
            {
                line = line.substr(0, maxLen - 3) + L"...";
            }
            return line;
        }

        inline int HexVal(char c)
        {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

        inline std::string UrlDecode(std::string_view in)
        {
            std::string out;
            out.reserve(in.size());
            for (size_t i = 0; i < in.size(); ++i)
            {
                if (in[i] == '%' && i + 2 < in.size())
                {
                    const int hi = HexVal(in[i + 1]);
                    const int lo = HexVal(in[i + 2]);
                    if (hi >= 0 && lo >= 0)
                    {
                        out.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(in[i]);
            }
            return out;
        }

        inline std::wstring FileUriToPath(std::string_view uri)
        {
            std::string s = UrlDecode(uri);
            if (s.rfind("file:///", 0) == 0)
            {
                s = s.substr(8);
            }
            else if (s.rfind("file://", 0) == 0)
            {
                s = s.substr(7);
            }
            return CleanPath(Utf8ToWide(s));
        }

        inline std::wstring ExtractIssueHint(std::wstring_view text)
        {
            auto isDigitW = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
            auto readDigits = [&](size_t start) -> std::wstring {
                size_t end = start;
                while (end < text.size() && isDigitW(text[end]))
                {
                    ++end;
                }
                if (end > start && end - start <= 7)
                {
                    return L"#" + std::wstring(text.substr(start, end - start));
                }
                return {};
            };

            const auto lower = ToLowerW(text);
            // Match /issues/123
            if (const auto pos = lower.find(L"/issues/"); pos != std::wstring::npos)
            {
                if (auto hit = readDigits(pos + 8); !hit.empty()) return hit;
            }
            // Match issue-123, issue_123, "issue 123", "issue #123"
            size_t searchPos = 0;
            while (const auto pos = lower.find(L"issue", searchPos))
            {
                if (pos == std::wstring::npos) break;
                size_t next = pos + 5;
                if (next < lower.size() && (lower[next] == L'-' || lower[next] == L'_' || lower[next] == L' '))
                {
                    ++next;
                }
                if (next < lower.size() && lower[next] == L'#')
                {
                    ++next;
                }
                if (auto hit = readDigits(next); !hit.empty()) return hit;
                searchPos = pos + 5;
            }
            // Match #123 (avoid matching hex colors like #ff00aa by checking digits only + boundary)
            searchPos = 0;
            while (const auto pos = text.find(L'#', searchPos))
            {
                if (pos == std::wstring_view::npos) break;
                if (pos + 1 < text.size() && isDigitW(text[pos + 1]))
                {
                    size_t end = pos + 1;
                    while (end < text.size() && isDigitW(text[end])) ++end;
                    const bool boundaryAfter = (end == text.size() || !std::iswalnum(text[end]));
                    if (boundaryAfter && end - (pos + 1) <= 7)
                    {
                        return L"#" + std::wstring(text.substr(pos + 1, end - (pos + 1)));
                    }
                }
                searchPos = pos + 1;
            }
            return {};
        }

        inline std::wstring FormatEpochLocal(int64_t epochSeconds)
        {
            if (epochSeconds <= 0)
            {
                return {};
            }
            const auto tt = static_cast<time_t>(epochSeconds);
            struct tm tmBuf{};
            if (localtime_s(&tmBuf, &tt) != 0)
            {
                return {};
            }
            wchar_t buf[32] = {};
            wcsftime(buf, ARRAYSIZE(buf), L"%Y-%m-%d %H:%M", &tmBuf);
            return buf;
        }

        // Parse ISO-8601 UTC timestamp like "2026-12-29T12:49:02.464Z" or "2026-12-29 12:49:02+00:00"
        inline int64_t ParseIso8601Utc(std::string_view s)
        {
            if (s.size() < 19)
            {
                return 0;
            }
            auto two = [&](size_t idx) -> int {
                if (idx + 1 >= s.size() || s[idx] < '0' || s[idx] > '9' || s[idx + 1] < '0' || s[idx + 1] > '9')
                    return -1;
                return (s[idx] - '0') * 10 + (s[idx + 1] - '0');
            };
            auto four = [&](size_t idx) -> int {
                const int hi = two(idx);
                const int lo = two(idx + 2);
                return (hi >= 0 && lo >= 0) ? (hi * 100 + lo) : -1;
            };
            const int yr = four(0);
            const int mo = two(5);
            const int dy = two(8);
            const int hr = two(11);
            const int mn = two(14);
            const int sc = two(17);
            if (yr < 1970 || mo < 1 || mo > 12 || dy < 1 || dy > 31 || hr < 0 || mn < 0 || sc < 0)
            {
                return 0;
            }
            struct tm tmUtc{};
            tmUtc.tm_year = yr - 1900;
            tmUtc.tm_mon = mo - 1;
            tmUtc.tm_mday = dy;
            tmUtc.tm_hour = hr;
            tmUtc.tm_min = mn;
            tmUtc.tm_sec = sc;
            tmUtc.tm_isdst = 0;
            const time_t t = _mkgmtime(&tmUtc);
            return (t == static_cast<time_t>(-1)) ? 0 : static_cast<int64_t>(t);
        }

        // Minimal JSON string extractor for flat/nested key lookups in summary.json
        inline void AppendUtf8Codepoint(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7F)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FF)
            {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0xFFFF)
            {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0x10FFFF)
            {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        inline std::string ExtractJsonString(std::string_view json, std::string_view key)
        {
            const std::string needle = "\"" + std::string(key) + "\"";
            size_t pos = 0;
            while ((pos = json.find(needle, pos)) != std::string_view::npos)
            {
                size_t p = pos + needle.size();
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
                if (p >= json.size() || json[p] != ':')
                {
                    pos += needle.size();
                    continue;
                }
                ++p;
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
                if (p >= json.size() || json[p] != '"')
                {
                    return {};
                }
                ++p;
                std::string out;
                while (p < json.size() && json[p] != '"')
                {
                    if (json[p] == '\\' && p + 1 < json.size())
                    {
                        const char esc = json[p + 1];
                        if (esc == '"' || esc == '\\' || esc == '/')
                        {
                            out.push_back(esc);
                            p += 2;
                        }
                        else if (esc == 'n')
                        {
                            out.push_back('\n');
                            p += 2;
                        }
                        else if (esc == 'r')
                        {
                            out.push_back('\r');
                            p += 2;
                        }
                        else if (esc == 't')
                        {
                            out.push_back('\t');
                            p += 2;
                        }
                        else if (esc == 'u' && p + 5 < json.size())
                        {
                            uint32_t cp = 0;
                            bool ok = true;
                            for (size_t k = 0; k < 4; ++k)
                            {
                                const int hv = HexVal(json[p + 2 + k]);
                                if (hv < 0) { ok = false; break; }
                                cp = (cp << 4) | static_cast<uint32_t>(hv);
                            }
                            if (ok)
                            {
                                AppendUtf8Codepoint(out, cp);
                                p += 6;
                            }
                            else
                            {
                                p += 2;
                            }
                        }
                        else
                        {
                            out.push_back(esc);
                            p += 2;
                        }
                    }
                    else
                    {
                        out.push_back(json[p]);
                        ++p;
                    }
                }
                return out;
            }
            return {};
        }

        inline int64_t ExtractJsonInt(std::string_view json, std::string_view key, int64_t fallback = 0)
        {
            const std::string needle = "\"" + std::string(key) + "\"";
            size_t pos = 0;
            while ((pos = json.find(needle, pos)) != std::string_view::npos)
            {
                size_t p = pos + needle.size();
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
                if (p >= json.size() || json[p] != ':')
                {
                    pos += needle.size();
                    continue;
                }
                ++p;
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
                bool neg = false;
                if (p < json.size() && json[p] == '-') { neg = true; ++p; }
                int64_t val = 0;
                bool anyDigit = false;
                while (p < json.size() && json[p] >= '0' && json[p] <= '9')
                {
                    anyDigit = true;
                    val = val * 10 + (json[p] - '0');
                    ++p;
                }
                return anyDigit ? (neg ? -val : val) : fallback;
            }
            return fallback;
        }

        // Dynamic winsqlite3.dll loader (read-only queries only)
        struct SqliteApi
        {
            using sqlite3 = void;
            using sqlite3_stmt = void;

            static constexpr int SQLITE_OK = 0;
            static constexpr int SQLITE_ROW = 100;
            static constexpr int SQLITE_OPEN_READONLY = 0x00000001;
            static constexpr int SQLITE_OPEN_URI = 0x00000040;

            using open_v2_fn = int(__cdecl*)(const char* filename, sqlite3** ppDb, int flags, const char* zVfs);
            using busy_timeout_fn = int(__cdecl*)(sqlite3* db, int ms);
            using prepare_v2_fn = int(__cdecl*)(sqlite3* db, const char* zSql, int nByte, sqlite3_stmt** ppStmt, const char** pzTail);
            using step_fn = int(__cdecl*)(sqlite3_stmt* stmt);
            using column_text_fn = const unsigned char*(__cdecl*)(sqlite3_stmt* stmt, int iCol);
            using column_int64_fn = int64_t(__cdecl*)(sqlite3_stmt* stmt, int iCol);
            using finalize_fn = int(__cdecl*)(sqlite3_stmt* stmt);
            using close_fn = int(__cdecl*)(sqlite3* db);

            HMODULE mod{ nullptr };
            open_v2_fn open_v2{ nullptr };
            busy_timeout_fn busy_timeout{ nullptr };
            prepare_v2_fn prepare_v2{ nullptr };
            step_fn step{ nullptr };
            column_text_fn column_text{ nullptr };
            column_int64_fn column_int64{ nullptr };
            finalize_fn finalize{ nullptr };
            close_fn close{ nullptr };

            static const SqliteApi& Get()
            {
                static SqliteApi api = []() {
                    SqliteApi a{};
                    a.mod = LoadLibraryW(L"winsqlite3.dll");
                    if (a.mod)
                    {
                        a.open_v2 = reinterpret_cast<open_v2_fn>(GetProcAddress(a.mod, "sqlite3_open_v2"));
                        a.busy_timeout = reinterpret_cast<busy_timeout_fn>(GetProcAddress(a.mod, "sqlite3_busy_timeout"));
                        a.prepare_v2 = reinterpret_cast<prepare_v2_fn>(GetProcAddress(a.mod, "sqlite3_prepare_v2"));
                        a.step = reinterpret_cast<step_fn>(GetProcAddress(a.mod, "sqlite3_step"));
                        a.column_text = reinterpret_cast<column_text_fn>(GetProcAddress(a.mod, "sqlite3_column_text"));
                        a.column_int64 = reinterpret_cast<column_int64_fn>(GetProcAddress(a.mod, "sqlite3_column_int64"));
                        a.finalize = reinterpret_cast<finalize_fn>(GetProcAddress(a.mod, "sqlite3_finalize"));
                        a.close = reinterpret_cast<close_fn>(GetProcAddress(a.mod, "sqlite3_close"));
                    }
                    return a;
                }();
                return api;
            }

            bool IsValid() const
            {
                return open_v2 && prepare_v2 && step && column_text && column_int64 && finalize && close;
            }

            sqlite3* OpenReadOnly(const std::wstring& path) const
            {
                if (!IsValid())
                {
                    return nullptr;
                }
                const std::string utf8Path = WideToUtf8(path);
                sqlite3* db = nullptr;
                if (open_v2(utf8Path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK && db)
                {
                    if (busy_timeout)
                    {
                        busy_timeout(db, 400);
                    }
                    return db;
                }
                if (db)
                {
                    close(db);
                    db = nullptr;
                }

                // Fallback: immutable URI mode (helps when another CLI holds WAL/SHM locks)
                std::string uriPath = utf8Path;
                std::replace(uriPath.begin(), uriPath.end(), '\\', '/');
                std::string encoded;
                encoded.reserve(uriPath.size() + 32);
                encoded += "file:///";
                for (unsigned char ch : uriPath)
                {
                    if (ch == ' ') encoded += "%20";
                    else if (ch == '#') encoded += "%23";
                    else if (ch == '?') encoded += "%3F";
                    else if (ch == '%') encoded += "%25";
                    else encoded.push_back(static_cast<char>(ch));
                }
                encoded += "?mode=ro&immutable=1";
                if (open_v2(encoded.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK && db)
                {
                    return db;
                }
                if (db)
                {
                    close(db);
                }
                return nullptr;
            }

            std::string ColumnString(sqlite3_stmt* stmt, int col) const
            {
                const auto* ptr = column_text(stmt, col);
                return ptr ? std::string(reinterpret_cast<const char*>(ptr)) : std::string{};
            }
        };

        inline int64_t FileTimeTypeToEpoch(fs::file_time_type ft)
        {
            const auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
                std::chrono::clock_cast<std::chrono::system_clock>(ft));
            return static_cast<int64_t>(std::chrono::system_clock::to_time_t(sctp));
        }

        inline void PopulateDisplayFields(AgentSessionInfo& info)
        {
            info.workingDir = CleanPath(info.workingDir);
            info.repoOrFolder = ShortFolderName(info.workingDir);
            if (info.issueHint.empty())
            {
                info.issueHint = ExtractIssueHint(info.title);
            }
            if (info.issueHint.empty())
            {
                info.issueHint = ExtractIssueHint(info.workingDir);
            }
            if (info.updatedDisplay.empty() && info.sortEpochSeconds > 0)
            {
                info.updatedDisplay = FormatEpochLocal(info.sortEpochSeconds);
            }
        }
    } // namespace detail

    inline std::vector<AgentSessionInfo> EnumerateGrok()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            const detail::fs::path root = detail::fs::path(userProfile) / L".grok" / L"sessions";
            std::error_code ec;
            if (!detail::fs::exists(root, ec)) return out;

            struct RawSession
            {
                std::wstring encodedDir;
                std::wstring id;
                std::wstring summaryPath;
                detail::fs::file_time_type mtime{};
            };

            std::vector<RawSession> raw;
            raw.reserve(256);
            for (const auto& cwdEntry : detail::fs::directory_iterator(root, ec))
            {
                if (!cwdEntry.is_directory(ec)) continue;
                const auto encodedDir = cwdEntry.path().filename().wstring();
                for (const auto& sessEntry : detail::fs::directory_iterator(cwdEntry.path(), ec))
                {
                    if (!sessEntry.is_directory(ec)) continue;
                    const auto summaryPath = sessEntry.path() / L"summary.json";
                    if (!detail::fs::exists(summaryPath, ec)) continue;
                    RawSession r{};
                    r.encodedDir = encodedDir;
                    r.id = sessEntry.path().filename().wstring();
                    r.summaryPath = summaryPath.wstring();
                    r.mtime = detail::fs::last_write_time(summaryPath, ec);
                    raw.push_back(std::move(r));
                }
            }

            std::vector<std::optional<AgentSessionInfo>> results(raw.size());
            std::vector<size_t> idx(raw.size());
            std::iota(idx.begin(), idx.end(), size_t{ 0 });

            std::for_each(std::execution::par, idx.begin(), idx.end(), [&](size_t i) {
                try
                {
                    const auto& r = raw[i];
                    const std::string json = detail::ReadSmallFileBytes(r.summaryPath);
                    if (json.empty()) return;

                    std::string id = detail::ExtractJsonString(json, "id");
                    std::string cwd = detail::ExtractJsonString(json, "cwd");
                    std::string title = detail::ExtractJsonString(json, "generated_title");
                    if (title.empty()) title = detail::ExtractJsonString(json, "session_summary");
                    std::string model = detail::ExtractJsonString(json, "current_model_id");
                    if (model.empty()) model = detail::ExtractJsonString(json, "model");
                    std::string branch = detail::ExtractJsonString(json, "head_branch");
                    const int64_t numMessages = detail::ExtractJsonInt(json, "num_messages", 0);
                    const int64_t numChatMessages = detail::ExtractJsonInt(json, "num_chat_messages", 0);
                    std::string srcWs = detail::ExtractJsonString(json, "source_workspace_dir");
                    std::string updated = detail::ExtractJsonString(json, "last_active_at");
                    if (updated.empty()) updated = detail::ExtractJsonString(json, "updated_at");

                    if (numMessages == 0 && numChatMessages == 0 && title.empty())
                    {
                        return;
                    }

                    AgentSessionInfo info{};
                    info.agent = AgentKind::Grok;
                    info.agentLabel = L"Grok";
                    info.agentShort = L"grok";
                    info.id = id.empty() ? r.id : detail::Utf8ToWide(id);
                    info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(title));
                    if (info.title.empty())
                    {
                        info.title = L"Grok " + info.id.substr(0, (std::min)(size_t{ 8 }, info.id.size()));
                    }
                    if (!cwd.empty())
                    {
                        info.workingDir = detail::Utf8ToWide(cwd);
                    }
                    else
                    {
                        info.workingDir = detail::Utf8ToWide(detail::UrlDecode(detail::WideToUtf8(r.encodedDir)));
                    }
                    if (!srcWs.empty())
                    {
                        info.sourceWorkspaceDir = detail::Utf8ToWide(srcWs);
                    }
                    info.resumeCommand = L"grok --resume " + info.id;
                    info.yoloFlag = L"--always-approve";
                    info.model = detail::Utf8ToWide(model);
                    info.gitBranch = detail::Utf8ToWide(branch);
                    info.sortEpochSeconds = detail::ParseIso8601Utc(updated);
                    if (info.sortEpochSeconds <= 0)
                    {
                        info.sortEpochSeconds = detail::FileTimeTypeToEpoch(r.mtime);
                    }
                    detail::PopulateDisplayFields(info);
                    results[i] = std::move(info);
                }
                catch (...) {}
            });

            for (auto& res : results)
            {
                if (res) out.push_back(std::move(*res));
            }
            std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
                return a.sortEpochSeconds > b.sortEpochSeconds;
            });
            if (out.size() > 100) out.resize(100);
        }
        catch (...) {}
        return out;
    }

    inline std::vector<AgentSessionInfo> EnumerateAntigravity()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            std::wstring agyModel;
            {
                const auto settingsPath = (detail::fs::path(userProfile) / L".gemini" / L"antigravity-cli" / L"settings.json").wstring();
                std::error_code sec;
                if (detail::fs::exists(settingsPath, sec))
                {
                    const std::string sJson = detail::ReadSmallFileBytes(settingsPath, 32768);
                    agyModel = detail::Utf8ToWide(detail::ExtractJsonString(sJson, "model"));
                }
            }

            const auto dbPath = (detail::fs::path(userProfile) / L".gemini" / L"antigravity-cli" / L"conversation_summaries.db").wstring();
            std::error_code ec;
            if (!detail::fs::exists(dbPath, ec)) return out;

            const auto& sql = detail::SqliteApi::Get();
            auto* db = sql.OpenReadOnly(dbPath);
            if (!db) return out;

            const char* queryWithState =
                "SELECT conversation_id, title, workspace_uris, last_modified_time, "
                "       COALESCE(has_waiting_steps, 0), COALESCE(not_fully_idle, 0) "
                "FROM conversation_summaries "
                "WHERE non_top_level = 0 "
                "  AND (parent_conversation_id IS NULL OR parent_conversation_id = '') "
                "  AND killed = 0 "
                "  AND (title != '' OR step_count > 0) "
                "ORDER BY last_modified_time DESC "
                "LIMIT 100;";
            const char* queryFallback =
                "SELECT conversation_id, title, workspace_uris, last_modified_time "
                "FROM conversation_summaries "
                "WHERE non_top_level = 0 "
                "  AND (parent_conversation_id IS NULL OR parent_conversation_id = '') "
                "  AND killed = 0 "
                "  AND (title != '' OR step_count > 0) "
                "ORDER BY last_modified_time DESC "
                "LIMIT 100;";

            detail::SqliteApi::sqlite3_stmt* stmt = nullptr;
            bool hasStateCols = true;
            if (sql.prepare_v2(db, queryWithState, -1, &stmt, nullptr) != detail::SqliteApi::SQLITE_OK || !stmt)
            {
                hasStateCols = false;
                stmt = nullptr;
                sql.prepare_v2(db, queryFallback, -1, &stmt, nullptr);
            }
            if (stmt)
            {
                while (sql.step(stmt) == detail::SqliteApi::SQLITE_ROW)
                {
                    const std::string id = sql.ColumnString(stmt, 0);
                    if (id.empty()) continue;
                    const std::string title = sql.ColumnString(stmt, 1);
                    const std::string uris = sql.ColumnString(stmt, 2);
                    const std::string lastMod = sql.ColumnString(stmt, 3);

                    AgentSessionInfo info{};
                    info.agent = AgentKind::Antigravity;
                    info.agentLabel = L"Antigravity";
                    info.agentShort = L"agy";
                    info.id = detail::Utf8ToWide(id);
                    info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(title));
                    if (info.title.empty())
                    {
                        info.title = L"AGY " + info.id.substr(0, (std::min)(size_t{ 8 }, info.id.size()));
                    }

                    // Parse first file:/// URI from JSON array string ["file:///C:/..."]
                    if (const auto fpos = uris.find("file:///"); fpos != std::string::npos)
                    {
                        const auto endQ = uris.find('"', fpos);
                        const std::string_view uriView(uris.data() + fpos,
                            (endQ != std::string::npos ? endQ : uris.size()) - fpos);
                        info.workingDir = detail::FileUriToPath(uriView);
                    }

                    if (hasStateCols)
                    {
                        const int64_t waiting = sql.column_int64(stmt, 4);
                        const int64_t notIdle = sql.column_int64(stmt, 5);
                        info.turnState = (waiting != 0)
                            ? AgentTurnState::WaitingOnUser
                            : ((notIdle != 0) ? AgentTurnState::Working : AgentTurnState::Completed);
                    }

                    info.resumeCommand = L"agy --resume " + info.id;
                    info.yoloFlag = L"--dangerously-skip-permissions";
                    info.model = agyModel;
                    info.sortEpochSeconds = detail::ParseIso8601Utc(lastMod);
                    detail::PopulateDisplayFields(info);
                    out.push_back(std::move(info));
                }
                sql.finalize(stmt);
            }
            sql.close(db);
        }
        catch (...) {}
        return out;
    }

    inline std::vector<AgentSessionInfo> EnumerateOpenCode()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            const auto dbPath = (detail::fs::path(userProfile) / L".local" / L"share" / L"opencode" / L"opencode.db").wstring();
            std::error_code ec;
            if (!detail::fs::exists(dbPath, ec)) return out;

            const auto& sql = detail::SqliteApi::Get();
            auto* db = sql.OpenReadOnly(dbPath);
            if (!db) return out;

            const char* queryWithState =
                "SELECT id, title, directory, time_updated, COALESCE(model, ''), "
                "       COALESCE(time_busy, 0), COALESCE(time_idle, 0), COALESCE(doorbell, 0) "
                "FROM session_v2 "
                "WHERE (parent_id IS NULL OR parent_id = '') "
                "  AND time_archived IS NULL "
                "ORDER BY time_updated DESC "
                "LIMIT 100;";
            const char* queryFallback =
                "SELECT id, title, directory, time_updated, COALESCE(model, '') "
                "FROM session_v2 "
                "WHERE (parent_id IS NULL OR parent_id = '') "
                "  AND time_archived IS NULL "
                "ORDER BY time_updated DESC "
                "LIMIT 100;";

            detail::SqliteApi::sqlite3_stmt* stmt = nullptr;
            bool hasStateCols = true;
            if (sql.prepare_v2(db, queryWithState, -1, &stmt, nullptr) != detail::SqliteApi::SQLITE_OK || !stmt)
            {
                hasStateCols = false;
                stmt = nullptr;
                sql.prepare_v2(db, queryFallback, -1, &stmt, nullptr);
            }
            if (stmt)
            {
                while (sql.step(stmt) == detail::SqliteApi::SQLITE_ROW)
                {
                    const std::string id = sql.ColumnString(stmt, 0);
                    if (id.empty()) continue;
                    const std::string title = sql.ColumnString(stmt, 1);
                    const std::string dir = sql.ColumnString(stmt, 2);
                    const int64_t timeUpdatedMs = sql.column_int64(stmt, 3);
                    std::string model = sql.ColumnString(stmt, 4);
                    if (!model.empty() && model.front() == '{')
                    {
                        const std::string parsedId = detail::ExtractJsonString(model, "id");
                        if (!parsedId.empty())
                        {
                            model = parsedId;
                        }
                    }

                    AgentSessionInfo info{};
                    info.agent = AgentKind::OpenCode;
                    info.agentLabel = L"OpenCode";
                    info.agentShort = L"opencode";
                    info.id = detail::Utf8ToWide(id);
                    info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(title));
                    if (info.title.empty())
                    {
                        info.title = L"OpenCode " + info.id.substr(0, (std::min)(size_t{ 10 }, info.id.size()));
                    }
                    info.workingDir = detail::Utf8ToWide(dir);
                    if (hasStateCols)
                    {
                        const int64_t timeBusy = sql.column_int64(stmt, 5);
                        const int64_t timeIdle = sql.column_int64(stmt, 6);
                        const int64_t doorbell = sql.column_int64(stmt, 7);
                        info.turnState = (doorbell != 0)
                            ? AgentTurnState::WaitingOnUser
                            : ((timeBusy > timeIdle) ? AgentTurnState::Working : AgentTurnState::Completed);
                    }
                    info.resumeCommand = L"opencode.cmd -s " + info.id;
                    info.yoloFlag = L"--auto";
                    info.model = detail::Utf8ToWide(model);
                    info.sortEpochSeconds = timeUpdatedMs > 0 ? (timeUpdatedMs / 1000) : 0;
                    detail::PopulateDisplayFields(info);
                    out.push_back(std::move(info));
                }
                sql.finalize(stmt);
            }
            sql.close(db);
        }
        catch (...) {}
        return out;
    }

    inline std::vector<AgentSessionInfo> EnumerateCodex()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            const auto dbPath = (detail::fs::path(userProfile) / L".codex" / L"state_5.sqlite").wstring();
            std::error_code ec;
            if (!detail::fs::exists(dbPath, ec)) return out;

            const auto& sql = detail::SqliteApi::Get();
            auto* db = sql.OpenReadOnly(dbPath);
            if (!db) return out;

            const char* query =
                "SELECT id, "
                "       COALESCE(NULLIF(name, ''), NULLIF(title, ''), first_user_message, ''), "
                "       cwd, "
                "       updated_at, "
                "       COALESCE(model, ''), "
                "       COALESCE(git_branch, '') "
                "FROM threads "
                "WHERE archived = 0 "
                "  AND id NOT IN (SELECT child_thread_id FROM thread_spawn_edges) "
                "ORDER BY updated_at DESC "
                "LIMIT 100;";

            detail::SqliteApi::sqlite3_stmt* stmt = nullptr;
            if (sql.prepare_v2(db, query, -1, &stmt, nullptr) == detail::SqliteApi::SQLITE_OK && stmt)
            {
                while (sql.step(stmt) == detail::SqliteApi::SQLITE_ROW)
                {
                    const std::string id = sql.ColumnString(stmt, 0);
                    if (id.empty()) continue;
                    const std::string title = sql.ColumnString(stmt, 1);
                    const std::string cwd = sql.ColumnString(stmt, 2);
                    const int64_t updatedAt = sql.column_int64(stmt, 3);
                    std::string model = sql.ColumnString(stmt, 4);
                    if (!model.empty() && model.front() == '{')
                    {
                        const std::string parsedId = detail::ExtractJsonString(model, "id");
                        if (!parsedId.empty())
                        {
                            model = parsedId;
                        }
                    }
                    const std::string branch = sql.ColumnString(stmt, 5);

                    AgentSessionInfo info{};
                    info.agent = AgentKind::Codex;
                    info.agentLabel = L"Codex";
                    info.agentShort = L"codex";
                    info.id = detail::Utf8ToWide(id);
                    info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(title));
                    if (info.title.empty())
                    {
                        info.title = L"Codex " + info.id.substr(0, (std::min)(size_t{ 8 }, info.id.size()));
                    }
                    info.workingDir = detail::Utf8ToWide(cwd);
                    info.resumeCommand = L"codex.cmd resume " + info.id;
                    info.yoloFlag = L"--dangerously-bypass-approvals-and-sandbox";
                    info.model = detail::Utf8ToWide(model);
                    info.gitBranch = detail::Utf8ToWide(branch);
                    info.sortEpochSeconds = updatedAt;
                    detail::PopulateDisplayFields(info);
                    out.push_back(std::move(info));
                }
                sql.finalize(stmt);
            }
            sql.close(db);
        }
        catch (...) {}
        return out;
    }

    inline std::vector<AgentSessionInfo> EnumerateCopilot()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            const detail::fs::path sessionDir = detail::fs::path(userProfile) / L".copilot" / L"session-state";
            std::error_code ec;
            if (!detail::fs::exists(sessionDir, ec)) return out;

            struct RawDir
            {
                std::wstring id;
                std::wstring wsPath;
                std::wstring planPath;
                detail::fs::file_time_type mtime{};
            };

            std::vector<RawDir> raw;
            raw.reserve(512);
            for (const auto& entry : detail::fs::directory_iterator(sessionDir, ec))
            {
                if (!entry.is_directory(ec)) continue;
                RawDir r{};
                r.id = entry.path().filename().wstring();
                r.wsPath = (entry.path() / L"workspace.yaml").wstring();
                r.planPath = (entry.path() / L"plan.md").wstring();
                r.mtime = entry.last_write_time(ec);
                raw.push_back(std::move(r));
            }

            std::vector<std::optional<AgentSessionInfo>> results(raw.size());
            std::vector<size_t> idx(raw.size());
            std::iota(idx.begin(), idx.end(), size_t{ 0 });

            std::for_each(std::execution::par, idx.begin(), idx.end(), [&](size_t i) {
                try
                {
                    const RawDir& r = raw[i];
                    const std::string content = detail::ReadSmallFileBytes(r.wsPath);
                    if (content.empty()) return;

                    std::string clientName, sessionName, repository, cwd, updatedAt, branch, model;
                    int summaryCount = 0;
                    bool hasMissionControl = false;

                    size_t pos = 0;
                    while (pos < content.size())
                    {
                        size_t eol = content.find('\n', pos);
                        if (eol == std::string::npos) eol = content.size();
                        std::string_view line(content.data() + pos, eol - pos);
                        pos = eol + 1;
                        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

                        auto scalarAfterColon = [&line]() -> std::string {
                            const size_t c = line.find(':');
                            if (c == std::string_view::npos) return {};
                            const size_t s = line.find_first_not_of(" \t", c + 1);
                            if (s == std::string_view::npos) return {};
                            return std::string(line.substr(s));
                        };

                        if (line.rfind("client_name:", 0) == 0) clientName = scalarAfterColon();
                        else if (line.rfind("name:", 0) == 0) sessionName = scalarAfterColon();
                        else if (line.rfind("repository:", 0) == 0) repository = scalarAfterColon();
                        else if (line.rfind("cwd:", 0) == 0) cwd = scalarAfterColon();
                        else if (line.rfind("updated_at:", 0) == 0) updatedAt = scalarAfterColon();
                        else if (line.rfind("branch:", 0) == 0 || line.rfind("git_branch:", 0) == 0) branch = scalarAfterColon();
                        else if (line.rfind("model:", 0) == 0) model = scalarAfterColon();
                        else if (line.rfind("mc_session_id:", 0) == 0)
                        {
                            if (!scalarAfterColon().empty()) hasMissionControl = true;
                        }
                        else if (line.rfind("summary_count:", 0) == 0)
                        {
                            try { summaryCount = std::stoi(scalarAfterColon()); } catch (...) {}
                        }
                    }

                    if (clientName != "github/cli") return;
                    if (!hasMissionControl && summaryCount == 0) return;
                    if (sessionName.empty() && summaryCount < 2) return;

                    if (sessionName.find("scheduled") != std::string::npos ||
                        sessionName.find("HEARTBEAT") != std::string::npos ||
                        sessionName.find("heartbeat") != std::string::npos ||
                        sessionName.find("Apply context_board") != std::string::npos ||
                        sessionName.rfind("run the", 0) == 0 ||
                        sessionName.rfind("Run the", 0) == 0 ||
                        sessionName.find("run the update") != std::string::npos ||
                        sessionName.rfind("Trigger ", 0) == 0 ||
                        sessionName.size() > 200)
                    {
                        return;
                    }

                    AgentSessionInfo info{};
                    info.agent = AgentKind::Copilot;
                    info.agentLabel = L"Copilot";
                    info.agentShort = L"copilot";
                    info.id = r.id;

                    if (!sessionName.empty() && sessionName != "|-")
                    {
                        info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(sessionName));
                    }
                    else
                    {
                        const std::string plan = detail::ReadSmallFileBytes(r.planPath, 4096);
                        if (!plan.empty())
                        {
                            const size_t eol = plan.find('\n');
                            const std::string firstLine = plan.substr(0, eol == std::string::npos ? plan.size() : eol);
                            const size_t start = firstLine.find_first_not_of("# \t\r");
                            if (start != std::string::npos)
                            {
                                const size_t end = firstLine.find_last_not_of("\r");
                                info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(
                                    firstLine.substr(start, end == std::string::npos ? std::string::npos : end - start + 1)));
                            }
                        }
                    }
                    if (info.title.empty())
                    {
                        info.title = L"Copilot " + r.id.substr(0, (std::min)(size_t{ 8 }, r.id.size()));
                    }

                    if (model.empty())
                    {
                        const std::wstring eventsPath = (detail::fs::path(r.wsPath).parent_path() / L"events.jsonl").wstring();
                        std::error_code eec;
                        if (detail::fs::exists(eventsPath, eec))
                        {
                            const std::string evHead = detail::ReadSmallFileBytes(eventsPath, 4096);
                            model = detail::ExtractJsonString(evHead, "selectedModel");
                            if (model.empty())
                            {
                                model = detail::ExtractJsonString(evHead, "model");
                            }
                            // Also check tail for mid-session model switches
                            HANDLE hEv = CreateFileW(eventsPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                     nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                            if (hEv != INVALID_HANDLE_VALUE)
                            {
                                LARGE_INTEGER sz{};
                                if (GetFileSizeEx(hEv, &sz) && sz.QuadPart > 4096)
                                {
                                    LARGE_INTEGER off{};
                                    off.QuadPart = (std::max)(LONGLONG{ 0 }, sz.QuadPart - 8192);
                                    SetFilePointerEx(hEv, off, nullptr, FILE_BEGIN);
                                    std::string evTail(8192, '\0');
                                    DWORD rd = 0;
                                    if (ReadFile(hEv, evTail.data(), static_cast<DWORD>(evTail.size()), &rd, nullptr) && rd > 0)
                                    {
                                        evTail.resize(rd);
                                        const auto lastSel = evTail.rfind("\"selectedModel\"");
                                        if (lastSel != std::string::npos)
                                        {
                                            const std::string tailModel = detail::ExtractJsonString(std::string_view{ evTail }.substr(lastSel), "selectedModel");
                                            if (!tailModel.empty())
                                            {
                                                model = tailModel;
                                            }
                                        }
                                    }
                                }
                                CloseHandle(hEv);
                            }
                        }
                    }

                    info.workingDir = detail::Utf8ToWide(cwd);
                    info.resumeCommand = L"copilot --resume=" + r.id;
                    info.yoloFlag = L"--yolo";
                    info.model = detail::Utf8ToWide(model);
                    info.gitBranch = detail::Utf8ToWide(branch);
                    info.sortEpochSeconds = detail::ParseIso8601Utc(updatedAt);
                    if (info.sortEpochSeconds <= 0)
                    {
                        info.sortEpochSeconds = detail::FileTimeTypeToEpoch(r.mtime);
                    }
                    detail::PopulateDisplayFields(info);
                    if (info.repoOrFolder.empty() && !repository.empty())
                    {
                        info.repoOrFolder = detail::Utf8ToWide(repository);
                    }
                    results[i] = std::move(info);
                }
                catch (...) {}
            });

            for (auto& res : results)
            {
                if (res) out.push_back(std::move(*res));
            }
            std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
                return a.sortEpochSeconds > b.sortEpochSeconds;
            });
            if (out.size() > 100) out.resize(100);
        }
        catch (...) {}
        return out;
    }

    inline std::wstring ResolveClaudeExecutable()
    {
        wchar_t pathBuf[MAX_PATH] = {};
        if (SearchPathW(nullptr, L"claude.exe", nullptr, ARRAYSIZE(pathBuf), pathBuf, nullptr) > 0)
        {
            return L"claude";
        }
        if (SearchPathW(nullptr, L"claude.cmd", nullptr, ARRAYSIZE(pathBuf), pathBuf, nullptr) > 0)
        {
            return L"claude.cmd";
        }
        return L"claude";
    }

    inline std::vector<AgentSessionInfo> EnumerateClaude()
    {
        std::vector<AgentSessionInfo> out;
        try
        {
            const auto userProfile = detail::GetUserProfile();
            if (userProfile.empty()) return out;

            std::wstring defaultModel;
            {
                const auto settingsPath = (detail::fs::path(userProfile) / L".claude" / L"settings.json").wstring();
                std::error_code sec;
                if (detail::fs::exists(settingsPath, sec))
                {
                    const std::string sJson = detail::ReadSmallFileBytes(settingsPath, 32768);
                    defaultModel = detail::Utf8ToWide(detail::ExtractJsonString(sJson, "model"));
                }
            }

            const detail::fs::path projDir = detail::fs::path(userProfile) / L".claude" / L"projects";
            std::error_code ec;
            if (!detail::fs::exists(projDir, ec)) return out;

            struct RawFile
            {
                std::wstring id;
                std::wstring path;
                detail::fs::file_time_type mtime{};
            };
            std::vector<RawFile> files;
            for (const auto& entry : detail::fs::recursive_directory_iterator(projDir, ec))
            {
                if (ec || !entry.is_regular_file(ec)) continue;
                if (detail::ToLowerW(entry.path().extension().wstring()) != L".jsonl") continue;
                const std::wstring stem = entry.path().stem().wstring();
                if (stem.rfind(L"agent-", 0) == 0) continue;
                files.push_back(RawFile{ stem, entry.path().wstring(), entry.last_write_time(ec) });
            }

            std::vector<std::optional<AgentSessionInfo>> results(files.size());
            std::vector<size_t> idx(files.size());
            std::iota(idx.begin(), idx.end(), size_t{ 0 });
            const std::wstring claudeExe = ResolveClaudeExecutable();

            std::for_each(std::execution::par, idx.begin(), idx.end(), [&](size_t i) {
                try
                {
                    const RawFile& rf = files[i];
                    const std::string head = detail::ReadSmallFileBytes(rf.path, 8192);
                    if (head.empty()) return;

                    std::string tail;
                    HANDLE h = CreateFileW(rf.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (h != INVALID_HANDLE_VALUE)
                    {
                        LARGE_INTEGER sz{};
                        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 8192)
                        {
                            LARGE_INTEGER off{};
                            off.QuadPart = (std::max)(LONGLONG{ 0 }, sz.QuadPart - 8192);
                            SetFilePointerEx(h, off, nullptr, FILE_BEGIN);
                            tail.resize(8192, '\0');
                            DWORD rd = 0;
                            if (ReadFile(h, tail.data(), static_cast<DWORD>(tail.size()), &rd, nullptr) && rd > 0)
                            {
                                tail.resize(rd);
                            }
                            else
                            {
                                tail.clear();
                            }
                        }
                        CloseHandle(h);
                    }

                    std::string sid = detail::ExtractJsonString(head, "sessionId");
                    std::string cwd = detail::ExtractJsonString(head, "cwd");
                    std::string branch = detail::ExtractJsonString(head, "gitBranch");
                    std::string title = detail::ExtractJsonString(tail.empty() ? head : tail, "customTitle");
                    if (title.empty()) title = detail::ExtractJsonString(tail.empty() ? head : tail, "summary");
                    if (title.empty()) title = detail::ExtractJsonString(head, "slug");
                    if (title.empty()) title = detail::ExtractJsonString(head, "content");

                    std::string model;
                    const std::string& mSrc = tail.empty() ? head : tail;
                    const auto lastModelPos = mSrc.rfind("\"model\"");
                    if (lastModelPos != std::string::npos)
                    {
                        model = detail::ExtractJsonString(std::string_view{ mSrc }.substr(lastModelPos), "model");
                    }
                    if (model.empty())
                    {
                        model = detail::ExtractJsonString(head, "model");
                    }

                    AgentSessionInfo info{};
                    info.agent = AgentKind::Claude;
                    info.agentLabel = L"Claude";
                    info.agentShort = L"claude";
                    info.id = sid.empty() ? rf.id : detail::Utf8ToWide(sid);
                    info.title = detail::FirstLineTrimmed(detail::Utf8ToWide(title));
                    if (info.title.empty())
                    {
                        info.title = L"Claude " + info.id.substr(0, (std::min)(size_t{ 8 }, info.id.size()));
                    }
                    info.workingDir = detail::Utf8ToWide(cwd);
                    info.gitBranch = detail::Utf8ToWide(branch);
                    info.model = model.empty() ? defaultModel : detail::Utf8ToWide(model);
                    info.resumeCommand = claudeExe + L" --resume " + info.id;
                    info.yoloFlag = L"--dangerously-skip-permissions";
                    info.sortEpochSeconds = detail::FileTimeTypeToEpoch(rf.mtime);
                    detail::PopulateDisplayFields(info);
                    results[i] = std::move(info);
                }
                catch (...) {}
            });

            for (auto& res : results)
            {
                if (res) out.push_back(std::move(*res));
            }
            std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
                return a.sortEpochSeconds > b.sortEpochSeconds;
            });
            if (out.size() > 100) out.resize(100);
        }
        catch (...) {}
        return out;
    }

    inline std::vector<AgentSessionInfo> EnumerateAll()
    {
        auto grokFuture = std::async(std::launch::async, []() { return EnumerateGrok(); });
        auto agyFuture = std::async(std::launch::async, []() { return EnumerateAntigravity(); });
        auto ocFuture = std::async(std::launch::async, []() { return EnumerateOpenCode(); });
        auto codexFuture = std::async(std::launch::async, []() { return EnumerateCodex(); });
        auto claudeFuture = std::async(std::launch::async, []() { return EnumerateClaude(); });
        auto copilot = EnumerateCopilot();

        auto grok = grokFuture.get();
        auto agy = agyFuture.get();
        auto oc = ocFuture.get();
        auto codex = codexFuture.get();
        auto claude = claudeFuture.get();

        std::vector<AgentSessionInfo> all;
        all.reserve(grok.size() + agy.size() + oc.size() + codex.size() + claude.size() + copilot.size());
        all.insert(all.end(), std::make_move_iterator(grok.begin()), std::make_move_iterator(grok.end()));
        all.insert(all.end(), std::make_move_iterator(agy.begin()), std::make_move_iterator(agy.end()));
        all.insert(all.end(), std::make_move_iterator(oc.begin()), std::make_move_iterator(oc.end()));
        all.insert(all.end(), std::make_move_iterator(codex.begin()), std::make_move_iterator(codex.end()));
        all.insert(all.end(), std::make_move_iterator(claude.begin()), std::make_move_iterator(claude.end()));
        all.insert(all.end(), std::make_move_iterator(copilot.begin()), std::make_move_iterator(copilot.end()));

        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
            return a.sortEpochSeconds > b.sortEpochSeconds;
        });
        return all;
    }

    inline std::vector<RepoInfo> EnumerateSourceGitRepos(const std::wstring& rootDir = L"C:\\source")
    {
        std::vector<RepoInfo> repos;
        try
        {
            const detail::fs::path root(rootDir);
            std::error_code ec;
            if (!detail::fs::exists(root, ec))
            {
                return repos;
            }
            for (const auto& entry : detail::fs::directory_iterator(root, ec))
            {
                if (!entry.is_directory(ec))
                {
                    continue;
                }
                std::error_code innerEc;
                if (!detail::fs::exists(entry.path() / L".git", innerEc))
                {
                    continue;
                }
                RepoInfo info{};
                info.name = entry.path().filename().wstring();
                info.fullPath = detail::CleanPath(entry.path().wstring());
                info.hasAgentsMd = detail::fs::exists(entry.path() / L"AGENTS.md", innerEc);
                repos.push_back(std::move(info));
            }
            std::sort(repos.begin(), repos.end(), [](const RepoInfo& a, const RepoInfo& b) {
                return detail::ToLowerW(a.name) < detail::ToLowerW(b.name);
            });
        }
        catch (...) {}
        return repos;
    }

    struct CapturedGitHubRef
    {
        bool isPr{ false };
        int number{ 0 };
        std::wstring repoSlug;
        bool isExplicitRepo{ false };

        std::wstring Url() const
        {
            const std::wstring repo = repoSlug.empty() ? L"WillEastbury/SmoofOS" : repoSlug;
            return L"https://github.com/" + repo + (isPr ? L"/pull/" : L"/issues/") + std::to_wstring(number);
        }
    };

    inline std::wstring StripAnsiEscapes(std::wstring_view input)
    {
        std::wstring out;
        out.reserve(input.size());
        size_t i = 0;
        while (i < input.size())
        {
            const wchar_t ch = input[i];
            if (ch == L'\x1B' && i + 1 < input.size())
            {
                const wchar_t next = input[i + 1];
                if (next == L'[')
                {
                    i += 2;
                    while (i < input.size() && !(input[i] >= L'@' && input[i] <= L'~'))
                    {
                        ++i;
                    }
                    if (i < input.size()) ++i;
                    continue;
                }
                if (next == L']')
                {
                    i += 2;
                    while (i < input.size())
                    {
                        if (input[i] == L'\x07')
                        {
                            ++i;
                            break;
                        }
                        if (input[i] == L'\x1B' && i + 1 < input.size() && input[i + 1] == L'\\')
                        {
                            i += 2;
                            break;
                        }
                        ++i;
                    }
                    continue;
                }
                i += 2;
                continue;
            }
            out.push_back(ch);
            ++i;
        }
        return out;
    }

    inline std::vector<CapturedGitHubRef> ExtractGitHubRefsFromText(std::wstring_view rawText, std::wstring_view defaultRepoSlug = L"WillEastbury/SmoofOS")
    {
        std::vector<CapturedGitHubRef> refs;
        const std::wstring text = StripAnsiEscapes(rawText);
        const std::wstring low = detail::ToLowerW(text);
        const std::wstring defRepo = defaultRepoSlug.empty() ? L"WillEastbury/SmoofOS" : std::wstring{ defaultRepoSlug };

        auto addRef = [&](bool isPr, int number, std::wstring_view repo, bool isExplicitRepo) {
            if (number <= 0 || number > 999999)
            {
                return;
            }
            const std::wstring slug = repo.empty() ? defRepo : std::wstring{ repo };
            for (auto& existing : refs)
            {
                if (existing.number == number)
                {
                    if (isPr) existing.isPr = true;
                    if (isExplicitRepo && !repo.empty())
                    {
                        existing.repoSlug = slug;
                        existing.isExplicitRepo = true;
                    }
                    return;
                }
            }
            refs.push_back(CapturedGitHubRef{ isPr, number, slug, isExplicitRepo && !repo.empty() });
        };

        auto isDigitW = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
        auto parseNumberAt = [&](size_t pos, size_t* outEnd = nullptr) -> int {
            if (pos >= low.size() || !isDigitW(low[pos])) return -1;
            size_t end = pos;
            int val = 0;
            while (end < low.size() && isDigitW(low[end]))
            {
                if (val > 99999) return -1;
                val = val * 10 + (low[end] - L'0');
                ++end;
            }
            if (end < low.size() && std::iswalnum(low[end])) return -1;
            if (outEnd) *outEnd = end;
            return val;
        };

        // 1. Full URLs: github.com/<owner>/<repo>/(pull|issues)/<N>
        size_t pos = 0;
        while ((pos = low.find(L"github.com/", pos)) != std::wstring::npos)
        {
            const size_t ownerStart = pos + 11;
            const size_t s1 = low.find(L'/', ownerStart);
            if (s1 == std::wstring::npos || s1 == ownerStart) { pos += 11; continue; }
            const size_t s2 = low.find(L'/', s1 + 1);
            if (s2 == std::wstring::npos || s2 == s1 + 1) { pos += 11; continue; }
            const size_t s3 = low.find(L'/', s2 + 1);
            if (s3 == std::wstring::npos) { pos += 11; continue; }
            const std::wstring_view kind = std::wstring_view{ low }.substr(s2 + 1, s3 - (s2 + 1));
            if (kind == L"pull" || kind == L"issues")
            {
                const int num = parseNumberAt(s3 + 1);
                if (num > 0)
                {
                    const std::wstring_view slug = std::wstring_view{ text }.substr(ownerStart, s2 - ownerStart);
                    addRef(kind == L"pull", num, slug, true);
                }
            }
            pos = s3 + 1;
        }

        auto scanPrefix = [&](std::wstring_view prefix, bool isPr, bool allowDashOrUnderscore) {
            size_t p = 0;
            while ((p = low.find(prefix, p)) != std::wstring::npos)
            {
                const bool boundaryBefore = (p == 0 || !std::iswalnum(low[p - 1]));
                size_t next = p + prefix.size();
                if (boundaryBefore)
                {
                    if (next < low.size() && (low[next] == L' ' || (allowDashOrUnderscore && (low[next] == L'-' || low[next] == L'_'))))
                    {
                        ++next;
                    }
                    if (next < low.size() && low[next] == L'#')
                    {
                        ++next;
                    }
                    const int num = parseNumberAt(next);
                    if (num > 0)
                    {
                        addRef(isPr, num, defRepo, false);
                    }
                }
                p += prefix.size();
            }
        };

        // 2. Explicit PR references
        scanPrefix(L"pull request", true, false);
        scanPrefix(L"pull/", true, false);
        scanPrefix(L"pr", true, true);

        // 3. Explicit Issue references
        scanPrefix(L"issues/", false, false);
        scanPrefix(L"issue", false, true);
        scanPrefix(L"fixes", false, false);
        scanPrefix(L"closes", false, false);
        scanPrefix(L"resolves", false, false);
        scanPrefix(L"refs", false, false);

        return refs;
    }

    inline bool LooksLikeWaitingPrompt(std::wstring_view rawText)
    {
        if (rawText.empty())
        {
            return false;
        }
        std::wstring clean = StripAnsiEscapes(rawText);
        // Trim trailing whitespace/newlines
        while (!clean.empty() && std::iswspace(clean.back()))
        {
            clean.pop_back();
        }
        if (clean.empty())
        {
            return false;
        }
        constexpr size_t kWindow = 240;
        if (clean.size() > kWindow)
        {
            clean = clean.substr(clean.size() - kWindow);
        }
        const std::wstring low = detail::ToLowerW(clean);
        static constexpr std::wstring_view kMarkers[] = {
            L"[y/n]",
            L"(y/n)",
            L"[y/n/a]",
            L"(y/n/a)",
            L"y/n?",
            L"allow once",
            L"allow always",
            L"approve",
            L"permission",
            L"confirm",
            L"press enter",
            L"waiting for",
            L"select an option",
            L"choose an option",
            L"do you want to",
            L"would you like to",
            L"proceed?",
            L"continue?",
        };
        for (const auto marker : kMarkers)
        {
            if (low.find(marker) != std::wstring::npos)
            {
                return true;
            }
        }
        return false;
    }

    struct GitCheckoutInfo
    {
        std::wstring branch;
        std::wstring worktreeName;
        std::wstring repoSlug;
        bool isWorktree{ false };
    };

    inline GitCheckoutInfo ReadGitCheckoutInfo(std::wstring_view folderPath)
    {
        GitCheckoutInfo info{};
        try
        {
            std::wstring cleaned = detail::CleanPath(folderPath);
            if (cleaned.empty())
            {
                return info;
            }
            std::error_code ec;
            detail::fs::path dir(cleaned);
            if (!detail::fs::exists(dir, ec))
            {
                return info;
            }
            if (!detail::fs::is_directory(dir, ec))
            {
                dir = dir.parent_path();
            }

            detail::fs::path gitDir;
            for (int depth = 0; depth < 6 && !dir.empty(); ++depth)
            {
                const detail::fs::path candidate = dir / L".git";
                if (detail::fs::exists(candidate, ec))
                {
                    if (detail::fs::is_directory(candidate, ec))
                    {
                        gitDir = candidate;
                    }
                    else
                    {
                        const std::string bytes = detail::ReadSmallFileBytes(candidate.wstring(), 4096);
                        std::wstring content = detail::TrimW(detail::Utf8ToWide(bytes));
                        const auto low = detail::ToLowerW(content);
                        if (low.rfind(L"gitdir:", 0) == 0)
                        {
                            std::wstring target = detail::TrimW(content.substr(7));
                            detail::fs::path gd(target);
                            if (gd.is_relative())
                            {
                                gd = dir / gd;
                            }
                            gitDir = gd.lexically_normal();

                            const std::wstring gdStr = detail::CleanPath(gitDir.wstring());
                            const std::wstring gdLow = detail::ToLowerW(gdStr);
                            const auto wtPos = gdLow.find(L"\\worktrees\\");
                            if (wtPos != std::wstring::npos)
                            {
                                info.isWorktree = true;
                                info.worktreeName = gdStr.substr(wtPos + 11);
                                const auto nextSlash = info.worktreeName.find(L'\\');
                                if (nextSlash != std::wstring::npos)
                                {
                                    info.worktreeName = info.worktreeName.substr(0, nextSlash);
                                }
                            }
                        }
                    }
                    break;
                }
                const auto parent = dir.parent_path();
                if (parent == dir)
                {
                    break;
                }
                dir = parent;
            }

            if (gitDir.empty())
            {
                return info;
            }

            const std::wstring headPath = (gitDir / L"HEAD").wstring();
            const std::string headBytes = detail::ReadSmallFileBytes(headPath, 1024);
            std::wstring head = detail::TrimW(detail::Utf8ToWide(headBytes));
            if (head.rfind(L"ref: refs/heads/", 0) == 0)
            {
                info.branch = detail::TrimW(head.substr(16));
            }
            else if (head.rfind(L"ref: ", 0) == 0)
            {
                info.branch = detail::TrimW(head.substr(5));
            }
            else if (head.size() >= 7)
            {
                info.branch = L"@" + head.substr(0, 7);
            }

            // Resolve origin GitHub owner/repo slug (follow commondir for worktrees)
            detail::fs::path commonGitDir = gitDir;
            const detail::fs::path commonDirFile = gitDir / L"commondir";
            if (detail::fs::exists(commonDirFile, ec))
            {
                const std::wstring rel = detail::TrimW(detail::Utf8ToWide(detail::ReadSmallFileBytes(commonDirFile.wstring(), 512)));
                if (!rel.empty())
                {
                    detail::fs::path cd(rel);
                    if (cd.is_relative()) cd = gitDir / cd;
                    commonGitDir = cd.lexically_normal();
                }
            }
            const std::wstring cfgPath = (commonGitDir / L"config").wstring();
            if (detail::fs::exists(cfgPath, ec))
            {
                const std::string cfgBytes = detail::ReadSmallFileBytes(cfgPath, 16384);
                bool inOrigin = false;
                size_t p = 0;
                while (p < cfgBytes.size())
                {
                    size_t eol = cfgBytes.find('\n', p);
                    if (eol == std::string::npos) eol = cfgBytes.size();
                    std::wstring line = detail::TrimW(detail::Utf8ToWide(std::string_view{ cfgBytes }.substr(p, eol - p)));
                    p = eol + 1;
                    if (line.empty()) continue;
                    if (line.front() == L'[')
                    {
                        const auto low = detail::ToLowerW(line);
                        inOrigin = (low == L"[remote \"origin\"]");
                        continue;
                    }
                    if (!inOrigin) continue;
                    const auto low = detail::ToLowerW(line);
                    if (low.rfind(L"url", 0) == 0)
                    {
                        const auto eq = line.find(L'=');
                        if (eq == std::wstring::npos) continue;
                        std::wstring url = detail::TrimW(line.substr(eq + 1));
                        const auto urlLow = detail::ToLowerW(url);
                        std::wstring slug;
                        if (const auto ghPos = urlLow.find(L"github.com/"); ghPos != std::wstring::npos)
                        {
                            slug = url.substr(ghPos + 11);
                        }
                        else if (const auto ghColon = urlLow.find(L"github.com:"); ghColon != std::wstring::npos)
                        {
                            slug = url.substr(ghColon + 11);
                        }
                        while (!slug.empty() && (slug.back() == L'/' || slug.back() == L'\\')) slug.pop_back();
                        if (slug.size() > 4 && detail::ToLowerW(slug.substr(slug.size() - 4)) == L".git")
                        {
                            slug.resize(slug.size() - 4);
                        }
                        if (slug.find(L'/') != std::wstring::npos)
                        {
                            info.repoSlug = std::move(slug);
                        }
                        break;
                    }
                }
            }
        }
        catch (...) {}
        return info;
    }

    inline std::wstring FindWorktreeForIssue(std::wstring_view repoFolder, std::wstring_view issueLabel)
    {
        try
        {
            if (repoFolder.empty() || issueLabel.empty())
            {
                return {};
            }
            // Extract integer issue number from "#650", "650", "PR#650", etc.
            int issueNum = 0;
            bool seenDigit = false;
            for (const wchar_t ch : issueLabel)
            {
                if (ch >= L'0' && ch <= L'9')
                {
                    if (issueNum > 99999) return {};
                    issueNum = issueNum * 10 + (ch - L'0');
                    seenDigit = true;
                }
                else if (seenDigit)
                {
                    break;
                }
            }
            if (!seenDigit || issueNum <= 0)
            {
                return {};
            }

            const std::wstring cleanedRepo = detail::CleanPath(repoFolder);
            if (cleanedRepo.empty())
            {
                return {};
            }
            const auto repoGit = ReadGitCheckoutInfo(cleanedRepo);
            if (repoGit.isWorktree || repoGit.branch.empty())
            {
                return {};
            }

            std::error_code ec;
            const detail::fs::path wtRoot = detail::fs::path(cleanedRepo) / L".git" / L"worktrees";
            if (!detail::fs::exists(wtRoot, ec) || !detail::fs::is_directory(wtRoot, ec))
            {
                return {};
            }

            const std::wstring numStr = std::to_wstring(issueNum);
            auto matchesIssueNum = [&numStr](std::wstring_view text) -> bool {
                const std::wstring low = detail::ToLowerW(text);
                auto checkToken = [&](std::wstring_view needle) -> bool {
                    size_t pos = 0;
                    while ((pos = low.find(needle, pos)) != std::wstring::npos)
                    {
                        const size_t after = pos + needle.size();
                        if (after >= low.size() || !std::iswdigit(low[after]))
                        {
                            return true;
                        }
                        pos += 1;
                    }
                    return false;
                };
                return checkToken(L"issue-" + numStr) ||
                       checkToken(L"issue" + numStr) ||
                       checkToken(L"-" + numStr) ||
                       checkToken(L"/" + numStr) ||
                       checkToken(L"_" + numStr);
            };

            std::wstring bestPath;
            detail::fs::file_time_type bestTime{};
            bool hasBest = false;

            for (const auto& entry : detail::fs::directory_iterator(wtRoot, ec))
            {
                if (!entry.is_directory(ec)) continue;
                const detail::fs::path gitdirFile = entry.path() / L"gitdir";
                if (!detail::fs::exists(gitdirFile, ec)) continue;

                std::wstring gd = detail::TrimW(detail::Utf8ToWide(detail::ReadSmallFileBytes(gitdirFile.wstring(), 1024)));
                if (gd.empty()) continue;
                std::replace(gd.begin(), gd.end(), L'/', L'\\');
                if (gd.size() > 5 && detail::ToLowerW(gd.substr(gd.size() - 5)) == L"\\.git")
                {
                    gd.resize(gd.size() - 5);
                }
                gd = detail::CleanPath(gd);
                if (gd.empty() || !detail::fs::exists(gd, ec)) continue;

                std::wstring headBranch;
                const detail::fs::path headFile = entry.path() / L"HEAD";
                if (detail::fs::exists(headFile, ec))
                {
                    const std::wstring head = detail::TrimW(detail::Utf8ToWide(detail::ReadSmallFileBytes(headFile.wstring(), 512)));
                    if (head.rfind(L"ref: refs/heads/", 0) == 0)
                    {
                        headBranch = head.substr(16);
                    }
                }

                const std::wstring wtName = entry.path().filename().wstring();
                if (!matchesIssueNum(wtName) && !matchesIssueNum(gd) && !matchesIssueNum(headBranch))
                {
                    continue;
                }

                const auto mtime = detail::fs::exists(headFile, ec)
                                       ? detail::fs::last_write_time(headFile, ec)
                                       : detail::fs::last_write_time(gitdirFile, ec);
                if (!hasBest || mtime > bestTime)
                {
                    hasBest = true;
                    bestTime = mtime;
                    bestPath = gd;
                }
            }
            return bestPath;
        }
        catch (...) {}
        return {};
    }

    inline bool CreateOrReuseGitWorktree(std::wstring_view repoPath,
                                         std::wstring_view agentShort,
                                         std::wstring_view issueLabel,
                                         std::wstring& outWorktreePath,
                                         std::wstring& outError)
    {
        outWorktreePath.clear();
        outError.clear();
        try
        {
            const std::wstring repo = detail::CleanPath(repoPath);
            if (repo.empty())
            {
                outError = L"Empty repository path";
                return false;
            }
            std::error_code ec;
            if (!detail::fs::exists(repo, ec))
            {
                outError = L"Repository path does not exist: " + repo;
                return false;
            }

            // Build worktree slug from issue digits or timestamp
            std::wstring digits;
            for (const wchar_t ch : issueLabel)
            {
                if (ch >= L'0' && ch <= L'9')
                {
                    digits.push_back(ch);
                }
                else if (!digits.empty())
                {
                    break;
                }
            }
            std::wstring slug;
            if (!digits.empty())
            {
                slug = L"issue-" + digits;
            }
            else
            {
                SYSTEMTIME st{};
                GetLocalTime(&st);
                wchar_t buf[32];
                swprintf_s(buf, L"work-%04u%02u%02u-%02u%02u%02u",
                           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                slug = buf;
            }

            const detail::fs::path repoFs(repo);
            const detail::fs::path wtBase = repoFs.parent_path() / (repoFs.filename().wstring() + L"-wt");
            const detail::fs::path wtDir = wtBase / slug;

            if (detail::fs::exists(wtDir, ec))
            {
                const auto existingGit = ReadGitCheckoutInfo(wtDir.wstring());
                if (existingGit.isWorktree || !existingGit.branch.empty())
                {
                    outWorktreePath = detail::CleanPath(wtDir.wstring());
                    return true;
                }
            }

            detail::fs::create_directories(wtBase, ec);

            const std::wstring agentLower = agentShort.empty() ? L"agent" : detail::ToLowerW(agentShort);
            const std::wstring branch = agentLower + L"/" + slug;
            const std::wstring wtDirStr = detail::CleanPath(wtDir.wstring());

            auto runGit = [](std::wstring cmdLine, std::string& outText) -> DWORD {
                outText.clear();
                SECURITY_ATTRIBUTES sa{};
                sa.nLength = sizeof(sa);
                sa.bInheritHandle = TRUE;
                HANDLE hRead = nullptr, hWrite = nullptr;
                if (!CreatePipe(&hRead, &hWrite, &sa, 0))
                {
                    return 1;
                }
                SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
                si.wShowWindow = SW_HIDE;
                si.hStdOutput = hWrite;
                si.hStdError = hWrite;
                PROCESS_INFORMATION pi{};
                if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                {
                    CloseHandle(hWrite);
                    CloseHandle(hRead);
                    return 1;
                }
                CloseHandle(hWrite);
                char buf[2048];
                DWORD rd = 0;
                const uint64_t deadline = GetTickCount64() + 15000;
                while (true)
                {
                    DWORD avail = 0;
                    if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0)
                    {
                        if (ReadFile(hRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &rd, nullptr) && rd > 0)
                        {
                            if (outText.size() < 16384) outText.append(buf, rd);
                            continue;
                        }
                    }
                    if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0)
                    {
                        while (ReadFile(hRead, buf, sizeof(buf), &rd, nullptr) && rd > 0)
                        {
                            if (outText.size() < 16384) outText.append(buf, rd);
                        }
                        break;
                    }
                    if (GetTickCount64() >= deadline)
                    {
                        TerminateProcess(pi.hProcess, 1);
                        break;
                    }
                }
                DWORD exitCode = 1;
                GetExitCodeProcess(pi.hProcess, &exitCode);
                CloseHandle(hRead);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return exitCode;
            };

            std::string gitOut;
            // 1. Branch from origin/main
            DWORD rc = runGit(L"git.exe -C \"" + repo + L"\" worktree add -b \"" + branch + L"\" \"" + wtDirStr + L"\" origin/main", gitOut);
            if (rc != 0)
            {
                // 2. Existing branch
                rc = runGit(L"git.exe -C \"" + repo + L"\" worktree add \"" + wtDirStr + L"\" \"" + branch + L"\"", gitOut);
            }
            if (rc != 0)
            {
                // 3. Fallback to HEAD (repo without origin/main)
                rc = runGit(L"git.exe -C \"" + repo + L"\" worktree add -b \"" + branch + L"\" \"" + wtDirStr + L"\" HEAD", gitOut);
            }

            if (rc == 0 && detail::fs::exists(wtDir, ec))
            {
                outWorktreePath = wtDirStr;
                return true;
            }
            outError = detail::TrimW(detail::Utf8ToWide(gitOut));
            if (outError.empty()) outError = L"git worktree add failed";
            return false;
        }
        catch (...)
        {
            outError = L"Unexpected error creating git worktree";
            return false;
        }
    }

    struct GitWorktreeTarget
    {
        bool isWorktree{ false };
        std::wstring worktreeRoot;
        std::wstring mainRepoRoot;
        std::wstring worktreeName;
        std::wstring branch;
    };

    inline GitWorktreeTarget ResolveGitWorktreeTarget(std::wstring_view folderPath)
    {
        GitWorktreeTarget out{};
        try
        {
            const std::wstring cleaned = detail::CleanPath(folderPath);
            if (cleaned.empty())
            {
                return out;
            }
            std::error_code ec;
            detail::fs::path dir(cleaned);
            if (!detail::fs::exists(dir, ec))
            {
                return out;
            }
            if (!detail::fs::is_directory(dir, ec))
            {
                dir = dir.parent_path();
            }

            for (int depth = 0; depth < 6 && !dir.empty(); ++depth)
            {
                const detail::fs::path candidate = dir / L".git";
                if (detail::fs::exists(candidate, ec))
                {
                    if (detail::fs::is_directory(candidate, ec))
                    {
                        // Primary checkout — never treat as a removable linked worktree.
                        return GitWorktreeTarget{};
                    }
                    if (!detail::fs::is_regular_file(candidate, ec))
                    {
                        return GitWorktreeTarget{};
                    }

                    const std::string bytes = detail::ReadSmallFileBytes(candidate.wstring(), 4096);
                    const std::wstring content = detail::TrimW(detail::Utf8ToWide(bytes));
                    const auto low = detail::ToLowerW(content);
                    if (low.rfind(L"gitdir:", 0) != 0)
                    {
                        return GitWorktreeTarget{};
                    }

                    const std::wstring targetStr = detail::TrimW(content.substr(7));
                    detail::fs::path gitDir(targetStr);
                    if (gitDir.is_relative())
                    {
                        gitDir = dir / gitDir;
                    }
                    gitDir = gitDir.lexically_normal();

                    const std::wstring gdStr = detail::CleanPath(gitDir.wstring());
                    const std::wstring gdLow = detail::ToLowerW(gdStr);
                    const auto wtPos = gdLow.find(L"\\worktrees\\");
                    if (wtPos == std::wstring::npos)
                    {
                        return GitWorktreeTarget{};
                    }
                    std::wstring wtName = gdStr.substr(wtPos + 11);
                    const auto nextSlash = wtName.find(L'\\');
                    if (nextSlash != std::wstring::npos)
                    {
                        wtName = wtName.substr(0, nextSlash);
                    }

                    detail::fs::path commonGitDir = gitDir.parent_path().parent_path();
                    const detail::fs::path commonDirFile = gitDir / L"commondir";
                    if (detail::fs::exists(commonDirFile, ec))
                    {
                        const std::wstring rel = detail::TrimW(detail::Utf8ToWide(detail::ReadSmallFileBytes(commonDirFile.wstring(), 512)));
                        if (!rel.empty())
                        {
                            detail::fs::path cd(rel);
                            if (cd.is_relative())
                            {
                                cd = gitDir / cd;
                            }
                            commonGitDir = cd.lexically_normal();
                        }
                    }

                    std::wstring mainRepoRoot;
                    if (detail::ToLowerW(commonGitDir.filename().wstring()) == L".git")
                    {
                        mainRepoRoot = detail::CleanPath(commonGitDir.parent_path().wstring());
                    }

                    const std::wstring worktreeRoot = detail::CleanPath(dir.wstring());

                    std::wstring branch;
                    const std::wstring headPath = (gitDir / L"HEAD").wstring();
                    const std::wstring head = detail::TrimW(detail::Utf8ToWide(detail::ReadSmallFileBytes(headPath, 1024)));
                    if (head.rfind(L"ref: refs/heads/", 0) == 0)
                    {
                        branch = detail::TrimW(head.substr(16));
                    }
                    else if (head.rfind(L"ref: ", 0) == 0)
                    {
                        branch = detail::TrimW(head.substr(5));
                    }
                    else if (head.size() >= 7)
                    {
                        branch = L"@" + head.substr(0, 7);
                    }

                    if (!worktreeRoot.empty() &&
                        !mainRepoRoot.empty() &&
                        detail::ToLowerW(worktreeRoot) != detail::ToLowerW(mainRepoRoot) &&
                        detail::fs::is_regular_file(detail::fs::path(worktreeRoot) / L".git", ec))
                    {
                        out.isWorktree = true;
                        out.worktreeRoot = worktreeRoot;
                        out.mainRepoRoot = mainRepoRoot;
                        out.worktreeName = wtName;
                        out.branch = branch;
                    }
                    break;
                }
                const auto parent = dir.parent_path();
                if (parent == dir)
                {
                    break;
                }
                dir = parent;
            }
        }
        catch (...) {}
        return out;
    }

    inline bool RemoveAndPruneGitWorktree(const GitWorktreeTarget& target, std::wstring& outMessage)
    {
        outMessage.clear();
        try
        {
            if (!target.isWorktree || target.worktreeRoot.empty() || target.mainRepoRoot.empty())
            {
                outMessage = L"Invalid worktree target";
                return false;
            }
            if (detail::ToLowerW(target.worktreeRoot) == detail::ToLowerW(target.mainRepoRoot))
            {
                outMessage = L"Refusing to delete primary git repository";
                return false;
            }

            std::error_code ec;
            if (detail::fs::exists(target.worktreeRoot, ec) &&
                detail::fs::is_directory(detail::fs::path(target.worktreeRoot) / L".git", ec))
            {
                outMessage = L"Refusing to delete primary git repository";
                return false;
            }

            auto runGit = [](std::wstring cmdLine, std::string& outText) -> DWORD {
                outText.clear();
                SECURITY_ATTRIBUTES sa{};
                sa.nLength = sizeof(sa);
                sa.bInheritHandle = TRUE;
                HANDLE hRead = nullptr, hWrite = nullptr;
                if (!CreatePipe(&hRead, &hWrite, &sa, 0))
                {
                    return 1;
                }
                SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
                si.wShowWindow = SW_HIDE;
                si.hStdOutput = hWrite;
                si.hStdError = hWrite;
                PROCESS_INFORMATION pi{};
                if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                {
                    CloseHandle(hWrite);
                    CloseHandle(hRead);
                    return 1;
                }
                CloseHandle(hWrite);
                char buf[2048];
                DWORD rd = 0;
                const uint64_t deadline = GetTickCount64() + 15000;
                while (true)
                {
                    DWORD avail = 0;
                    if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0)
                    {
                        if (ReadFile(hRead, buf, (std::min)(avail, static_cast<DWORD>(sizeof(buf))), &rd, nullptr) && rd > 0)
                        {
                            if (outText.size() < 16384) outText.append(buf, rd);
                            continue;
                        }
                    }
                    if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0)
                    {
                        while (ReadFile(hRead, buf, sizeof(buf), &rd, nullptr) && rd > 0)
                        {
                            if (outText.size() < 16384) outText.append(buf, rd);
                        }
                        break;
                    }
                    if (GetTickCount64() >= deadline)
                    {
                        TerminateProcess(pi.hProcess, 1);
                        break;
                    }
                }
                DWORD exitCode = 1;
                GetExitCodeProcess(pi.hProcess, &exitCode);
                CloseHandle(hRead);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return exitCode;
            };

            auto clearReadOnlyRecursive = [](const detail::fs::path& root) {
                std::error_code iterEc;
                const auto opts = detail::fs::directory_options::skip_permission_denied;
                const DWORD rootAttrs = GetFileAttributesW(root.c_str());
                if (rootAttrs != INVALID_FILE_ATTRIBUTES && (rootAttrs & FILE_ATTRIBUTE_READONLY))
                {
                    SetFileAttributesW(root.c_str(), rootAttrs & ~FILE_ATTRIBUTE_READONLY);
                }
                for (const auto& entry : detail::fs::recursive_directory_iterator(root, opts, iterEc))
                {
                    const auto p = entry.path();
                    const DWORD attrs = GetFileAttributesW(p.c_str());
                    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
                    {
                        SetFileAttributesW(p.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
                    }
                }
            };

            // Give the terminated ConPTY child process tree a moment to release handles/CWD.
            Sleep(400);

            std::string lastGitOut;
            std::error_code rmEc;
            for (int attempt = 0; attempt < 6; ++attempt)
            {
                if (attempt > 0)
                {
                    Sleep(600);
                }
                std::string gitOut;
                runGit(L"git.exe -C \"" + target.mainRepoRoot + L"\" worktree remove --force \"" + target.worktreeRoot + L"\"", gitOut);
                if (!gitOut.empty())
                {
                    lastGitOut = gitOut;
                }

                ec.clear();
                if (detail::fs::exists(target.worktreeRoot, ec))
                {
                    clearReadOnlyRecursive(target.worktreeRoot);
                    rmEc.clear();
                    detail::fs::remove_all(target.worktreeRoot, rmEc);
                }

                ec.clear();
                if (!detail::fs::exists(target.worktreeRoot, ec))
                {
                    break;
                }
            }

            std::string pruneOut;
            runGit(L"git.exe -C \"" + target.mainRepoRoot + L"\" worktree prune", pruneOut);

            ec.clear();
            if (!detail::fs::exists(target.worktreeRoot, ec))
            {
                if (!target.worktreeName.empty())
                {
                    const auto metaDir = detail::fs::path(target.mainRepoRoot) / L".git" / L"worktrees" / target.worktreeName;
                    std::error_code metaEc;
                    if (detail::fs::exists(metaDir, metaEc))
                    {
                        clearReadOnlyRecursive(metaDir);
                        detail::fs::remove_all(metaDir, metaEc);
                    }
                }
                outMessage = L"Removed and deregistered worktree: " + target.worktreeRoot;
                return true;
            }

            std::wstring detailMsg = detail::TrimW(detail::Utf8ToWide(lastGitOut));
            if (detailMsg.empty() && rmEc)
            {
                detailMsg = detail::Utf8ToWide(rmEc.message());
            }
            outMessage = L"Could not fully remove worktree (a process may still hold a handle on " +
                         target.worktreeRoot + L")." +
                         (detailMsg.empty() ? L"" : (L"\n" + detailMsg));
            return false;
        }
        catch (...)
        {
            outMessage = L"Unexpected error removing git worktree";
            return false;
        }
    }

    struct GitFileChange
    {
        std::wstring statusCode;
        std::wstring path;
        bool untracked{ false };
    };

    struct GitWorkingTreeStatus
    {
        int trackedCount{ 0 };
        int untrackedCount{ 0 };
        std::vector<GitFileChange> files;
        bool valid{ false };
    };

    inline GitWorkingTreeStatus ReadGitWorkingTreeStatus(std::wstring_view folderPath, size_t maxFiles = 60)
    {
        GitWorkingTreeStatus result{};
        try
        {
            const std::wstring cleaned = detail::CleanPath(folderPath);
            if (cleaned.empty())
            {
                return result;
            }
            std::error_code ec;
            if (!detail::fs::exists(cleaned, ec))
            {
                return result;
            }
            const auto info = ReadGitCheckoutInfo(cleaned);
            if (info.branch.empty() && !info.isWorktree)
            {
                return result;
            }

            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;

            HANDLE hRead = nullptr;
            HANDLE hWrite = nullptr;
            if (!CreatePipe(&hRead, &hWrite, &sa, 0))
            {
                return result;
            }
            SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            si.hStdOutput = hWrite;
            si.hStdError = hWrite;
            si.hStdInput = nullptr;

            PROCESS_INFORMATION pi{};
            std::wstring cmdLine = L"git.exe -C \"" + cleaned + L"\" status --porcelain=v1 --untracked-files=normal";
            const BOOL ok = CreateProcessW(nullptr,
                                           cmdLine.data(),
                                           nullptr,
                                           nullptr,
                                           TRUE,
                                           CREATE_NO_WINDOW,
                                           nullptr,
                                           nullptr,
                                           &si,
                                           &pi);
            CloseHandle(hWrite);

            if (!ok)
            {
                CloseHandle(hRead);
                return result;
            }

            std::string output;
            char buf[4096];
            DWORD readBytes = 0;
            const uint64_t deadline = GetTickCount64() + 1500;
            while (true)
            {
                DWORD avail = 0;
                if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0)
                {
                    const DWORD toRead = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
                    if (ReadFile(hRead, buf, toRead, &readBytes, nullptr) && readBytes > 0)
                    {
                        if (output.size() < 256 * 1024)
                        {
                            output.append(buf, readBytes);
                        }
                        continue;
                    }
                }
                const DWORD waitRes = WaitForSingleObject(pi.hProcess, 25);
                if (waitRes == WAIT_OBJECT_0)
                {
                    while (ReadFile(hRead, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0)
                    {
                        if (output.size() < 256 * 1024)
                        {
                            output.append(buf, readBytes);
                        }
                    }
                    break;
                }
                if (GetTickCount64() >= deadline)
                {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
            }

            DWORD exitCode = 1;
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(hRead);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);

            if (exitCode != 0)
            {
                return result;
            }

            size_t pos = 0;
            while (pos < output.size())
            {
                size_t eol = output.find('\n', pos);
                if (eol == std::string::npos) eol = output.size();
                std::string_view line(output.data() + pos, eol - pos);
                pos = eol + 1;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (line.size() < 4) continue;

                const std::string_view xy = line.substr(0, 2);
                if (xy == "!!") continue;

                std::string_view rel = line.substr(3);
                if (rel.size() >= 2 && rel.front() == '"' && rel.back() == '"')
                {
                    rel = rel.substr(1, rel.size() - 2);
                }

                bool untracked = false;
                std::wstring code;
                if (xy == "??")
                {
                    untracked = true;
                    ++result.untrackedCount;
                    code = L"??";
                }
                else
                {
                    ++result.trackedCount;
                    for (const char c : xy)
                    {
                        if (c != ' ') code.push_back(static_cast<wchar_t>(c));
                    }
                    if (code.empty()) code = L"M";
                }

                if (result.files.size() < maxFiles)
                {
                    result.files.push_back(GitFileChange{ std::move(code), detail::Utf8ToWide(rel), untracked });
                }
            }
            result.valid = true;
        }
        catch (...) {}
        return result;
    }

    inline std::wstring NormalizeLiveAgentTitle(std::wstring_view rawTitle)
    {
        std::wstring s = detail::TrimW(rawTitle);
        while (!s.empty())
        {
            const wchar_t c = s.front();
            const bool isSpinnerOrLead = (c >= 0x2800 && c <= 0x28FF) ||
                                         c == L'*' || c == L'\x2022' || c == L'\x25CF' ||
                                         c == L'\x25CB' || c == L'\x2733' || c == L'\x273B' ||
                                         c == L'\x2726' || c == L'|' || c == L'-' ||
                                         std::iswspace(c);
            if (isSpinnerOrLead)
            {
                s.erase(s.begin());
            }
            else
            {
                break;
            }
        }
        static constexpr std::wstring_view kPrefixes[] = {
            L"oc | ",
            L"opencode | ",
            L"opencode - ",
            L"opencode: ",
            L"grok | ",
            L"grok - ",
            L"claude | ",
            L"copilot | ",
            L"codex | ",
            L"agy | ",
        };
        const std::wstring low = detail::ToLowerW(s);
        for (const auto pfx : kPrefixes)
        {
            if (low.size() > pfx.size() && low.compare(0, pfx.size(), pfx) == 0)
            {
                s = detail::TrimW(s.substr(pfx.size()));
                break;
            }
        }
        return s;
    }

    inline std::wstring FormatShortModelName(std::wstring_view rawModel)
    {
        std::wstring s = detail::TrimW(rawModel);
        if (s.empty())
        {
            return {};
        }
        const auto slash = s.find_last_of(L'/');
        if (slash != std::wstring::npos && slash + 1 < s.size())
        {
            s = s.substr(slash + 1);
        }
        if (s.size() > 22)
        {
            s = s.substr(0, 21) + L"…";
        }
        return s;
    }

    inline std::wstring GenerateUuidString()
    {
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid)))
        {
            return {};
        }
        wchar_t buf[64] = {};
        if (StringFromGUID2(guid, buf, ARRAYSIZE(buf)) <= 0)
        {
            return {};
        }
        std::wstring out(buf);
        if (out.size() >= 2 && out.front() == L'{' && out.back() == L'}')
        {
            out = out.substr(1, out.size() - 2);
        }
        return detail::ToLowerW(out);
    }

    inline std::wstring BuildResumeCommand(std::wstring_view agentShort,
                                           std::wstring_view sessionId,
                                           bool yolo,
                                           std::wstring_view workingDir = {})
    {
        const auto agent = detail::ToLowerW(agentShort);
        const std::wstring id = detail::TrimW(sessionId);
        if (id.empty())
        {
            return {};
        }
        std::wstring dir = detail::CleanPath(workingDir);
        if (!dir.empty())
        {
            std::error_code ec;
            if (!detail::fs::exists(dir, ec))
            {
                dir.clear();
            }
        }
        if (agent == L"grok")
        {
            std::wstring cmd = yolo ? L"grok --always-approve" : L"grok";
            if (!dir.empty())
            {
                cmd += L" --cwd \"" + dir + L"\"";
            }
            cmd += L" --resume " + id;
            return cmd;
        }
        if (agent == L"agy" || agent == L"antigravity")
        {
            return yolo ? (L"agy --dangerously-skip-permissions --resume " + id)
                        : (L"agy --resume " + id);
        }
        if (agent == L"opencode")
        {
            std::wstring cmd = yolo ? (L"opencode.cmd --auto -s " + id)
                                    : (L"opencode.cmd -s " + id);
            if (!dir.empty())
            {
                cmd += L" \"" + dir + L"\"";
            }
            return cmd;
        }
        if (agent == L"codex")
        {
            return yolo ? (L"codex.cmd resume --dangerously-bypass-approvals-and-sandbox " + id)
                        : (L"codex.cmd resume " + id);
        }
        if (agent == L"copilot")
        {
            return yolo ? (L"copilot --yolo --resume=" + id)
                        : (L"copilot --resume=" + id);
        }
        if (agent == L"claude")
        {
            const std::wstring exe = ResolveClaudeExecutable();
            return yolo ? (exe + L" --dangerously-skip-permissions --resume " + id)
                        : (exe + L" --resume " + id);
        }
        return {};
    }

    inline std::wstring AgentSessionInfo::BuildLaunchCommand(bool yolo) const
    {
        if (auto cmd = BuildResumeCommand(agentShort, id, yolo, workingDir); !cmd.empty())
        {
            return cmd;
        }
        if (yolo && !yoloFlag.empty())
        {
            return resumeCommand + L" " + yoloFlag;
        }
        return resumeCommand;
    }

    inline bool DetectYoloFlag(std::wstring_view cmdline)
    {
        const auto lower = detail::ToLowerW(cmdline);
        return lower.find(L"--always-approve") != std::wstring::npos ||
               lower.find(L"--dangerously-skip-permissions") != std::wstring::npos ||
               lower.find(L"--dangerously-bypass-approvals-and-sandbox") != std::wstring::npos ||
               lower.find(L"--yolo") != std::wstring::npos ||
               lower.find(L" --auto") != std::wstring::npos;
    }

    inline std::wstring ExtractBatCdDirectory(std::wstring_view cmdline)
    {
        std::wstring path = detail::TrimW(cmdline);
        if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"')
        {
            path = path.substr(1, path.size() - 2);
        }
        const auto lowerAll = detail::ToLowerW(path);
        const auto batPos = lowerAll.find(L".bat");
        const auto cmdPos = lowerAll.find(L".cmd");
        size_t extEnd = std::wstring::npos;
        if (batPos != std::wstring::npos) extEnd = batPos + 4;
        if (cmdPos != std::wstring::npos && (extEnd == std::wstring::npos || cmdPos < batPos)) extEnd = cmdPos + 4;
        if (extEnd == std::wstring::npos)
        {
            return {};
        }
        path = detail::TrimW(path.substr(0, extEnd));
        std::error_code ec;
        if (!detail::fs::exists(path, ec))
        {
            return {};
        }
        const std::string bytes = detail::ReadSmallFileBytes(path, 16384);
        if (bytes.empty())
        {
            return {};
        }
        size_t pos = 0;
        while (pos < bytes.size())
        {
            size_t eol = bytes.find('\n', pos);
            if (eol == std::string::npos) eol = bytes.size();
            std::wstring line = detail::TrimW(detail::Utf8ToWide(std::string_view{ bytes }.substr(pos, eol - pos)));
            pos = eol + 1;
            const auto l = detail::ToLowerW(line);
            if (l.rfind(L"cd ", 0) == 0)
            {
                std::wstring dir = detail::TrimW(line.substr(3));
                if (dir.size() >= 3 && detail::ToLowerW(dir.substr(0, 3)) == L"/d ")
                {
                    dir = detail::TrimW(dir.substr(3));
                }
                if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"')
                {
                    dir = dir.substr(1, dir.size() - 2);
                }
                if (!dir.empty() && dir.front() == L'\\')
                {
                    dir = L"C:" + dir;
                }
                return detail::CleanPath(dir);
            }
        }
        return {};
    }

    namespace detail
    {
        inline std::vector<std::wstring> TokenizeCmdSimple(std::wstring_view cmdline)
        {
            std::vector<std::wstring> tokens;
            size_t i = 0;
            while (i < cmdline.size())
            {
                while (i < cmdline.size() && std::iswspace(cmdline[i])) ++i;
                if (i >= cmdline.size()) break;
                std::wstring tok;
                if (cmdline[i] == L'"')
                {
                    ++i;
                    while (i < cmdline.size() && cmdline[i] != L'"')
                    {
                        tok.push_back(cmdline[i++]);
                    }
                    if (i < cmdline.size()) ++i;
                }
                else
                {
                    while (i < cmdline.size() && !std::iswspace(cmdline[i]))
                    {
                        tok.push_back(cmdline[i++]);
                    }
                }
                if (!tok.empty())
                {
                    tokens.push_back(std::move(tok));
                }
            }
            return tokens;
        }

        inline bool LooksLikeSessionIdToken(std::wstring_view tok)
        {
            if (tok.size() < 6 || tok.front() == L'-')
            {
                return false;
            }
            for (const wchar_t ch : tok)
            {
                const bool ok = (ch >= L'a' && ch <= L'z') ||
                                (ch >= L'A' && ch <= L'Z') ||
                                (ch >= L'0' && ch <= L'9') ||
                                ch == L'-' || ch == L'_';
                if (!ok)
                {
                    return false;
                }
            }
            return true;
        }
    }

    inline std::wstring ExtractSessionIdFromCommandline(std::wstring_view agentShort,
                                                        std::wstring_view cmdline,
                                                        bool allowBatLookup = true)
    {
        const auto tokens = detail::TokenizeCmdSimple(cmdline);
        for (size_t i = 0; i < tokens.size(); ++i)
        {
            const auto low = detail::ToLowerW(tokens[i]);
            auto checkEqPrefix = [&](std::wstring_view prefix) -> std::wstring {
                if (low.size() > prefix.size() && low.substr(0, prefix.size()) == prefix)
                {
                    const auto candidate = tokens[i].substr(prefix.size());
                    if (detail::LooksLikeSessionIdToken(candidate))
                    {
                        return candidate;
                    }
                }
                return {};
            };
            if (auto id = checkEqPrefix(L"--resume="); !id.empty()) return id;
            if (auto id = checkEqPrefix(L"--conversation="); !id.empty()) return id;
            if (auto id = checkEqPrefix(L"--session-id="); !id.empty()) return id;
            if (auto id = checkEqPrefix(L"--session="); !id.empty()) return id;

            if (low == L"--resume" || low == L"-r" || low == L"--conversation" ||
                low == L"--session-id" || low == L"-s" || low == L"--session")
            {
                if (i + 1 < tokens.size() && detail::LooksLikeSessionIdToken(tokens[i + 1]))
                {
                    return tokens[i + 1];
                }
            }
            if (low == L"resume")
            {
                for (size_t j = i + 1; j < tokens.size(); ++j)
                {
                    if (!tokens[j].empty() && tokens[j].front() == L'-')
                    {
                        continue;
                    }
                    if (detail::LooksLikeSessionIdToken(tokens[j]))
                    {
                        return tokens[j];
                    }
                    break;
                }
            }
        }

        if (allowBatLookup && !tokens.empty())
        {
            const auto lowFirst = detail::ToLowerW(tokens.front());
            if ((lowFirst.size() >= 4 && lowFirst.substr(lowFirst.size() - 4) == L".bat") ||
                (lowFirst.size() >= 4 && lowFirst.substr(lowFirst.size() - 4) == L".cmd"))
            {
                std::error_code ec;
                if (detail::fs::exists(tokens.front(), ec))
                {
                    const std::string bytes = detail::ReadSmallFileBytes(tokens.front(), 16384);
                    size_t pos = 0;
                    while (pos < bytes.size())
                    {
                        size_t eol = bytes.find('\n', pos);
                        if (eol == std::string::npos) eol = bytes.size();
                        const std::wstring line = detail::TrimW(detail::Utf8ToWide(std::string_view{ bytes }.substr(pos, eol - pos)));
                        pos = eol + 1;
                        if (line.empty()) continue;
                        if (auto id = ExtractSessionIdFromCommandline(agentShort, line, false); !id.empty())
                        {
                            return id;
                        }
                    }
                }
            }
        }
        return {};
    }

    inline std::wstring BuildNewAgentCommand(std::wstring_view agentShort,
                                             bool yolo,
                                             std::wstring_view initialPrompt,
                                             std::wstring* outPreassignedSessionId = nullptr)
    {
        if (outPreassignedSessionId)
        {
            outPreassignedSessionId->clear();
        }
        // Collapse newlines/CR to single spaces and trim
        std::wstring cleaned;
        cleaned.reserve(initialPrompt.size());
        bool prevSpace = false;
        for (const wchar_t ch : initialPrompt)
        {
            if (ch == L'\r' || ch == L'\n' || ch == L'\t')
            {
                if (!prevSpace && !cleaned.empty())
                {
                    cleaned.push_back(L' ');
                    prevSpace = true;
                }
            }
            else if (ch == L' ')
            {
                if (!prevSpace && !cleaned.empty())
                {
                    cleaned.push_back(L' ');
                    prevSpace = true;
                }
            }
            else
            {
                cleaned.push_back(ch);
                prevSpace = false;
            }
        }
        while (!cleaned.empty() && cleaned.back() == L' ')
        {
            cleaned.pop_back();
        }

        auto escapeExeArg = [](std::wstring_view s) -> std::wstring {
            std::wstring out;
            out.reserve(s.size() + 8);
            size_t backslashes = 0;
            for (const wchar_t ch : s)
            {
                if (ch == L'\\')
                {
                    ++backslashes;
                    out.push_back(ch);
                }
                else if (ch == L'"')
                {
                    out.append(backslashes, L'\\');
                    out.append(L"\\\"");
                    backslashes = 0;
                }
                else
                {
                    backslashes = 0;
                    out.push_back(ch);
                }
            }
            out.append(backslashes, L'\\');
            return out;
        };

        auto escapeCmdShimArg = [](std::wstring_view s) -> std::wstring {
            std::wstring out;
            out.reserve(s.size() + 8);
            for (const wchar_t ch : s)
            {
                if (ch == L'"')
                {
                    out.push_back(L'\'');
                }
                else if (ch == L'%')
                {
                    out.append(L"%%");
                }
                else
                {
                    out.push_back(ch);
                }
            }
            return out;
        };

        const auto agent = detail::ToLowerW(agentShort);
        std::wstring cmd;
        if (agent == L"grok")
        {
            const std::wstring sid = GenerateUuidString();
            cmd = L"grok";
            if (yolo) cmd += L" --always-approve";
            if (!sid.empty())
            {
                cmd += L" -s " + sid;
                if (outPreassignedSessionId) *outPreassignedSessionId = sid;
            }
            if (!cleaned.empty()) cmd += L" \"" + escapeExeArg(cleaned) + L"\"";
        }
        else if (agent == L"agy" || agent == L"antigravity")
        {
            cmd = L"agy";
            if (yolo) cmd += L" --dangerously-skip-permissions";
            if (!cleaned.empty()) cmd += L" -i \"" + escapeExeArg(cleaned) + L"\"";
        }
        else if (agent == L"opencode")
        {
            cmd = L"opencode.cmd";
            if (yolo) cmd += L" --auto";
            if (!cleaned.empty()) cmd += L" -p \"" + escapeCmdShimArg(cleaned) + L"\"";
        }
        else if (agent == L"codex")
        {
            cmd = L"codex.cmd";
            if (yolo) cmd += L" --dangerously-bypass-approvals-and-sandbox";
            if (!cleaned.empty()) cmd += L" \"" + escapeCmdShimArg(cleaned) + L"\"";
        }
        else if (agent == L"copilot")
        {
            const std::wstring sid = GenerateUuidString();
            cmd = L"copilot";
            if (yolo) cmd += L" --yolo";
            if (!sid.empty())
            {
                cmd += L" --session-id=" + sid;
                if (outPreassignedSessionId) *outPreassignedSessionId = sid;
            }
            if (!cleaned.empty()) cmd += L" -i \"" + escapeExeArg(cleaned) + L"\"";
        }
        else if (agent == L"claude")
        {
            const std::wstring sid = GenerateUuidString();
            cmd = ResolveClaudeExecutable();
            if (yolo) cmd += L" --dangerously-skip-permissions";
            if (!sid.empty())
            {
                cmd += L" --session-id " + sid;
                if (outPreassignedSessionId) *outPreassignedSessionId = sid;
            }
            if (!cleaned.empty()) cmd += L" \"" + escapeExeArg(cleaned) + L"\"";
        }
        return cmd;
    }
} // namespace AgentSessionEnumerator
