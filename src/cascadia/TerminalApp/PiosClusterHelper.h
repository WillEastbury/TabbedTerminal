// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include "GitHubCliHelper.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <string>
#include <string_view>
#include <vector>

namespace PiosClusterHelper
{
    struct PiosHttpResult
    {
        bool ok{ false };
        int statusCode{ 0 };
        int latencyMs{ 0 };
        std::string bodyUtf8;
        std::wstring error;
    };

    struct PiosGpuInfo
    {
        std::wstring bdf;
        std::wstring model;
        bool mapped{ false };
        int vramC{ -1 };
        int pkgC{ -1 };
    };

    struct PiosEndpointProbe
    {
        std::wstring path;
        int httpStatus{ 0 };
        size_t bodyBytes{ 0 };
        std::wstring preview;
        bool reachable{ false };
    };

    struct PiosNodeInfo
    {
        std::wstring ip;
        bool online{ false };
        int latencyMs{ 0 };
        std::wstring version;
        std::wstring build;
        int64_t uptimeSec{ 0 };
        int cpuPermille{ 0 };
        int cpuMhz{ 0 };
        int64_t ramInstalledBytes{ 0 };
        int64_t ramUsedKib{ 0 };
        int nicLinkMbps{ 0 };
        bool v3dSeen{ false };
        int v3dCores{ 0 };
        int v3dSlices{ 0 };
        bool walfsMounted{ false };
        int64_t walfsRegionBytes{ 0 };
        int64_t walfsUsedBytes{ 0 };
        bool hasNvme{ false };
        std::wstring nvmeSummary;
        std::vector<PiosGpuInfo> gpus;
        std::wstring rawStatusJson;
        std::wstring error;
    };

    inline PiosHttpResult HttpGet(const std::wstring& host,
                                  uint16_t port,
                                  const std::wstring& path,
                                  DWORD connectTimeoutMs = 700,
                                  DWORD receiveTimeoutMs = 1500,
                                  size_t maxBytes = 256 * 1024)
    {
        PiosHttpResult res;
        const auto start = std::chrono::steady_clock::now();

        HINTERNET hSession = WinHttpOpen(L"TabbedTerminal-PIOS/1.0",
                                         WINHTTP_ACCESS_TYPE_NO_PROXY,
                                         WINHTTP_NO_PROXY_NAME,
                                         WINHTTP_NO_PROXY_BYPASS,
                                         0);
        if (!hSession)
        {
            res.error = L"WinHttpOpen failed (" + std::to_wstring(GetLastError()) + L")";
            return res;
        }

        WinHttpSetTimeouts(hSession,
                           static_cast<int>(connectTimeoutMs),
                           static_cast<int>(connectTimeoutMs),
                           static_cast<int>(receiveTimeoutMs),
                           static_cast<int>(receiveTimeoutMs));

        HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
        if (!hConnect)
        {
            res.error = L"WinHttpConnect failed (" + std::to_wstring(GetLastError()) + L")";
            WinHttpCloseHandle(hSession);
            return res;
        }

        const std::wstring reqPath = (!path.empty() && path.front() == L'/') ? path : (L"/" + path);
        HINTERNET hRequest = WinHttpOpenRequest(hConnect,
                                                L"GET",
                                                reqPath.c_str(),
                                                nullptr,
                                                WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                0);
        if (!hRequest)
        {
            res.error = L"WinHttpOpenRequest failed (" + std::to_wstring(GetLastError()) + L")";
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return res;
        }

        const BOOL sent = WinHttpSendRequest(hRequest,
                                             WINHTTP_NO_ADDITIONAL_HEADERS,
                                             0,
                                             WINHTTP_NO_REQUEST_DATA,
                                             0,
                                             0,
                                             0);
        if (!sent || !WinHttpReceiveResponse(hRequest, nullptr))
        {
            res.error = L"HTTP request failed (" + std::to_wstring(GetLastError()) + L")";
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return res;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (WinHttpQueryHeaders(hRequest,
                                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX,
                                &statusCode,
                                &statusSize,
                                WINHTTP_NO_HEADER_INDEX))
        {
            res.statusCode = static_cast<int>(statusCode);
        }

        std::string body;
        DWORD avail = 0;
        while (body.size() < maxBytes && WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0)
        {
            const DWORD toRead = static_cast<DWORD>((std::min)(static_cast<size_t>(avail), (std::min)(static_cast<size_t>(8192), maxBytes - body.size())));
            std::string chunk(toRead, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(hRequest, chunk.data(), toRead, &read) || read == 0)
            {
                break;
            }
            chunk.resize(read);
            body += chunk;
        }

        const auto end = std::chrono::steady_clock::now();
        res.latencyMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count());
        res.bodyUtf8 = std::move(body);
        res.ok = true;

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return res;
    }

