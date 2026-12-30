<div align="center">

# Project BreakHold

**Rollback netcode for the game's online matches, in rooms and ranked, between players who both have the mod installed.**

[![Latest release](https://img.shields.io/github/v/release/KojoZero/BreakHold?label=beta&include_prereleases)](https://github.com/KojoZero/BreakHold/releases/latest)
[![public-ci](https://img.shields.io/github/actions/workflow/status/KojoZero/Project-BreakHold-Release-Source/build.yml?branch=main&label=public-ci)](https://github.com/KojoZero/Project-BreakHold-Release-Source/actions/workflows/build.yml)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](https://github.com/KojoZero/Project-BreakHold-Release-Source/blob/main/LICENSE)
![Platform](https://img.shields.io/badge/platform-Windows-0078D6)

[Download](https://github.com/KojoZero/BreakHold/releases/latest) ·
[Install](#install) ·
[Settings](#settings) ·
[Known issues](#known-issues) ·
[Report a problem](#reporting-a-problem)

</div>

> [!IMPORTANT]
> **This is an unofficial fan project.** It is not affiliated with, endorsed by, or supported by the game's developer or publisher.
> **This project ships no game files or assets.** You need your own legally owned copy of the game. It doesn't modify or bypass the game's copy protection, and it doesn't change any of the game's files.
> This mod only works with other modded players: against a player without the mod, the match runs exactly the same as
> the stock game. It's designed to have no effect on the competitive integrity of ranked matches.
> **Use it at your own risk.** Using mods online may go against the game's terms of service.

> [!NOTE]
> **The mod is in beta.** Expect bugs and glitches, and don't expect full stability yet. It's still in progress and
> needs much more testing on a wide range of hardware and connections. Crash and desync reports help a lot.

## About

The stock game uses delay-based netcode. This mod replaces it with rollback netcode.

- **Input delay is much lower.** It's 0 frames up to about 67 ms of ping (see [Input delay by ping](#input-delay-by-ping)).
- **The delay is picked from your ping automatically,** and both players always get the same delay.

For how it works, see the [technical overview](docs/TECHNICAL_OVERVIEW.md).

## Features

| Feature | What it does |
| --- | --- |
| Rollback netcode | The stock game waits for your opponent's input before showing each frame, so it adds input delay to cope with the lag. With Rollback, the game can now lag behind the opponent's inputs, but now has to quickly catch up every time. The lag now influences the intensity of the visual glitches, input delay can reduce them. |
| Extreme delay mitigation | If a ping spike set the input delay above 6 frames, the mod tests the ping again to try to set a lower delay. If the ping was tested while the match loaded, it applies the new delay on the first round start. If it was tested during a round, it applies the new delay on the next round start. The delay is only ever lowered this way, never raised. |
| Netcode label in ranked | When an opponent is found, *(Rollback)* or *(Delay)* is shown next to the connection quality, right before you choose to accept or decline the match. |
| Automatic update check | The title menu shows whether a newer version is out, or whether the update server couldn't be reached. The mod only checks: it never downloads or installs anything. |
| Voice chat controls | Your microphone is **now** muted upon joining a lobby. **LB** toggles voice chat, **RB** toggles mic. |
| Low online frame rate fix | From the moment you enter a room, the stock game asks Windows for your network adapters twice per frame, which drags the frame rate down for the whole time you're online, matches included. The mod keeps the answer and refreshes it in the background. |
| Infinite joining lobby fix | When someone joins, the game sometimes misses Steam's notice and keeps showing the old player list until someone leaves. The mod passes the notice to the game again once the game is ready. |

## Install

1. Download the latest `.zip` from the [releases page](https://github.com/KojoZero/BreakHold/releases/latest).
2. In Steam, right-click the game and choose **Manage** > **Browse local files**. This opens the game folder.
3. Extract the zip, then copy every extracted file into the game folder. The files must sit directly in the game folder, not in a subfolder. The mod is the single `dxgi.dll`; there is no separate loader to install.

**To uninstall,** delete `dxgi.dll`, `bh_rollback.ini`, `BreakHold_LICENSE.txt` and `BreakHold_THIRD_PARTY_NOTICES.txt` from the game folder, along with the `bh_rollback` folder (the mod's log). If you're replacing an older BreakHold build, also delete any files that build installed but this one doesn't.

## Settings

`bh_rollback.ini` has one setting, **rollback mode**, which balances input delay against rollback:

```ini
[general]
rollback_mode=1
```

| Value | Mode | What it does |
| --- | --- | --- |
| `0` | Prioritize responsiveness | The lowest input delay, with up to about 3 frames of rollback. |
| `1` | Standard (the default) | Adds a frame of delay about 17 ms of ping sooner than `0`, which leaves more room for an unstable connection. |
| `2` | Prioritize fluidity | Slightly more input delay, so corrections are a frame shorter and characters "teleport" less when a guess is wrong. |

Both players must use the same delay, so a match uses the higher of the two players' modes. Below about 50 ms of ping, the setting makes no difference.

## Known issues

| Issue | Details |
| --- | --- |
| Long lobby sessions can crash | Usually after about 12 or more matches in a row, while a match loads. |
| Characters sometimes flicker | Rarely, a character's model stretches across the screen for a moment. |
| Sometimes crashes on startup | The game can crash while it starts. Starting it again works. |

## Stock game issues

These happen in the game without the mod too.

| Issue | Details |
| --- | --- |
| Lips don't move in cutscenes | With no sound output device enabled in Windows, characters' lips stop moving during the entrance and fight-over cutscenes. The game syncs the lips to the voice playing on the sound device. |
| Matches can desync | Online matches sometimes go out of sync, so the two players see different things happen. The stock netcode desyncs too, so not every desync is caused by the mod. |

## Reporting a problem

The mod writes a log to `bh_rollback\bh_rollback.log` in the game folder and keeps the last few sessions. Send it right after a crash or a freeze.

To report a problem, open an issue on [GitHub](https://github.com/KojoZero/BreakHold/issues) and attach the log.

## Safety

> [!WARNING]
> **Only put DLL files from sources you trust in the game folder.** A DLL there runs with the same access as the game.
>
> **Check your download.** Compare its SHA-256 with the one listed on the release page. If they match, you have the right file.

## More information

### Input delay by ping

Standard rollback mode, on a steady connection. *Rollback* is how many frames the game may have to guess and replay.

| Ping (ms) | Delay with the mod (frames) | Rollback (frames) | Stock game's delay (frames) |
| ---: | ---: | ---: | ---: |
| 25 | 0 | 2 | 2 |
| 50 | 0 | 2 | 2 |
| 75 | 1 | 2 | 3 |
| 100 | 1 | 3 | 3 |
| 125 | 2 | 3 | 4 |
| 150 | 3 | 2 | 5 |
| 175 | 4 | 2 | 6 |
| 200 | 4 | 3 | 6 |

The "Stock game's delay" column applies only to the stock game, without this mod: it is the delay the stock game starts a match with, for a steady ping. On slower connections, the game's ping readings tend to jump around, and the stock game raises its delay whenever the ping goes up but never lowers it again, so in practice it often ends up higher than this table shows.

## AI usage disclosure

This project uses large language models and AI coding agents extensively for code, reverse-engineering analysis, debugging, tests and documentation.

## Credits and licenses

- **[MinHook](https://github.com/TsudaKageyu/minhook)** (built into `dxgi.dll`) by Tsuda Kageyu, BSD 2-Clause License
- **[REDELBE's Last Raikiri](https://github.com/2023PerfectDark/REDELBE-s-Last-Raikiri)** by 2023PerfectDark

MinHook's full license text is in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) (`BreakHold_THIRD_PARTY_NOTICES.txt` in the download).

## License

Copyright (C) 2026 Project BreakHold contributors

BreakHold is free software: you can redistribute it and/or modify it under the terms of the [GNU General Public License](LICENSE) as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version (GPL-3.0-or-later). It is distributed WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

The license covers this project's own code only, not the game or the third-party parts above, which keep their own licenses.
