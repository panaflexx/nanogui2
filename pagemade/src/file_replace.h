/*
 * file_replace.h — finish a "write beside, then rename over" save.
 */
#pragma once

#include <string>

/* Flush `tmp` to stable storage and move it over `path`, replacing any
 * existing file.  POSIX: fsync the file, rename (atomic), fsync the
 * directory.  Windows: MoveFileEx with REPLACE_EXISTING | WRITE_THROUGH,
 * retried briefly while a scanner or indexer holds the target — the old
 * file is never deleted first.
 *
 * On failure `tmp` is left in place (it may hold the only copy of the new
 * data) and `why` says what went wrong; the caller decides whether to
 * remove it. */
bool flush_and_replace(const std::string &tmp, const std::string &path, std::string *why);
