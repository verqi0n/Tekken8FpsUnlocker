// Tiny thread-safe log file writer.
#pragma once

namespace logx {

// Opens (truncates) the log file. Safe to call once at startup.
void Open(const wchar_t* path);

// printf-style line; a timestamp and a newline are added automatically.
void Write(const char* fmt, ...);

}  // namespace logx
