#include "util.h"

#include <cmath>
#include <cstdio>

int formatSize(wchar_t* out, size_t cap, uint64_t bytes) {
    static const wchar_t* const kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB", L"EB"};
    if (bytes < 1024) return swprintf_s(out, cap, L"%llu B", bytes);

    double v = static_cast<double>(bytes);
    int    u = 0;
    while (v >= 1024.0 && u < 6) {
        v /= 1024.0;
        ++u;
    }
    // Three significant digits.
    const wchar_t* fmt = v < 9.995 ? L"%.2f %ls" : v < 99.95 ? L"%.1f %ls" : L"%.0f %ls";
    return swprintf_s(out, cap, fmt, v, kUnits[u]);
}

int formatCount(wchar_t* out, size_t cap, uint64_t n) {
    wchar_t digits[24];
    int     len = 0;
    do {
        digits[len++] = static_cast<wchar_t>(L'0' + n % 10);
        n /= 10;
    } while (n);

    size_t o = 0;
    for (int i = len - 1; i >= 0 && o + 2 < cap; --i) {
        out[o++] = digits[i];
        if (i > 0 && i % 3 == 0) out[o++] = L',';
    }
    out[o] = 0;
    return static_cast<int>(o);
}

int formatTime(wchar_t* out, size_t cap, uint32_t unixSecs) {
    out[0] = 0;
    if (!unixSecs) return 0;

    const ULONGLONG t = static_cast<ULONGLONG>(unixSecs) * 10000000ull + 116444736000000000ull;
    FILETIME        ft;
    ft.dwLowDateTime = static_cast<DWORD>(t);
    ft.dwHighDateTime = static_cast<DWORD>(t >> 32);
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(&ft, &utc) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return 0;
    return swprintf_s(out, cap, L"%04u/%02u/%02u %02u:%02u", local.wYear, local.wMonth,
                      local.wDay, local.wHour, local.wMinute);
}

std::wstring sizeText(uint64_t bytes) {
    wchar_t buf[32];
    formatSize(buf, 32, bytes);
    return buf;
}

std::wstring countText(uint64_t n) {
    wchar_t buf[32];
    formatCount(buf, 32, n);
    return buf;
}

std::wstring normalizeDir(const std::wstring& input) {
    std::wstring s = input;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'"')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'"')) s.pop_back();
    if (s.empty()) return s;

    // "C:" alone means the current directory of that drive; the user means the root.
    if (s.size() == 2 && s[1] == L':') s.push_back(L'\\');

    const DWORD need = GetFullPathNameW(s.c_str(), 0, nullptr, nullptr);
    if (!need) return {};
    std::wstring  full(need, L'\0');
    const DWORD got = GetFullPathNameW(s.c_str(), need, full.data(), nullptr);
    if (!got || got >= need) return {};
    full.resize(got);

    while (full.size() > 1 && full.back() == L'\\') full.pop_back();
    if (!full.empty() && full.back() == L':') full.push_back(L'\\');
    return full;
}

std::wstring extendedPath(const std::wstring& p) {
    if (p.compare(0, 4, L"\\\\?\\") == 0 || p.compare(0, 4, L"\\\\.\\") == 0) return p;
    if (p.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

COLORREF hslColor(double h, double s, double l) {
    const double c = (1.0 - std::fabs(2.0 * l - 1.0)) * s;
    const double hp = std::fmod(h, 360.0) / 60.0;
    const double x = c * (1.0 - std::fabs(std::fmod(hp, 2.0) - 1.0));
    double       r = 0, g = 0, b = 0;
    if (hp < 1) {
        r = c, g = x;
    } else if (hp < 2) {
        r = x, g = c;
    } else if (hp < 3) {
        g = c, b = x;
    } else if (hp < 4) {
        g = x, b = c;
    } else if (hp < 5) {
        r = x, b = c;
    } else {
        r = c, b = x;
    }
    const double m = l - c / 2.0;
    const auto   ch = [m](double v) {
        const double scaled = (v + m) * 255.0 + 0.5;
        return static_cast<BYTE>(scaled < 0 ? 0 : scaled > 255 ? 255 : scaled);
    };
    return RGB(ch(r), ch(g), ch(b));
}
