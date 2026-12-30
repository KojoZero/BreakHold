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
| `src/` | The mod DLL, built as a `dxgi.dll` proxy |
| `tools/` | `dump_diff.py` (compares state dumps to find desyncs), `pe_info.py` (prints an exe's sections and imports), `bh_rollback.dev.ini` (development settings) |
| `third_party/` | MinHook, the hooking library, included as source files |

## Building

Requires Visual Studio 2022 (x64 toolchain) and CMake ≥ 3.24.

```powershell
cmake -S . -B build -A x64 -DGAME_DIR="<steam>/steamapps/common/<game folder>"
cmake --build build --config RelWithDebInfo
```

Output: `build/RelWithDebInfo/dxgi.dll`. With `GAME_DIR` set, the build also copies it (and its `.pdb`) into the game
folder, and copies the game folder's `bh_rollback.ini` over `tools/bh_rollback.dev.ini`, so the tracked dev settings
follow what you test with. Put a copy of `tools/bh_rollback.dev.ini` in the game folder as `bh_rollback.ini` before
the first build, or the player ini there will replace it.

## Installing

Copy all files of the package (`build/package`, see below) next to the game's exe. Both players need the same version.

- `dxgi.dll`: the mod. The game imports dxgi, so Windows loads ours from the game folder; it forwards to the real System32 copy. It hides itself from a module-list walk in-process (`src/core/module_hide.cpp`), so there is no separate loader or hider to ship.
- `BreakHold_LICENSE.txt`, `BreakHold_THIRD_PARTY_NOTICES.txt`: the license texts (GPL-3.0-or-later for the mod, and the third-party licenses), which must ship with the binaries.
- `bh_rollback.ini`: player settings (optional; the mod runs without it). `[general] rollback_mode` balances input
  delay and rollback: `0` prioritizes responsiveness, `1` is standard (the default), `2` prioritizes fluidity (slightly
  more delay, shorter rollbacks). A match uses the higher of the two players' values.

Development settings:

- `[general] debug=1` in `bh_rollback.ini` (not in the shipped file) turns on development mode. Off, the mod only logs crashes, connections and desyncs, and the test hotkeys don't work.

Output goes to `<game folder>\bh_rollback\`. With `debug=0`, `bh_rollback.log` is the only file written; at startup, a log over 8 MB is cut to its newest 4 MB.

To uninstall, delete these files and the `bh_rollback\` folder.

To make the package: `cmake --build build --config RelWithDebInfo --target package_mod`.
