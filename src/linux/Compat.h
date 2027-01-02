// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Small Win32 compatibility shim for the portable FileDeck UI layer. Only the
// scalar types, constants and string/time helpers the UI sources reference are
// provided; path and filesystem work uses linux/Platform.h and linux/Xgfs.h.

#pragma once

#ifndef _WIN32

#include <xgui/Platform.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <string>
#include <string_view>

namespace filedeck::platform {
std::wstring NormalizePath(std::wstring_view path);
std::wstring JoinPath(std::wstring_view base, std::wstring_view name);
std::wstring ParentPath(std::wstring_view path);
std::wstring LeafPath(std::wstring_view path);
bool IsAbsolutePath(std::wstring_view path);
}

using DWORD = uint32_t;
using WORD = uint16_t;
using UINT = unsigned int;
using LONG = int32_t;
using ULONGLONG = uint64_t;
using BOOL = int;
using HRESULT = int32_t;
using HWND = void*;
using HANDLE = void*;
using WPARAM = uintptr_t;
using LPARAM = intptr_t;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

struct FILETIME {
    DWORD dwLowDateTime = 0;
    DWORD dwHighDateTime = 0;
};

struct POINT {
    LONG x = 0;
    LONG y = 0;
};

// Use the Win32 numerical values so existing switch statements stay readable.
constexpr DWORD ERROR_SUCCESS = 0;
constexpr DWORD ERROR_FILE_NOT_FOUND = 2;
constexpr DWORD ERROR_PATH_NOT_FOUND = 3;
constexpr DWORD ERROR_ACCESS_DENIED = 5;
constexpr DWORD ERROR_INVALID_DRIVE = 15;
constexpr DWORD ERROR_NOT_READY = 21;
constexpr DWORD ERROR_BAD_NETPATH = 53;
constexpr DWORD ERROR_BAD_NET_NAME = 67;
constexpr DWORD ERROR_NO_MEDIA_IN_DRIVE = 1112;
constexpr DWORD ERROR_DEVICE_NOT_CONNECTED = 1167;
constexpr DWORD ERROR_CONNECTION_UNAVAIL = 1201;
constexpr DWORD ERROR_NETWORK_UNREACHABLE = 1231;
constexpr DWORD ERROR_NOT_CONNECTED = 2250;

constexpr int DWRITE_FONT_WEIGHT_LIGHT = 300;
constexpr int DWRITE_FONT_WEIGHT_NORMAL = 400;
constexpr int DWRITE_FONT_WEIGHT_SEMIBOLD = 600;

constexpr DWORD FILE_ATTRIBUTE_NORMAL = 0x80;
constexpr DWORD FILE_ATTRIBUTE_DIRECTORY = 0x10;
constexpr DWORD FILE_ATTRIBUTE_HIDDEN = 0x02;
constexpr DWORD FILE_ATTRIBUTE_REPARSE_POINT = 0x400;
constexpr DWORD FILE_ATTRIBUTE_READONLY = 0x01;

constexpr HRESULT S_OK = 0;
constexpr HRESULT S_FALSE = 1;
constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005);
constexpr HRESULT E_INVALIDARG = static_cast<HRESULT>(0x80070057);
constexpr HRESULT E_OUTOFMEMORY = static_cast<HRESULT>(0x8007000E);
constexpr HRESULT E_NOTIMPL = static_cast<HRESULT>(0x80004001);

inline bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
inline bool FAILED(HRESULT hr) { return hr < 0; }

constexpr int CSTR_LESS_THAN = 1;
constexpr int CSTR_EQUAL = 2;
constexpr int CSTR_GREATER_THAN = 3;
constexpr DWORD FIND_FROMSTART = 0;

inline wchar_t FoldCase(wchar_t ch) {
    if (ch >= L'A' && ch <= L'Z') return static_cast<wchar_t>(ch + 32);
    if (ch < 128) return ch;
    return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
}

inline int CompareStringOrdinal(const wchar_t* a, int na, const wchar_t* b, int nb, BOOL ignoreCase) {
    if (!a || na < 0) na = a ? static_cast<int>(std::wcslen(a)) : 0;
    if (!b || nb < 0) nb = b ? static_cast<int>(std::wcslen(b)) : 0;
    const int n = std::min(na, nb);
    for (int i = 0; i < n; ++i) {
        wchar_t ca = a[i], cb = b[i];
        if (ignoreCase) { ca = FoldCase(ca); cb = FoldCase(cb); }
        if (ca != cb) return ca < cb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    }
    if (na == nb) return CSTR_EQUAL;
    return na < nb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}

