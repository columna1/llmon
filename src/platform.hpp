#pragma once
// Platform headers and small helpers shared by the viewer's Linux and Windows backends.
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00 // Windows 10: MF low-latency reader, USB 3 port speed query
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h> // must precede windows.h
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>

namespace win {
static inline std::string utf8(const wchar_t *w, int n = -1) {
    if (!w) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, n, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(size_t(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, n, s.data(), len, nullptr, nullptr);
    if (n < 0 && !s.empty() && s.back() == '\0') s.pop_back();
    return s;
}
static inline std::wstring wide(const std::string &s) {
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(len > 0 ? len : 0), L'\0');
    if (len > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), len);
    return w;
}
static inline std::string error_text(DWORD code) {
    wchar_t *buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<wchar_t *>(&buf), 0, nullptr);
    std::string s = n ? utf8(buf, int(n)) : "error " + std::to_string(code);
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s;
}
// argv as UTF-8 (the narrow argv uses the ANSI code page and mangles device names).
static inline std::vector<std::string> utf8_args(int argc, char **argv) {
    std::vector<std::string> out;
    int n = 0;
    if (wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 0; i < n; ++i) out.push_back(utf8(w[i]));
        LocalFree(w);
        return out;
    }
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    return out;
}
} // namespace win
#endif
