#pragma once
#include <windows.h>

#include <filesystem>
#include <string>

namespace rb::config {
// Call once from DllMain with our own module handle.
void init(HMODULE self);

// Folder our DLL lives in (the game folder when installed as dinput8.dll).
const std::filesystem::path& module_dir();

// <module_dir>\pbh_rollback\: logs, dumps and other output. Created on first use.
const std::filesystem::path& data_dir();

// Debug mode: pbh_rollback.ini has [general] debug=1. Off (also without an ini) is the player build's behaviour: every
// [debug] key is ignored, so all players run with the same built-in defaults, the dev hotkeys are off and the log
// is short (log::set_short). A setting rollback depends on must therefore be right as the code's default.
bool debug();

// Reads a key once (cached; ini edits need a restart). [debug] keys come from pbh_rollback_debug.ini, else from
// pbh_rollback.ini, and only in debug mode. Missing file or key returns `fallback`.
int get_int(const wchar_t* section, const wchar_t* key, int fallback);
std::wstring get_string(const wchar_t* section, const wchar_t* key, const wchar_t* fallback);  // not cached
}  // namespace rb::config
