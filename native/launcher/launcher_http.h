// gThruster64 launcher: reading an https address. Needs winhttp.lib.
#pragma once
#include "launcher_dependencies.h"
#include <winhttp.h>
#include <memory>

namespace gtl
{
struct CloseInternetHandle { void operator()(HINTERNET h) const { WinHttpCloseHandle(h); } };
using InternetHandle = std::unique_ptr<void, CloseInternetHandle>;

// Passes the body of an https address to `sink` as it arrives. Redirects are followed to https addresses only. Each wait has a
// limit, the whole has none: a slow line gets there, a dead one ends after 30 s. The request says nothing about the user: a
// fixed program name, no cookies, no Windows sign-in.
inline bool HttpsGet(const std::wstring& url, const wchar_t* headers, const ByteSink& sink, std::wstring& why)
{
    URL_COMPONENTS u{ sizeof u };
    wchar_t host[256] = {}, path[2048] = {};
    u.lpszHostName = host; u.dwHostNameLength = 256; u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) { why = L"the address is not an https address"; return false; }

    const InternetHandle session(WinHttpOpen(L"gThruster64-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    if (session) WinHttpSetTimeouts(session.get(), 5000, 10000, 10000, 30000);
    const InternetHandle connection(session ? WinHttpConnect(session.get(), host, u.nPort, 0) : nullptr);
    const InternetHandle request(connection ? WinHttpOpenRequest(connection.get(), L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr);
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP, signIn = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH, off = WINHTTP_DISABLE_COOKIES;
    if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof redirects) ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_AUTOLOGON_POLICY, &signIn, sizeof signIn) ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off))
    {
        why = L"Windows could not prepare the request (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (!WinHttpSendRequest(request.get(), headers, headers ? DWORD(-1) : 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr))
    {
        why = L"no connection to " + std::wstring(host) + L" (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
    if (status != HTTP_STATUS_OK) { why = std::wstring(host) + L" answered with code " + std::to_wstring(status); return false; }

    std::vector<uint8_t> buffer(64 << 10);
    for (;;)
    {
        DWORD got = 0;
        if (!WinHttpReadData(request.get(), buffer.data(), DWORD(buffer.size()), &got)) { why = L"the connection was lost"; return false; }
        if (!got) return true;
        if (!sink(buffer.data(), got)) return false;
    }
}
}  // namespace gtl