inline int FindStringOrdinal(DWORD, const wchar_t* source, int nsource, const wchar_t* value, int nvalue, BOOL ignoreCase) {
    if (!source || !value) return -1;
    if (nsource < 0) nsource = static_cast<int>(std::wcslen(source));
    if (nvalue < 0) nvalue = static_cast<int>(std::wcslen(value));
    if (nvalue == 0) return 0;
    if (nvalue > nsource) return -1;
    for (int i = 0; i + nvalue <= nsource; ++i) {
        bool equal = true;
        for (int j = 0; j < nvalue; ++j) {
            wchar_t a = source[i + j], b = value[j];
            if (ignoreCase) { a = FoldCase(a); b = FoldCase(b); }
            if (a != b) { equal = false; break; }
        }
        if (equal) return i;
    }
    return -1;
}

inline int _wcsicmp(const wchar_t* a, const wchar_t* b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    const int order = CompareStringOrdinal(a, -1, b, -1, TRUE);
    return order == CSTR_EQUAL ? 0 : (order == CSTR_LESS_THAN ? -1 : 1);
}

inline constexpr bool IS_HIGH_SURROGATE(wchar_t) { return false; }
inline constexpr bool IS_LOW_SURROGATE(wchar_t) { return false; }

inline int64_t FileTimeTicks(const FILETIME& ft) {
    return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

inline FILETIME FileTimeFromTicks(int64_t ticks) {
    FILETIME ft;
    const uint64_t value = static_cast<uint64_t>(ticks);
    ft.dwLowDateTime = static_cast<DWORD>(value & 0xFFFFFFFFu);
    ft.dwHighDateTime = static_cast<DWORD>(value >> 32);
    return ft;
}

inline bool FileTimeToLocalFileTime(const FILETIME* in, FILETIME* out) {
    if (!in || !out) return false;
    const int64_t ticks = FileTimeTicks(*in);
    const int64_t unixSeconds = ticks / 10000000LL - 11644473600LL;
    std::time_t seconds = static_cast<std::time_t>(unixSeconds);
    std::tm local{};
    if (!localtime_r(&seconds, &local)) return false;
    const int64_t offset = static_cast<int64_t>(local.tm_gmtoff) * 10000000LL;
    *out = FileTimeFromTicks(ticks + offset);
    return true;
}

inline bool FileTimeToSystemTime(const FILETIME* in, SYSTEMTIME* out) {
    if (!in || !out) return false;
    const int64_t ticks = FileTimeTicks(*in);
    int64_t unixSeconds = ticks / 10000000LL - 11644473600LL;
    const int millis = static_cast<int>((ticks % 10000000LL) / 10000LL);
    if (unixSeconds < 0) {
        unixSeconds += 86400LL;
        const std::time_t seconds = static_cast<std::time_t>(unixSeconds);
        std::tm tm{};
        if (!gmtime_r(&seconds, &tm)) return false;
        *out = {};
        out->wYear = static_cast<uint16_t>(tm.tm_year + 1900);
        out->wMonth = static_cast<uint16_t>(tm.tm_mon + 1);
        out->wDayOfWeek = static_cast<uint16_t>(tm.tm_wday);
        out->wDay = static_cast<uint16_t>(tm.tm_mday);
        out->wHour = static_cast<uint16_t>(tm.tm_hour);
        out->wMinute = static_cast<uint16_t>(tm.tm_min);
        out->wSecond = static_cast<uint16_t>(tm.tm_sec);
        out->wMilliseconds = static_cast<uint16_t>(millis);
        return true;
    }
    const std::time_t seconds = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
    if (!gmtime_r(&seconds, &tm)) return false;
    *out = {};
    out->wYear = static_cast<uint16_t>(tm.tm_year + 1900);
    out->wMonth = static_cast<uint16_t>(tm.tm_mon + 1);
    out->wDayOfWeek = static_cast<uint16_t>(tm.tm_wday);
    out->wDay = static_cast<uint16_t>(tm.tm_mday);
    out->wHour = static_cast<uint16_t>(tm.tm_hour);
    out->wMinute = static_cast<uint16_t>(tm.tm_min);
    out->wSecond = static_cast<uint16_t>(tm.tm_sec);
    out->wMilliseconds = static_cast<uint16_t>(millis);
    return true;
}

// Thin std::filesystem-style helpers for the UI sources.
inline std::wstring PathFromWide(const std::wstring& path) { return filedeck::platform::NormalizePath(path); }
inline std::wstring WideFromPath(const std::wstring& path) { return path; }

#endif // !_WIN32
