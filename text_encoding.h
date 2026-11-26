#pragma once

#include "rgy_tchar.h"

#include <climits>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#endif

using tstring_view = std::basic_string_view<TCHAR>;

// Windowsのネイティブ文字列と、プロトコルのUTF-8を境界で相互変換する。
inline std::string to_utf8(tstring_view text) {
#ifdef _WIN32
    if (text.empty() || text.size() > INT_MAX) return {};
    const auto length = static_cast<int>(text.size());
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string result(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), bytes, nullptr, nullptr) != bytes) {
        return {};
    }
    return result;
#else
    return std::string(text);
#endif
}

inline tstring from_utf8(std::string_view text) {
#ifdef _WIN32
    if (text.empty() || text.size() > INT_MAX) return {};
    const auto length = static_cast<int>(text.size());
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (count <= 0) return {};
    tstring result(static_cast<size_t>(count), _T('\0'));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, result.data(), count) != count) {
        return {};
    }
    return result;
#else
    return tstring(text);
#endif
}