    inline std::wstring MakePreviewLine(std::string_view utf8, size_t maxChars = 110)
    {
        std::wstring w = GitHubCliHelper::detail::Utf8ToWide(utf8);
        std::wstring out;
        out.reserve((std::min)(w.size(), maxChars + 4));
        bool prevSpace = false;
        for (const wchar_t ch : w)
        {
            if (ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == L' ')
            {
                if (!prevSpace && !out.empty())
                {
                    out.push_back(L' ');
                    prevSpace = true;
                }
            }
            else
            {
                out.push_back(ch);
                prevSpace = false;
            }
            if (out.size() >= maxChars)
            {
                out += L"...";
                break;
            }
        }
        return out;
    }

    inline PiosNodeInfo ProbeNode(const std::wstring& ip)
    {
        PiosNodeInfo info;
        info.ip = ip;

        const auto statusRes = HttpGet(ip, 80, L"/api/status", 600, 1200);
        info.latencyMs = statusRes.latencyMs;
        if (!statusRes.ok || statusRes.statusCode != 200)
        {
            info.online = false;
            info.error = statusRes.ok
                             ? (L"HTTP " + std::to_wstring(statusRes.statusCode))
                             : statusRes.error;
            return info;
        }

        info.online = true;
        info.rawStatusJson = GitHubCliHelper::detail::Utf8ToWide(statusRes.bodyUtf8);

        GitHubCliHelper::detail::JsonValue root;
        if (GitHubCliHelper::detail::JsonParser(statusRes.bodyUtf8).Parse(root) &&
            root.type == GitHubCliHelper::detail::JsonValue::Type::Object)
        {
            if (const auto* v = root.Get(L"version")) info.version = v->AsString();
            if (const auto* b = root.Get(L"build")) info.build = b->AsString();
            if (const auto* u = root.Get(L"uptime")) info.uptimeSec = u->AsInt(0);

            if (const auto* perf = root.Get(L"perf"); perf && perf->type == GitHubCliHelper::detail::JsonValue::Type::Object)
            {
                if (const auto* x = perf->Get(L"cpu_total_permille")) info.cpuPermille = static_cast<int>(x->AsInt(0));
                if (const auto* x = perf->Get(L"cpu_clock_mhz")) info.cpuMhz = static_cast<int>(x->AsInt(0));
                if (const auto* x = perf->Get(L"ram_installed_bytes")) info.ramInstalledBytes = x->AsInt(0);
                if (const auto* x = perf->Get(L"ram_used_kib")) info.ramUsedKib = x->AsInt(0);
                if (const auto* x = perf->Get(L"nic_link_mbps")) info.nicLinkMbps = static_cast<int>(x->AsInt(0));
                if (const auto* x = perf->Get(L"videocore_v3d_seen")) info.v3dSeen = (x->AsInt(0) != 0);
                if (const auto* x = perf->Get(L"videocore_v3d_cores")) info.v3dCores = static_cast<int>(x->AsInt(0));
                if (const auto* x = perf->Get(L"videocore_v3d_slices")) info.v3dSlices = static_cast<int>(x->AsInt(0));
                if (const auto* x = perf->Get(L"walfs_mounted")) info.walfsMounted = (x->AsInt(0) != 0);
                if (const auto* x = perf->Get(L"walfs_region_bytes")) info.walfsRegionBytes = x->AsInt(0);
                if (const auto* x = perf->Get(L"walfs_used_bytes")) info.walfsUsedBytes = x->AsInt(0);
            }

            if (const auto* gpuArr = root.Get(L"gpu_temps"); gpuArr && gpuArr->type == GitHubCliHelper::detail::JsonValue::Type::Array)
            {
                for (const auto& gv : gpuArr->arrayVal)
                {
                    if (gv.type != GitHubCliHelper::detail::JsonValue::Type::Object) continue;
                    PiosGpuInfo gpu;
                    if (const auto* x = gv.Get(L"bdf")) gpu.bdf = x->AsString();
                    if (const auto* x = gv.Get(L"model")) gpu.model = x->AsString();
                    if (const auto* x = gv.Get(L"mapped")) gpu.mapped = x->AsBool(false);
                    if (const auto* x = gv.Get(L"vram_c"); x && x->type == GitHubCliHelper::detail::JsonValue::Type::Int)
                        gpu.vramC = static_cast<int>(x->AsInt(-1));
                    if (const auto* x = gv.Get(L"pkg_c"); x && x->type == GitHubCliHelper::detail::JsonValue::Type::Int)
                        gpu.pkgC = static_cast<int>(x->AsInt(-1));
                    if (!gpu.bdf.empty() || !gpu.model.empty())
                    {
                        info.gpus.push_back(std::move(gpu));
                    }
                }
            }
        }

        // Best-effort NVMe probe via /api/terminal?cmd=nvme
        const auto nvmeRes = HttpGet(ip, 80, L"/api/terminal?cmd=nvme", 400, 800, 16 * 1024);
        if (nvmeRes.ok && nvmeRes.statusCode == 200 && !nvmeRes.bodyUtf8.empty())
        {
            const std::wstring nvmeText = GitHubCliHelper::detail::Utf8ToWide(nvmeRes.bodyUtf8);
            const std::wstring low = GitHubCliHelper::detail::ToLower(nvmeText);
            const bool negative = (low.find(L"not found") != std::wstring::npos) ||
                                  (low.find(L"no nvme") != std::wstring::npos) ||
                                  (low.find(L"unknown command") != std::wstring::npos) ||
                                  (low.find(L"usage:") != std::wstring::npos) ||
                                  (low.find(L"err:") != std::wstring::npos) ||
                                  (low.find(L"0 nvme") != std::wstring::npos) ||
                                  (low.find(L"present=0") != std::wstring::npos) ||
                                  (low.find(L"authentication required") != std::wstring::npos);
            if (!negative && low.find(L"nvme") != std::wstring::npos)
            {
                info.hasNvme = true;
                info.nvmeSummary = MakePreviewLine(nvmeRes.bodyUtf8, 90);
            }
        }

        return info;
    }

