// UTF-8 -> UTF-16 conversion for calling wide Win32 APIs. Our strings are
// UTF-8 throughout (NFD returns UTF-8; the packaged exe also carries a
// UTF-8 active-code-page manifest so narrow CRT/filesystem calls agree).

#pragma once

#ifdef _WIN32

#include <string>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace win {

inline std::wstring widen(const std::string &utf8) {
    if (utf8.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                        static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

}  // namespace win

#endif
