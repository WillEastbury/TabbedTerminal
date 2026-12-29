// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace GitHubCliHelper
{
    struct GhCommandResult
    {
        int exitCode{ -1 };
        std::wstring stdoutText;
        std::wstring stderrText;
    };

    struct GhLabel
    {
        std::wstring name;
        std::wstring colorHex;
    };

    struct GhItem
    {
        bool isPr{ false };
        int number{ 0 };
        std::wstring title;
        std::wstring state;
        std::wstring author;
        std::wstring url;
        std::wstring headRefName;
        bool isDraft{ false };
        std::vector<GhLabel> labels;
    };

    struct GhComment
    {
        std::wstring author;
        std::wstring createdAt;
        std::wstring body;
    };

    struct GhItemDetails : GhItem
    {
        std::wstring body;
        std::wstring baseRefName;
        std::wstring mergeable;
        std::wstring reviewDecision;
        std::vector<GhComment> comments;
    };

    struct RepoMapping
    {
        std::wstring slug;
        std::wstring folderName;
        std::wstring fullPath;
    };

    namespace detail
    {
        inline std::string WideToUtf8(std::wstring_view wide)
        {
            if (wide.empty())
            {
                return {};
            }
            const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            if (needed <= 0)
            {
                return {};
            }
            std::string out(static_cast<size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
            return out;
        }

        inline std::wstring Utf8ToWide(std::string_view utf8)
        {
            if (utf8.empty())
            {
                return {};
            }
            const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (needed <= 0)
            {
                return {};
            }
            std::wstring out(static_cast<size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
            return out;
        }

        inline std::wstring ToLower(std::wstring_view s)
        {
            std::wstring out(s);
            std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(std::towlower(c));
            });
            return out;
        }

        inline std::wstring Trim(std::wstring_view s)
        {
            size_t start = 0;
            while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n'))
            {
                ++start;
            }
            size_t end = s.size();
            while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n'))
            {
                --end;
            }
            return std::wstring{ s.substr(start, end - start) };
        }

        inline std::string TrimUtf8(std::string_view s)
        {
            size_t start = 0;
            while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
            {
                ++start;
            }
            size_t end = s.size();
            while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
            {
                --end;
            }
            return std::string{ s.substr(start, end - start) };
        }

        inline void AppendCodePointUtf8(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7Fu)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FFu)
            {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0x10FFFFu)
            {
                out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }

        struct JsonValue
        {
            enum class Type
            {
                Null,
                Bool,
                Int,
                String,
                Array,
                Object
            };

            Type type{ Type::Null };
            bool boolVal{ false };
            int64_t intVal{ 0 };
            std::wstring stringVal;
            std::vector<JsonValue> arrayVal;
            std::vector<std::pair<std::wstring, JsonValue>> objectVal;

            const JsonValue* Get(std::wstring_view key) const
            {
                if (type != Type::Object)
                {
                    return nullptr;
                }
                for (const auto& kv : objectVal)
                {
                    if (kv.first == key)
                    {
                        return &kv.second;
                    }
                }
                return nullptr;
            }

            std::wstring AsString(const std::wstring& fallback = {}) const
            {
                return (type == Type::String) ? stringVal : fallback;
            }

            int64_t AsInt(int64_t fallback = 0) const
            {
                return (type == Type::Int) ? intVal : fallback;
            }

            bool AsBool(bool fallback = false) const
            {
                return (type == Type::Bool) ? boolVal : fallback;
            }
        };

        class JsonParser
        {
        public:
            explicit JsonParser(std::string_view src) :
                _src(src)
            {
            }

            bool Parse(JsonValue& out)
            {
                SkipWs();
                if (!ParseValue(out, 0))
                {
                    return false;
                }
                SkipWs();
                return _pos == _src.size();
            }

        private:
            static constexpr int MaxDepth = 64;
            std::string_view _src;
            size_t _pos{ 0 };

            void SkipWs()
            {
                while (_pos < _src.size())
                {
                    const char c = _src[_pos];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                    {
                        ++_pos;
                    }
                    else
                    {
                        break;
                    }
                }
            }

            bool ParseHex4(uint32_t& value)
            {
                if (_pos + 4 > _src.size())
                {
                    return false;
                }
                value = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char c = _src[_pos++];
                    value <<= 4;
                    if (c >= '0' && c <= '9')
                    {
                        value |= static_cast<uint32_t>(c - '0');
                    }
                    else if (c >= 'a' && c <= 'f')
                    {
                        value |= static_cast<uint32_t>(10 + (c - 'a'));
                    }
                    else if (c >= 'A' && c <= 'F')
                    {
                        value |= static_cast<uint32_t>(10 + (c - 'A'));
                    }
                    else
                    {
                        return false;
                    }
                }
                return true;
            }

            bool ParseStringUtf8(std::string& out)
            {
                if (_pos >= _src.size() || _src[_pos] != '"')
                {
                    return false;
                }
                ++_pos;
                out.clear();

                while (_pos < _src.size())
                {
                    const char c = _src[_pos++];
                    if (c == '"')
                    {
                        return true;
                    }
                    if (c == '\\')
                    {
                        if (_pos >= _src.size())
                        {
                            return false;
                        }
                        const char esc = _src[_pos++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                        {
                            uint32_t cp = 0;
                            if (!ParseHex4(cp))
                            {
                                return false;
                            }
                            if (cp >= 0xD800u && cp <= 0xDBFFu)
                            {
                                if (_pos + 2 <= _src.size() && _src[_pos] == '\\' && _src[_pos + 1] == 'u')
                                {
                                    _pos += 2;
                                    uint32_t low = 0;
                                    if (!ParseHex4(low))
                                    {
                                        return false;
                                    }
                                    if (low >= 0xDC00u && low <= 0xDFFFu)
                                    {
                                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                                    }
                                }
                            }
                            AppendCodePointUtf8(out, cp);
                            break;
                        }
                        default:
                            return false;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                return false;
            }

            bool ParseNumber(JsonValue& out)
            {
                const size_t start = _pos;
                bool negative = false;
                if (_pos < _src.size() && _src[_pos] == '-')
                {
                    negative = true;
                    ++_pos;
                }
                if (_pos >= _src.size() || _src[_pos] < '0' || _src[_pos] > '9')
                {
                    return false;
                }
                uint64_t mag = 0;
                while (_pos < _src.size() && _src[_pos] >= '0' && _src[_pos] <= '9')
                {
                    mag = mag * 10u + static_cast<uint64_t>(_src[_pos] - '0');
                    ++_pos;
                }
                bool isFloat = false;
                if (_pos < _src.size() && _src[_pos] == '.')
                {
                    isFloat = true;
                    ++_pos;
                    if (_pos >= _src.size() || _src[_pos] < '0' || _src[_pos] > '9')
                    {
                        return false;
                    }
                    while (_pos < _src.size() && _src[_pos] >= '0' && _src[_pos] <= '9')
                    {
                        ++_pos;
                    }
                }
                if (_pos < _src.size() && (_src[_pos] == 'e' || _src[_pos] == 'E'))
                {
                    isFloat = true;
                    ++_pos;
                    if (_pos < _src.size() && (_src[_pos] == '+' || _src[_pos] == '-'))
                    {
                        ++_pos;
                    }
                    if (_pos >= _src.size() || _src[_pos] < '0' || _src[_pos] > '9')
                    {
                        return false;
                    }
                    while (_pos < _src.size() && _src[_pos] >= '0' && _src[_pos] <= '9')
                    {
                        ++_pos;
                    }
                }
                if (isFloat)
                {
                    out.type = JsonValue::Type::String;
                    out.stringVal = Utf8ToWide(_src.substr(start, _pos - start));
                }
                else
                {
                    out.type = JsonValue::Type::Int;
                    out.intVal = negative ? -static_cast<int64_t>(mag) : static_cast<int64_t>(mag);
                }
                return true;
            }

            bool ParseArray(JsonValue& out, int depth)
            {
                if (depth > MaxDepth || _pos >= _src.size() || _src[_pos] != '[')
                {
                    return false;
                }
                ++_pos;
                out.type = JsonValue::Type::Array;
                out.arrayVal.clear();
                SkipWs();
                if (_pos < _src.size() && _src[_pos] == ']')
                {
                    ++_pos;
                    return true;
                }
                while (_pos < _src.size())
                {
                    JsonValue elem;
                    SkipWs();
                    if (!ParseValue(elem, depth + 1))
                    {
                        return false;
                    }
                    out.arrayVal.push_back(std::move(elem));
                    SkipWs();
                    if (_pos >= _src.size())
                    {
                        return false;
                    }
                    if (_src[_pos] == ']')
                    {
                        ++_pos;
                        return true;
                    }
                    if (_src[_pos] != ',')
                    {
                        return false;
                    }
                    ++_pos;
                }
                return false;
            }

            bool ParseObject(JsonValue& out, int depth)
            {
                if (depth > MaxDepth || _pos >= _src.size() || _src[_pos] != '{')
                {
                    return false;
                }
                ++_pos;
                out.type = JsonValue::Type::Object;
                out.objectVal.clear();
                SkipWs();
                if (_pos < _src.size() && _src[_pos] == '}')
                {
                    ++_pos;
                    return true;
                }
                while (_pos < _src.size())
                {
                    SkipWs();
                    std::string keyUtf8;
                    if (!ParseStringUtf8(keyUtf8))
                    {
                        return false;
                    }
                    SkipWs();
                    if (_pos >= _src.size() || _src[_pos] != ':')
                    {
                        return false;
                    }
                    ++_pos;
                    SkipWs();
                    JsonValue val;
                    if (!ParseValue(val, depth + 1))
                    {
                        return false;
                    }
                    out.objectVal.emplace_back(Utf8ToWide(keyUtf8), std::move(val));
                    SkipWs();
                    if (_pos >= _src.size())
                    {
                        return false;
                    }
                    if (_src[_pos] == '}')
                    {
                        ++_pos;
                        return true;
                    }
                    if (_src[_pos] != ',')
                    {
                        return false;
                    }
                    ++_pos;
                }
                return false;
            }

            bool ParseLiteral(std::string_view lit)
            {
                if (_src.substr(_pos, lit.size()) == lit)
                {
                    _pos += lit.size();
                    return true;
                }
                return false;
            }

            bool ParseValue(JsonValue& out, int depth)
            {
                if (depth > MaxDepth)
                {
                    return false;
                }
                SkipWs();
                if (_pos >= _src.size())
                {
                    return false;
                }
                const char c = _src[_pos];
                if (c == '"')
                {
                    std::string strUtf8;
                    if (!ParseStringUtf8(strUtf8))
                    {
                        return false;
                    }
                    out.type = JsonValue::Type::String;
                    out.stringVal = Utf8ToWide(strUtf8);
                    return true;
                }
                if (c == '{')
                {
                    return ParseObject(out, depth);
                }
                if (c == '[')
                {
                    return ParseArray(out, depth);
                }
                if (c == 't' && ParseLiteral("true"))
                {
                    out.type = JsonValue::Type::Bool;
                    out.boolVal = true;
                    return true;
                }
                if (c == 'f' && ParseLiteral("false"))
                {
                    out.type = JsonValue::Type::Bool;
                    out.boolVal = false;
                    return true;
                }
                if (c == 'n' && ParseLiteral("null"))
                {
                    out.type = JsonValue::Type::Null;
                    return true;
                }
                if (c == '-' || (c >= '0' && c <= '9'))
                {
                    return ParseNumber(out);
                }
                return false;
            }
        };

        inline void ParseLabels(const JsonValue& obj, std::vector<GhLabel>& outLabels)
        {
            outLabels.clear();
            const auto* labelsVal = obj.Get(L"labels");
            if (!labelsVal || labelsVal->type != JsonValue::Type::Array)
            {
                return;
            }
            for (const auto& lv : labelsVal->arrayVal)
            {
                if (lv.type != JsonValue::Type::Object)
                {
                    continue;
                }
                GhLabel lbl;
                if (const auto* n = lv.Get(L"name"))
                {
                    lbl.name = n->AsString();
                }
                if (const auto* c = lv.Get(L"color"))
                {
                    lbl.colorHex = c->AsString();
                }
                if (!lbl.name.empty())
                {
                    outLabels.push_back(std::move(lbl));
                }
            }
        }

        inline std::wstring ParseAuthorLogin(const JsonValue& obj)
        {
            const auto* auth = obj.Get(L"author");
            if (!auth)
            {
                return {};
            }
            if (auth->type == JsonValue::Type::String)
            {
                return auth->stringVal;
            }
            if (auth->type == JsonValue::Type::Object)
            {
                if (const auto* login = auth->Get(L"login"))
                {
                    return login->AsString();
                }
            }
            return {};
        }

        inline void PopulateBaseItem(const JsonValue& obj, bool isPr, GhItem& item)
        {
            item.isPr = isPr;
            if (const auto* n = obj.Get(L"number"))
            {
                item.number = static_cast<int>(n->AsInt(0));
            }
            if (const auto* t = obj.Get(L"title"))
            {
                item.title = t->AsString();
            }
            if (const auto* s = obj.Get(L"state"))
            {
                item.state = s->AsString();
            }
            item.author = ParseAuthorLogin(obj);
            if (const auto* u = obj.Get(L"url"))
            {
                item.url = u->AsString();
            }
            if (isPr)
            {
                if (const auto* hr = obj.Get(L"headRefName"))
                {
                    item.headRefName = hr->AsString();
                }
                if (const auto* d = obj.Get(L"isDraft"))
                {
                    item.isDraft = d->AsBool(false);
                }
            }
            ParseLabels(obj, item.labels);
        }

        inline std::wstring FormatGhError(const GhCommandResult& res, std::wstring_view actionDesc)
        {
            std::wstring err = Trim(res.stderrText);
            if (err.empty())
            {
                err = Trim(res.stdoutText);
            }
            if (err.empty())
            {
                return std::wstring(actionDesc) + L" failed (exit code " + std::to_wstring(res.exitCode) + L").";
            }
            return err;
        }

        inline std::string ReadAllFromPipe(HANDLE hPipe)
        {
            std::string data;
            char buf[4096];
            DWORD read = 0;
            while (ReadFile(hPipe, buf, sizeof(buf), &read, nullptr) && read > 0)
            {
                data.append(buf, read);
            }
            return data;
        }

        inline std::wstring ExtractGitHubSlugFromUrl(std::string_view urlRaw)
        {
            const std::string url = TrimUtf8(urlRaw);
            const std::string needle = "github.com";
            const size_t pos = url.find(needle);
            if (pos == std::string::npos)
            {
                return {};
            }
            size_t pathStart = pos + needle.size();
            if (pathStart >= url.size() || (url[pathStart] != '/' && url[pathStart] != ':'))
            {
                return {};
            }
            ++pathStart;
            std::string rest = url.substr(pathStart);
            if (rest.size() >= 4 && rest.compare(rest.size() - 4, 4, ".git") == 0)
            {
                rest.erase(rest.size() - 4);
            }
            while (!rest.empty() && rest.back() == '/')
            {
                rest.pop_back();
            }
            const size_t slash = rest.find('/');
            if (slash == std::string::npos || slash == 0 || slash + 1 >= rest.size())
            {
                return {};
            }
            if (rest.find('/', slash + 1) != std::string::npos)
            {
                return {};
            }
            return Utf8ToWide(rest);
        }

        inline std::wstring ReadGitOriginSlug(const std::filesystem::path& repoDir)
        {
            std::error_code ec;
            std::filesystem::path gitConfig = repoDir / L".git" / L"config";
            if (!std::filesystem::exists(gitConfig, ec))
            {
                return {};
            }
            std::ifstream in(gitConfig);
            if (!in.is_open())
            {
                return {};
            }
            std::string line;
            bool inOrigin = false;
            while (std::getline(in, line))
            {
                std::string t = TrimUtf8(line);
                if (t.empty() || t[0] == '#' || t[0] == ';')
                {
                    continue;
                }
                if (t.front() == '[')
                {
                    inOrigin = (t.find("remote \"origin\"") != std::string::npos);
                    continue;
                }
                if (inOrigin)
                {
                    const size_t eq = t.find('=');
                    if (eq != std::string::npos)
                    {
                        const std::string key = TrimUtf8(std::string_view{ t }.substr(0, eq));
                        if (key == "url")
                        {
                            const std::string val = TrimUtf8(std::string_view{ t }.substr(eq + 1));
                            return ExtractGitHubSlugFromUrl(val);
                        }
                    }
                }
            }
            return {};
        }
    }

    inline std::wstring ResolveGhExe()
    {
        wchar_t pathBuf[MAX_PATH] = {};
        if (SearchPathW(nullptr, L"gh.exe", nullptr, ARRAYSIZE(pathBuf), pathBuf, nullptr) > 0)
        {
            return pathBuf;
        }

        std::error_code ec;
        const std::wstring programFilesPath = L"C:\\Program Files\\GitHub CLI\\gh.exe";
        if (std::filesystem::exists(programFilesPath, ec))
        {
            return programFilesPath;
        }

        wchar_t* localAppData = nullptr;
        size_t len = 0;
        if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData)
        {
            std::filesystem::path candidate = std::filesystem::path(localAppData) / L"Programs" / L"GitHub CLI" / L"gh.exe";
            std::free(localAppData);
            if (std::filesystem::exists(candidate, ec))
            {
                return candidate.wstring();
            }
        }
        return {};
    }

    inline std::wstring QuoteWindowsArg(std::wstring_view arg)
    {
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos)
        {
            return std::wstring{ arg };
        }
        std::wstring out;
        out.push_back(L'"');
        size_t backslashes = 0;
        for (const wchar_t ch : arg)
        {
            if (ch == L'\\')
            {
                ++backslashes;
            }
            else if (ch == L'"')
            {
                out.append(backslashes * 2 + 1, L'\\');
                out.push_back(L'"');
                backslashes = 0;
            }
            else
            {
                out.append(backslashes, L'\\');
                out.push_back(ch);
                backslashes = 0;
            }
        }
        out.append(backslashes * 2, L'\\');
        out.push_back(L'"');
        return out;
    }

    inline GhCommandResult RunGh(const std::vector<std::wstring>& args,
                                 std::string_view stdinUtf8 = {},
                                 DWORD timeoutMs = 25000)
    {
        GhCommandResult result;
        const std::wstring ghPath = ResolveGhExe();
        if (ghPath.empty())
        {
            result.stderrText = L"GitHub CLI (gh.exe) was not found. Install GitHub CLI and sign in with 'gh auth login'.";
            return result;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE stdinRead = nullptr;
        HANDLE stdinWrite = nullptr;
        HANDLE stdoutRead = nullptr;
        HANDLE stdoutWrite = nullptr;
        HANDLE stderrRead = nullptr;
        HANDLE stderrWrite = nullptr;

        auto closeHandleSafe = [](HANDLE& h) {
            if (h)
            {
                CloseHandle(h);
                h = nullptr;
            }
        };

        if (!CreatePipe(&stdinRead, &stdinWrite, &sa, 0) ||
            !CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0) ||
            !CreatePipe(&stderrRead, &stderrWrite, &sa, 0))
        {
            closeHandleSafe(stdinRead);
            closeHandleSafe(stdinWrite);
            closeHandleSafe(stdoutRead);
            closeHandleSafe(stdoutWrite);
            closeHandleSafe(stderrRead);
            closeHandleSafe(stderrWrite);
            result.stderrText = L"Failed to create pipes for gh CLI.";
            return result;
        }

        SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(stderrRead, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmdLine = QuoteWindowsArg(ghPath);
        for (const auto& a : args)
        {
            cmdLine.push_back(L' ');
            cmdLine += QuoteWindowsArg(a);
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = stdinRead;
        si.hStdOutput = stdoutWrite;
        si.hStdError = stderrWrite;

        PROCESS_INFORMATION pi{};
        const BOOL created = CreateProcessW(ghPath.c_str(),
                                            cmdLine.data(),
                                            nullptr,
                                            nullptr,
                                            TRUE,
                                            CREATE_NO_WINDOW,
                                            nullptr,
                                            nullptr,
                                            &si,
                                            &pi);

        // Always close child ends in parent
        closeHandleSafe(stdinRead);
        closeHandleSafe(stdoutWrite);
        closeHandleSafe(stderrWrite);

        if (!created)
        {
            const DWORD err = GetLastError();
            closeHandleSafe(stdinWrite);
            closeHandleSafe(stdoutRead);
            closeHandleSafe(stderrRead);
            result.stderrText = L"Failed to launch gh.exe (Win32 error " + std::to_wstring(err) + L").";
            return result;
        }

        if (!stdinUtf8.empty())
        {
            const char* ptr = stdinUtf8.data();
            size_t remaining = stdinUtf8.size();
            while (remaining > 0)
            {
                const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<size_t>(4096)));
                DWORD written = 0;
                if (!WriteFile(stdinWrite, ptr, chunk, &written, nullptr) || written == 0)
                {
                    break;
                }
                ptr += written;
                remaining -= written;
            }
        }
        closeHandleSafe(stdinWrite);

        std::string stderrUtf8;
        std::thread stderrReader([stderrRead, &stderrUtf8]() {
            stderrUtf8 = detail::ReadAllFromPipe(stderrRead);
        });

        const std::string stdoutUtf8 = detail::ReadAllFromPipe(stdoutRead);
        stderrReader.join();

        closeHandleSafe(stdoutRead);
        closeHandleSafe(stderrRead);

        const DWORD waitRes = WaitForSingleObject(pi.hProcess, timeoutMs);
        if (waitRes == WAIT_TIMEOUT)
        {
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, 2000);
            result.exitCode = 124;
            result.stderrText = L"gh command timed out after " + std::to_wstring(timeoutMs / 1000) + L"s.";
        }
        else
        {
            DWORD code = 1;
            if (GetExitCodeProcess(pi.hProcess, &code))
            {
                result.exitCode = static_cast<int>(code);
            }
        }

        closeHandleSafe(pi.hThread);
        closeHandleSafe(pi.hProcess);

        result.stdoutText = detail::Utf8ToWide(stdoutUtf8);
        if (result.stderrText.empty())
        {
            result.stderrText = detail::Utf8ToWide(stderrUtf8);
        }
        return result;
    }

    inline bool ListPullRequests(const std::wstring& repoSlug,
                                 const std::wstring& state,
                                 int limit,
                                 std::vector<GhItem>& outItems,
                                 std::wstring& outError)
    {
        outItems.clear();
        outError.clear();
        const auto res = RunGh({
            L"pr",
            L"list",
            L"--repo",
            repoSlug,
            L"--state",
            state.empty() ? L"open" : state,
            L"--limit",
            std::to_wstring(limit > 0 ? limit : 50),
            L"--json",
            L"number,title,state,author,headRefName,isDraft,labels,url"
        });
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, L"gh pr list");
            return false;
        }
        const std::string jsonUtf8 = detail::WideToUtf8(res.stdoutText);
        detail::JsonValue root;
        if (!detail::JsonParser(jsonUtf8).Parse(root) || root.type != detail::JsonValue::Type::Array)
        {
            outError = L"Failed to parse JSON output from gh pr list.";
            return false;
        }
        for (const auto& elem : root.arrayVal)
        {
            if (elem.type != detail::JsonValue::Type::Object)
            {
                continue;
            }
            GhItem item;
            detail::PopulateBaseItem(elem, true, item);
            if (item.number > 0)
            {
                outItems.push_back(std::move(item));
            }
        }
        return true;
    }

    inline bool ListIssues(const std::wstring& repoSlug,
                           const std::wstring& state,
                           int limit,
                           std::vector<GhItem>& outItems,
                           std::wstring& outError)
    {
        outItems.clear();
        outError.clear();
        const auto res = RunGh({
            L"issue",
            L"list",
            L"--repo",
            repoSlug,
            L"--state",
            state.empty() ? L"open" : state,
            L"--limit",
            std::to_wstring(limit > 0 ? limit : 50),
            L"--json",
            L"number,title,state,author,labels,url"
        });
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, L"gh issue list");
            return false;
        }
        const std::string jsonUtf8 = detail::WideToUtf8(res.stdoutText);
        detail::JsonValue root;
        if (!detail::JsonParser(jsonUtf8).Parse(root) || root.type != detail::JsonValue::Type::Array)
        {
            outError = L"Failed to parse JSON output from gh issue list.";
            return false;
        }
        for (const auto& elem : root.arrayVal)
        {
            if (elem.type != detail::JsonValue::Type::Object)
            {
                continue;
            }
            GhItem item;
            detail::PopulateBaseItem(elem, false, item);
            if (item.number > 0)
            {
                outItems.push_back(std::move(item));
            }
        }
        return true;
    }

    inline bool ViewItemDetails(const std::wstring& repoSlug,
                                bool isPr,
                                int number,
                                GhItemDetails& outDetails,
                                std::wstring& outError)
    {
        outDetails = GhItemDetails{};
        outError.clear();
        const std::wstring fields = isPr
                                        ? L"number,title,body,state,author,headRefName,baseRefName,isDraft,mergeable,reviewDecision,labels,url,comments"
                                        : L"number,title,body,state,author,labels,url,comments";
        const auto res = RunGh({
            isPr ? L"pr" : L"issue",
            L"view",
            std::to_wstring(number),
            L"--repo",
            repoSlug,
            L"--json",
            fields
        });
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, isPr ? L"gh pr view" : L"gh issue view");
            return false;
        }
        const std::string jsonUtf8 = detail::WideToUtf8(res.stdoutText);
        detail::JsonValue root;
        if (!detail::JsonParser(jsonUtf8).Parse(root) || root.type != detail::JsonValue::Type::Object)
        {
            outError = isPr ? L"Failed to parse JSON output from gh pr view." : L"Failed to parse JSON output from gh issue view.";
            return false;
        }
        detail::PopulateBaseItem(root, isPr, outDetails);
        if (const auto* b = root.Get(L"body"))
        {
            outDetails.body = b->AsString();
        }
        if (isPr)
        {
            if (const auto* br = root.Get(L"baseRefName"))
            {
                outDetails.baseRefName = br->AsString();
            }
            if (const auto* mg = root.Get(L"mergeable"))
            {
                outDetails.mergeable = mg->AsString();
            }
            if (const auto* rd = root.Get(L"reviewDecision"))
            {
                outDetails.reviewDecision = rd->AsString();
            }
        }
        if (const auto* commentsVal = root.Get(L"comments"); commentsVal && commentsVal->type == detail::JsonValue::Type::Array)
        {
            for (const auto& cv : commentsVal->arrayVal)
            {
                if (cv.type != detail::JsonValue::Type::Object)
                {
                    continue;
                }
                GhComment c;
                c.author = detail::ParseAuthorLogin(cv);
                if (const auto* ca = cv.Get(L"createdAt"))
                {
                    c.createdAt = ca->AsString();
                }
                if (const auto* cb = cv.Get(L"body"))
                {
                    c.body = cb->AsString();
                }
                outDetails.comments.push_back(std::move(c));
            }
        }
        return true;
    }

    inline bool EditItem(const std::wstring& repoSlug,
                         bool isPr,
                         int number,
                         const std::wstring& newTitle,
                         const std::wstring& newBody,
                         std::wstring& outError)
    {
        outError.clear();
        const std::string bodyUtf8 = detail::WideToUtf8(newBody);
        const auto res = RunGh({
                                   isPr ? L"pr" : L"issue",
                                   L"edit",
                                   std::to_wstring(number),
                                   L"--repo",
                                   repoSlug,
                                   L"--title",
                                   newTitle,
                                   L"--body-file",
                                   L"-"
                               },
                               bodyUtf8);
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, isPr ? L"gh pr edit" : L"gh issue edit");
            return false;
        }
        return true;
    }

    inline bool CommentItem(const std::wstring& repoSlug,
                            bool isPr,
                            int number,
                            const std::wstring& commentBody,
                            std::wstring& outError)
    {
        outError.clear();
        const std::string bodyUtf8 = detail::WideToUtf8(commentBody);
        const auto res = RunGh({
                                   isPr ? L"pr" : L"issue",
                                   L"comment",
                                   std::to_wstring(number),
                                   L"--repo",
                                   repoSlug,
                                   L"--body-file",
                                   L"-"
                               },
                               bodyUtf8);
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, isPr ? L"gh pr comment" : L"gh issue comment");
            return false;
        }
        return true;
    }

    inline bool CloseOrReopenItem(const std::wstring& repoSlug,
                                  bool isPr,
                                  int number,
                                  bool shouldClose,
                                  const std::wstring& optionalComment,
                                  std::wstring& outError)
    {
        outError.clear();
        std::vector<std::wstring> args = {
            isPr ? L"pr" : L"issue",
            shouldClose ? L"close" : L"reopen",
            std::to_wstring(number),
            L"--repo",
            repoSlug
        };
        if (!optionalComment.empty())
        {
            args.push_back(L"--comment");
            args.push_back(optionalComment);
        }
        const auto res = RunGh(args);
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, shouldClose ? L"Close" : L"Reopen");
            return false;
        }
        return true;
    }

    inline bool MergePullRequest(const std::wstring& repoSlug,
                                 int number,
                                 const std::wstring& method,
                                 bool deleteBranch,
                                 std::wstring& outError)
    {
        outError.clear();
        std::wstring methodFlag = L"--squash";
        if (method == L"merge")
        {
            methodFlag = L"--merge";
        }
        else if (method == L"rebase")
        {
            methodFlag = L"--rebase";
        }
        std::vector<std::wstring> args = {
            L"pr",
            L"merge",
            std::to_wstring(number),
            L"--repo",
            repoSlug,
            methodFlag
        };
        if (deleteBranch)
        {
            args.push_back(L"--delete-branch");
        }
        const auto res = RunGh(args);
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, L"gh pr merge");
            return false;
        }
        return true;
    }

    inline bool MarkPullRequestReady(const std::wstring& repoSlug,
                                     int number,
                                     std::wstring& outError)
    {
        outError.clear();
        const auto res = RunGh({
            L"pr",
            L"ready",
            std::to_wstring(number),
            L"--repo",
            repoSlug
        });
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, L"gh pr ready");
            return false;
        }
        return true;
    }

    inline bool CreateIssue(const std::wstring& repoSlug,
                            const std::wstring& title,
                            const std::wstring& body,
                            std::wstring& outUrl,
                            std::wstring& outError)
    {
        outUrl.clear();
        outError.clear();
        const std::string bodyUtf8 = detail::WideToUtf8(body);
        const auto res = RunGh({
                                   L"issue",
                                   L"create",
                                   L"--repo",
                                   repoSlug,
                                   L"--title",
                                   title,
                                   L"--body-file",
                                   L"-"
                               },
                               bodyUtf8);
        if (res.exitCode != 0)
        {
            outError = detail::FormatGhError(res, L"gh issue create");
            return false;
        }
        outUrl = detail::Trim(res.stdoutText);
        return true;
    }

    inline std::vector<RepoMapping> DetectSourceGitHubRepos(std::wstring_view sourceRoot = L"C:\\source")
    {
        std::vector<RepoMapping> repos;
        std::error_code ec;
        if (std::filesystem::exists(sourceRoot, ec) && std::filesystem::is_directory(sourceRoot, ec))
        {
            for (const auto& entry : std::filesystem::directory_iterator(sourceRoot, ec))
            {
                if (ec || !entry.is_directory(ec))
                {
                    continue;
                }
                const auto slug = detail::ReadGitOriginSlug(entry.path());
                if (slug.empty())
                {
                    continue;
                }
                RepoMapping rm;
                rm.slug = slug;
                rm.folderName = entry.path().filename().wstring();
                rm.fullPath = entry.path().wstring();
                repos.push_back(std::move(rm));
            }
        }

        std::sort(repos.begin(), repos.end(), [](const RepoMapping& a, const RepoMapping& b) {
            const bool aSmoof = (detail::ToLower(a.slug) == L"willeastbury/smoofos");
            const bool bSmoof = (detail::ToLower(b.slug) == L"willeastbury/smoofos");
            if (aSmoof != bSmoof)
            {
                return aSmoof;
            }
            return detail::ToLower(a.slug) < detail::ToLower(b.slug);
        });

        // Deduplicate by lowercase slug
        std::vector<RepoMapping> uniqueRepos;
        for (auto& r : repos)
        {
            const auto low = detail::ToLower(r.slug);
            const bool exists = std::any_of(uniqueRepos.begin(), uniqueRepos.end(), [&low](const RepoMapping& u) {
                return detail::ToLower(u.slug) == low;
            });
            if (!exists)
            {
                uniqueRepos.push_back(std::move(r));
            }
        }

        const bool hasSmoof = std::any_of(uniqueRepos.begin(), uniqueRepos.end(), [](const RepoMapping& u) {
            return detail::ToLower(u.slug) == L"willeastbury/smoofos";
        });
        if (!hasSmoof)
        {
            RepoMapping def;
            def.slug = L"WillEastbury/SmoofOS";
            def.folderName = L"SmoofOS";
            def.fullPath = L"C:\\source\\SmoofOS";
            uniqueRepos.insert(uniqueRepos.begin(), std::move(def));
        }

        return uniqueRepos;
    }
}