    inline std::vector<PiosNodeInfo> ScanNodeRange(int startOctet = 200, int endOctet = 210)
    {
        std::vector<std::future<PiosNodeInfo>> futures;
        if (endOctet < startOctet)
        {
            return {};
        }
        futures.reserve(static_cast<size_t>(endOctet - startOctet + 1));
        for (int octet = startOctet; octet <= endOctet; ++octet)
        {
            std::wstring ip = L"192.168.0." + std::to_wstring(octet);
            futures.push_back(std::async(std::launch::async, [ip = std::move(ip)]() {
                return ProbeNode(ip);
            }));
        }

        std::vector<PiosNodeInfo> results;
        results.reserve(futures.size());
        for (auto& f : futures)
        {
            results.push_back(f.get());
        }
        return results;
    }

    inline std::wstring UrlEncodeQueryValue(std::wstring_view raw)
    {
        if (raw.empty())
        {
            return {};
        }
        const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0, nullptr, nullptr);
        if (utf8Len <= 0)
        {
            return {};
        }
        std::string utf8(static_cast<size_t>(utf8Len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), utf8.data(), utf8Len, nullptr, nullptr);

        static const wchar_t kHex[] = L"0123456789ABCDEF";
        std::wstring out;
        out.reserve(utf8.size() * 2);
        for (const unsigned char c : utf8)
        {
            const bool unreserved = (c >= 'A' && c <= 'Z') ||
                                    (c >= 'a' && c <= 'z') ||
                                    (c >= '0' && c <= '9') ||
                                    c == '-' || c == '_' || c == '.' || c == '~';
            if (unreserved)
            {
                out.push_back(static_cast<wchar_t>(c));
            }
            else
            {
                out.push_back(L'%');
                out.push_back(kHex[(c >> 4) & 0xF]);
                out.push_back(kHex[c & 0xF]);
            }
        }
        return out;
    }

    inline PiosHttpResult RunTerminalCommand(const std::wstring& ip,
                                             std::wstring_view cmd,
                                             DWORD receiveTimeoutMs = 4000)
    {
        const size_t first = cmd.find_first_not_of(L" \t\r\n");
        if (first == std::wstring_view::npos)
        {
            return PiosHttpResult{ false, 0, 0, {}, L"Empty command" };
        }
        const size_t last = cmd.find_last_not_of(L" \t\r\n");
        const std::wstring_view trimmed = cmd.substr(first, last - first + 1);
        const std::wstring path = L"/api/terminal?cmd=" + UrlEncodeQueryValue(trimmed);
        return HttpGet(ip, 80, path, 800, receiveTimeoutMs, 128 * 1024);
    }

    inline std::vector<PiosEndpointProbe> DiscoverNodeApi(const std::wstring& ip)
    {
        static const wchar_t* kPaths[] = {
            L"/api/status",
            L"/api/diag",
            L"/api/netstat",
            L"/api/walfs",
            L"/api/logs",
            L"/api/capsule",
            L"/api/terminal?cmd=help",
            L"/api/terminal?cmd=nvme",
            L"/api/terminal?cmd=pci",
            L"/api/xfer",
            L"/picoscript/config",
            L"/dashboard",
            L"/"
        };

        std::vector<std::future<PiosEndpointProbe>> futures;
        for (const wchar_t* p : kPaths)
        {
            std::wstring path(p);
            futures.push_back(std::async(std::launch::async, [ip, path = std::move(path)]() {
                PiosEndpointProbe ep;
                ep.path = path;
                const auto r = HttpGet(ip, 80, path, 600, 1200, 32 * 1024);
                ep.reachable = r.ok;
                ep.httpStatus = r.statusCode;
                ep.bodyBytes = r.bodyUtf8.size();
                ep.preview = r.ok ? MakePreviewLine(r.bodyUtf8, 90) : r.error;
                return ep;
            }));
        }

        std::vector<PiosEndpointProbe> out;
        out.reserve(futures.size());
        for (auto& f : futures)
        {
            out.push_back(f.get());
        }
        return out;
    }
}
