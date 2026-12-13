#ifndef _HAKO_UTF8_PATH_HPP_
#define _HAKO_UTF8_PATH_HPP_

#include <filesystem>
#include <string>

/*
 * core_mmap_path, and every runtime path built from it, is UTF-8: it comes
 * from cpp_core_config.json. On Windows, mbstowcs(), the narrow Win32 APIs
 * and std::filesystem::path(std::string) read a char string in the C locale
 * or the ANSI code page instead, so a non-ASCII path names a different
 * file. Convert explicitly at every point where such a path reaches the OS.
 *
 * POSIX paths are byte strings and pass through unchanged.
 * On Windows, invalid UTF-8 or an embedded NUL is rejected: the caller must
 * treat that as a failed open or create, never fall back to another decoding.
 */
bool hako_utf8_to_path(const std::string& utf8, std::filesystem::path* path);

/*
 * The flock and mmap backends pass filepath.c_str() to the OS, which stops at
 * the first NUL. Check the whole std::string before that, so a path with an
 * embedded NUL is rejected instead of naming the shorter path.
 */
inline bool hako_path_has_embedded_nul(const std::string& path)
{
    return path.find('\0') != std::string::npos;
}

#ifdef _WIN32
bool hako_utf8_to_wide(const std::string& utf8, std::wstring* wide);
#endif

#endif /* _HAKO_UTF8_PATH_HPP_ */
