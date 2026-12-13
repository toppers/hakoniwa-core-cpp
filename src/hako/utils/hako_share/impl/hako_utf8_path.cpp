#include "utils/hako_share/impl/hako_utf8_path.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <limits>
#include <utility>

bool hako_utf8_to_wide(const std::string& utf8, std::wstring* wide)
{
    wide->clear();
    if (utf8.empty()) {
        return true;
    }
    if (utf8.find('\0') != std::string::npos ||
        utf8.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) {
        return false;
    }
    std::wstring converted(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS,
            utf8.data(), static_cast<int>(utf8.size()),
            &converted[0], length) != length) {
        return false;
    }
    *wide = std::move(converted);
    return true;
}

bool hako_utf8_to_path(const std::string& utf8, std::filesystem::path* path)
{
    std::wstring wide;
    if (!hako_utf8_to_wide(utf8, &wide)) {
        return false;
    }
    *path = std::filesystem::path(wide);
    return true;
}

#else

bool hako_utf8_to_path(const std::string& utf8, std::filesystem::path* path)
{
    *path = std::filesystem::path(utf8);
    return true;
}

#endif
