# Project BreakHold: developer notes

For players: see [README.md](README.md).

A research project to add GGPO-style rollback netcode to the game (PC/Steam, x64) by reverse engineering the game and injecting a hook DLL.

This mod is unofficial. It only changes matches between players who both run it; against a player without it, the game stays stock.

## Layout

| Path | Purpose |
|---|---|
| `re/ghidra/` | Exported Ghidra scripts / symbol maps (not the project DB itself) |
| `re/cheatengine/` | `.CT` tables for live memory exploration |
| `re/x64dbg/` | Debugger databases / breakpoint lists |
| `src/` | The mod DLL, built as a `dinput8.dll` proxy |
| `tools/` | `dump_diff.py` (compares state dumps to find desyncs), `pe_info.py` (prints an exe's sections and imports), `pbh_rollback.dev.ini` (development settings) |
| `third_party/` | MinHook, the hooking library, included as source files |

## Building

Requires Visual Studio 2022 (x64 toolchain) and CMake ≥ 3.24.

```powershell
cmake -S . -B build -A x64 -DGAME_DIR="<steam>/steamapps/common/<game folder>"
cmake --build build --config RelWithDebInfo
```

Output: `build/RelWithDebInfo/dinput8.dll`. With `GAME_DIR` set, the build also copies it (and its `.pdb`) into the game
folder, and copies the game folder's `pbh_rollback.ini` over `tools/pbh_rollback.dev.ini`, so the tracked dev settings
follow what you test with. Put a copy of `tools/pbh_rollback.dev.ini` in the game folder as `pbh_rollback.ini` before
the first build, or the player ini there will replace it.

## Installing

Copy all files of the package (`build/package`, see below) next to the game's exe. Both players need the same version.

- `dinput8.dll`: the mod. The game imports dinput8, so Windows loads ours from the game folder; it forwards to the real System32 copy.
- `module_hide.asi`, `module_hide.json`, `winmm.dll`: loader files shipped with the mod.
- `BreakHold_LICENSE.txt`, `BreakHold_THIRD_PARTY_NOTICES.txt`: the license texts (GPL-3.0-or-later for the mod, and the third-party licenses), which must ship with the binaries.
- `pbh_rollback.ini`: player settings (optional; the mod runs without it). `[general] rollback_mode` balances input
  delay and rollback: `0` prioritizes responsiveness, `1` is standard (the default), `2` prioritizes fluidity (slightly
  more delay, shorter rollbacks). A match uses the higher of the two players' values.

Development settings:

- `[general] debug=1` in `pbh_rollback.ini` (not in the shipped file) turns on development mode. Off, the mod only logs crashes, connections and desyncs, and the test hotkeys don't work.

Output goes to `<game folder>\pbh_rollback\`. With `debug=0`, `pbh_rollback.log` is the only file written; at startup, a log over 8 MB is cut to its newest 4 MB.

To uninstall, delete these files and the `pbh_rollback\` folder.

To make the package: `cmake --build build --config RelWithDebInfo --target package_mod`.
