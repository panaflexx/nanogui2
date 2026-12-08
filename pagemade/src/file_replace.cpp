/*
 * file_replace.cpp — see file_replace.h.
 */
#include "file_replace.h"

#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(_WIN32)

static std::string win_error(DWORD e) {
    char buf[256] = {0};
    if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
                        buf, sizeof buf, nullptr))
        return "error " + std::to_string(e);
    std::string s = buf;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}

bool flush_and_replace(const std::string &tmp, const std::string &path, std::string *why) {
    /* Narrow paths here are in the ANSI code page, as for fopen/rename. */
    HANDLE h = CreateFileA(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
    DWORD e = 0;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (MoveFileExA(tmp.c_str(), path.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
        e = GetLastError();
        if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION &&
            e != ERROR_LOCK_VIOLATION)
            break;
        Sleep(50);                       // antivirus / indexer: usually gone in ms
    }
    if (why)
        *why = win_error(e);
    return false;
}

#else

static void fsync_path(const char *p, int flags) {
    int fd = ::open(p, flags);
    if (fd < 0)
        return;
    while (::fsync(fd) != 0 && errno == EINTR) {
    }
    ::close(fd);
}

bool flush_and_replace(const std::string &tmp, const std::string &path, std::string *why) {
    /* Data first, then the name: otherwise a crash right after the rename
     * can leave the new name pointing at an empty or partial file. */
    fsync_path(tmp.c_str(), O_RDONLY);
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (why)
            *why = std::strerror(errno);
        return false;
    }
    const size_t slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "."
                          : slash == 0                 ? "/"
                                                       : path.substr(0, slash);
#ifdef O_DIRECTORY
    fsync_path(dir.c_str(), O_RDONLY | O_DIRECTORY);
#else
    fsync_path(dir.c_str(), O_RDONLY);
#endif
    return true;
}

#endif
