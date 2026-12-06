#pragma once

#include "model.h"

// Formatting helpers write into caller-provided buffers (at least 32 characters) and
// return the number of characters written.
int formatSize(wchar_t* out, size_t cap, uint64_t bytes);     // "12.3 GB"
int formatCount(wchar_t* out, size_t cap, uint64_t n);        // "1,234,567"
int formatTime(wchar_t* out, size_t cap, uint32_t unixSecs);  // "2025/11/14 05:41", local

std::wstring sizeText(uint64_t bytes);
std::wstring countText(uint64_t n);

// Absolute path without a trailing backslash (except for drive roots). Empty on error.
std::wstring normalizeDir(const std::wstring& input);

// "\\?\" form of an absolute path, so it may exceed MAX_PATH.
std::wstring extendedPath(const std::wstring& path);

// h in [0, 360), s and l in [0, 1].
COLORREF hslColor(double h, double s, double l);

inline void fillRect(HDC dc, const RECT& rc, COLORREF color) {
    SetBkColor(dc, color);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &rc, nullptr, 0, nullptr);
}

inline int scaleDpi(int value, int dpi) { return MulDiv(value, dpi, 96); }
