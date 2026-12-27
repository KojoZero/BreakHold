#pragma once
#include <cstdarg>
#include <filesystem>

namespace rb::log {
// Opens `file` for appending, with a separator line per run. With `console`, also opens a console window. With `one_file` (player
// mode) no other file is ever written: a log over 20 MB is cut to its newest 10 MB in place.
void init(const std::filesystem::path& file, bool console, bool one_file);
void shutdown();
// false: flush the file and print to the console on every line, under the log lock (the behaviour before
// 2026-12-17; ini [debug] log_buffered=0, to test whether a freeze depends on the timing).
void set_buffered(bool on);
// true (player build): the file only gets the lines that matter for crashes, connections and desyncs; the rest goes to a
// memory buffer (the last ~512 KB) that is written out in front of a crash or DESYNC line.
void set_short(bool on);
void write(const char* fmt, ...);
}  // namespace rb::log

#define RB_LOG(...) ::rb::log::write(__VA_ARGS__)
