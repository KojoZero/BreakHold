# Project BreakHold

A research project to add GGPO-style rollback netcode to the game (PC/Steam, x64) by reverse engineering the game and injecting a hook DLL.

This mod is unofficial. It only changes matches between players who both run it; against a player without it, the game stays stock.

## Layout

| Path | Purpose |
|---|---|
| `docs/ROADMAP.md` | Phased plan and exit criteria for each phase |
| `docs/TECHNICAL_OVERVIEW.md` | How the mod works, for readers: stock-game fixes, delay and rollback by ping, optimizations |
| `docs/notes/` | Findings: addresses, structs, function names (one topic per file) |
| `re/ghidra/` | Exported Ghidra scripts / symbol maps (not the project DB itself) |
| `re/cheatengine/` | `.CT` tables for live memory exploration |
| `re/x64dbg/` | Debugger databases / breakpoint lists |
| `src/` | The mod DLL, built as a `dinput8.dll` proxy |
| `tools/` | Helper scripts (state diffing, signature scanning, etc.) |
| `third_party/` | Vendored deps (MinHook, GGPO/GekkoNet) as git submodules |

Game binaries, dumps and save files are **never** committed (see `.gitignore`).

## Building

Requires Visual Studio 2022 (x64 toolchain) and CMake ≥ 3.24.

```powershell
cmake -S . -B build -A x64 -DGAME_DIR="<steam>/steamapps/common/<game folder>"
cmake --build build --config RelWithDebInfo
```

Output: `build/RelWithDebInfo/dinput8.dll`. With `GAME_DIR` set, the build also copies it (and its `.pdb`) into the game folder.

## Installing

Copy all files of the package (`build/package`, see below) next to the game's exe. Both players need the same version.

- `dinput8.dll`: the mod. The game imports dinput8, so Windows loads ours from the game folder; it forwards to the real System32 copy.
- `module_hide.asi`, `module_hide.json`, `winmm.dll`: loader files shipped with the mod.
- `pbh_rollback.ini`: player settings (optional; the mod runs without it). `[general] prioritize_fluidity=1` adds a little
  input delay for shorter rollbacks; it applies to a match if either player has it on.

Development settings, in `build/package_ini`:

- `[general] debug=1` in `pbh_rollback.ini` (not in the shipped file) turns on development mode. Off, the mod only logs crashes, connections and desyncs, and the test hotkeys don't work.
- `pbh_rollback_debug.ini`: the development settings, only read in development mode.

Output goes to `<game folder>\pbh_rollback\` (`pbh_rollback.log`; over 20 MB it's cut to its newest 10 MB). With `debug=0` the log is the only file written.

To uninstall, delete these files and the `pbh_rollback\` folder.

To make the package: `cmake --build build --config RelWithDebInfo --target package_mod`.

## Version pinning

All addresses in `docs/notes` are only valid for one game build. Record the exe hash in `docs/notes/00-game-build.md` and prefer byte-pattern signatures over hardcoded RVAs.
