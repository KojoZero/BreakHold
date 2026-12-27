# Project BreakHold: Technical Overview

This mod adds rollback netcode to the game on PC, for room and ranked matches where both players run it. Along the way it also fixes two problems in the game's own online lobbies. This page covers those fixes, how input delay and rollback are chosen from your ping, what the two PCs tell each other, what it took to make rollback fast enough, and how spectating works.

The figures were measured on two test PCs. Different hardware will give different numbers.

## The short version

- The unmodified game waits for the other player's input before it runs a frame, and hides the wait with input delay. More ping means more delay.
- With the mod, the game guesses the other player's input and keeps going. If the guess was wrong, it goes back to that frame and replays up to the present with the real input.
- Input delay is 0 frames up to about 67 ms of ping, 1 frame up to about 100 ms, and reaches 4 frames at 200 ms.
- A setting, *rollback mode*, moves the balance: less delay with longer rollbacks, or more delay with shorter ones.
- Both players always get the same input delay. If their rollback modes differ, the match uses the higher one.

## Fixes to the stock game

### Low frame rate in lobbies and matches

From the moment you enter a room, the game checks whether you're on Wi-Fi or a wired connection. It does this every frame, and each check asks Windows for the full list of network adapters twice. Windows is slow to answer, especially on a PC with many adapters, such as virtual ones added by VPN software.

The checks don't stop when a match begins. They run for as long as you're in the room, so the low frame rate lasts through the lobby and the entire match.

| | Game update per frame, outside a room | In a room, stock |
|---|---|---|
| Test PC 1 (13 adapters) | 1.7 ms | 17 ms |
| Test PC 2 | 1.6 ms | 5.3 ms |

A frame at 60 fps lasts 16.7 ms, so on the first PC this check alone was enough to keep the game below 60 fps. Online matches there ran at about 46 to 50 fps.

**Fix:** the mod remembers the answer and refreshes it in the background every 5 seconds. The game no longer waits for it.

### Joining a lobby often got stuck

When a player joins, Steam tells both games that the lobby's player list has changed. If that notice arrives before the game has finished its own joining steps, the game throws it away and never looks again. Steam has both players in the list, but the game still shows the old one, and the lobby stays stuck until someone leaves.

**Fix:** the mod compares Steam's list with the one the game last read. If they still differ after a quarter of a second, it passes the notice to the game again once the game is ready. The game then reads the list itself, and the mod never changes any lobby data. In the test run, the notice was lost in 4 of 6 joins. All 4 recovered, three of them in under 0.4 seconds and the other in 1.3.

## Choosing delay and rollback from ping

Two numbers decide how an online match feels:

- **Delay:** how many frames pass between your button press and your character's response.
- **Rollback:** how many frames the game has to guess ahead, and so how many it may need to replay after a wrong guess.

They trade off against each other. Each frame of delay gives the other player's input one more frame to arrive, so there is one less frame to guess. With *rollback mode* 0 (prioritize responsiveness) the mod aims for **about 3 frames of rollback** and adds delay only when the ping would push it past that. With mode 2 (prioritize fluidity) it aims for **about 2**. Mode 1 (standard, the default) sits in between.

```
frames to cover = ping / 2 / 16.68 + 1

mode 0, prioritize responsiveness:  delay = frames to cover - 3
mode 1, standard (the default):     delay = frames to cover - 2.5
mode 2, prioritize fluidity:        delay = frames to cover - 2

rollback = frames to cover - delay
```

Ping is the round trip in milliseconds, so half of it is the one-way trip. 16.68 ms is the length of one frame. The extra 1 is there because an input is sent one frame after it is read. The delay is rounded to a whole frame and is never below 0.

**Rollback mode 1, standard (the default):**

| Ping (ms) | Delay (frames) | Rollback (frames) | Stock game's delay (frames) |
|---:|---:|---:|---:|
| 25 | 0 | 2 | 2 |
| 50 | 0 | 2 | 2 |
| 75 | 1 | 2 | 3 |
| 100 | 1 | 3 | 3 |
| 125 | 2 | 3 | 4 |
| 150 | 3 | 2 | 5 |
| 175 | 4 | 2 | 6 |
| 200 | 4 | 3 | 6 |

**Rollback mode 0, prioritize responsiveness** (below about 67 ms, the same as standard):

| Ping (ms) | Delay (frames) | Rollback (frames) | Stock game's delay (frames) |
|---:|---:|---:|---:|
| 75 | 0 | 3 | 3 |
| 100 | 1 | 3 | 3 |
| 125 | 2 | 3 | 4 |
| 150 | 2 | 3 | 5 |
| 175 | 3 | 3 | 6 |
| 200 | 4 | 3 | 6 |

**Rollback mode 2, prioritize fluidity** (below about 50 ms, the same as standard):

| Ping (ms) | Delay (frames) | Rollback (frames) | Stock game's delay (frames) |
|---:|---:|---:|---:|
| 75 | 1 | 2 | 3 |
| 100 | 2 | 2 | 3 |
| 125 | 3 | 2 | 4 |
| 150 | 3 | 2 | 5 |
| 175 | 4 | 2 | 6 |
| 200 | 5 | 2 | 6 |

How to read it:

- **Rollback is an estimate for a steady connection,** rounded to whole frames. In matches, the number of frames replayed varies from moment to moment. At about 130 ms the average was 2.3 to 2.9 frames per rollback.
- **Delay steps up at about 67, 100, 133, 167 and 200 ms** in standard (mode 0: 83, 117, 150 and 184 ms; mode 2: 50, 83, 117, 150 and 184 ms). A ping close to one of these can land on either side.
- **Below about 50 ms the setting changes nothing,** because the delay is already at its minimum of 0 frames in every mode. At 0, every frame of the trip is guessed: the controls respond as fast as offline.
- **The stock column is the delay the game starts with,** worked out from its own formula. If the connection gets worse during a match, the stock game can raise its delay, but it never lowers it again.
- **The game never guesses more than 6 frames ahead.** If an input is later than that, for example during a connection spike, the game pauses until it arrives, as the stock game would.

### Responsiveness or smoothness

Less delay means faster controls, but more rollback, so the characters and camera can jump a little when a guess is corrected. More delay means fewer and shorter corrections, so a smoother picture, but slower controls. The default sits between the two.

Players can change it with *rollback mode* in `pbh_rollback.ini`:

```ini
[general]
rollback_mode=1
```

- **0, prioritize responsiveness:** the lowest delay, with up to about 3 frames of rollback. Each step up in delay comes about 17 ms of ping later than with standard.
- **1, standard** (the default): in between, to be more forgiving of slightly unstable connections. With mode 0, a ping just below a step leaves the full 3 frames of rollback, so a little jitter makes for deeper, more visible corrections. Standard adds the next frame of delay about 17 ms of ping earlier, which leaves some room for the ping to vary.
- **2, prioritize fluidity:** each step comes about 33 ms of ping sooner than with mode 0 (prioritize responsiveness), so from roughly 50 ms of ping upward there is about one frame more delay than with mode 0. Each correction then replays about one frame less, so characters jump less when a guess is wrong.

Both players in a match must use the same delay, so the match uses the higher of the two players' modes.

## How the two PCs communicate

The mod sends small messages of its own, 28 bytes each, over the Steam connection the game already has open. They travel on a separate channel that the stock game never reads. The game's own input packets are unchanged.

1. **Handshake.** On meeting in a room or a ranked lobby, each PC sends a hello with its mod protocol and game version. Rollback turns on only if both match. Otherwise the match runs as in the stock game.
2. **Ping measurement.** Once the two players are paired for a match, both PCs ping each other about 7 times a second, for at least 7 seconds. Each takes the middle value (the median) of its most recent pings, so a few spikes don't affect the result. Right after a ranked match is found, the ping can read far too high for a few seconds, so the delay is chosen only once the latest pings agree with the ones before them and with the other PC's.
3. **Input delay.** Each PC also tells the other its *rollback mode*. One PC averages both ping results, applies the formula above with the higher of the two modes and sends the answer to the other. This is repeated for every match, and the delay then stays fixed until that match ends. If no answer arrives within 2 seconds, both use 3 frames.
4. **Pace.** Twice a second, each PC reports how far it is ahead of the other's inputs. This is used for leveling, below.
5. **Sync check.** Twice a second, the PCs compare a fingerprint of the fight: positions, health, moves, round clock and so on. If the fingerprints differ, the game has desynced, and the mod logs the details needed to find out why.

## Rollback leveling

Two PCs never run at exactly the same pace. If one gets a few frames ahead, it has to guess more and takes nearly all the rollbacks, while the other player has a smooth match. In one early test, one PC rolled back more than ten times as often as the other.

Two changes narrowed the gap:

- **The PC in front waits.** When one PC is more than 1.5 frames further ahead than the other, it holds for a single frame, at most once a second (or three times a second if the gap is 3 frames or more).
- **The frame limiter stays on time.** After a rollback the limiter could lose track and let a PC run at up to 62 fps, which pushed it ahead again. Time borrowed for a rollback is now paid back on the following frames.

With both in place, the gap went from 12 to 1 down to 2.4 to 1 in a one-match test. It still varies from match to match, and one PC usually rolls back more. What's left probably comes from wrong guesses rather than pace: if one player changes inputs more often, the other PC has more to correct.

## Making rollback fast enough

To roll back, the mod has to save the state of the game every frame, load an older one, and replay several frames, all within a single 16.7 ms frame. The first version needed about 73 ms just to save.

| | Early version | Now |
|---|---:|---:|
| Saving one frame | 73 ms | about 0.8 ms |
| Loading an older frame | | about 1.6 ms |
| Replaying one frame | 6.7 ms with its save | about 1.6 ms, plus about 1 ms for its save when it needs one |

In two-PC testing, a rollback of 2 frames took 10 to 12 ms on average, counting everything from the load to the end of the live frame. The game held 60 fps: in about 120 rollbacks on each PC, the frame after a rollback was never late. These are the main reasons:

- **Save only what changed.** Windows can report which pages of memory were written since the last save. The mod copies only those, usually a few hundred small pages, instead of tens of megabytes.
- **Save and load in parallel.** When saving, the game's main memory pool is copied on a second thread while the rest, collision data included, is copied on the main one. When loading, it's the other way round for the collision data: it is restored on the second thread while the main pool is restored on the main one. Moving the collision data next to the main pool took about 0.5 ms off every load and about 0.3 ms off every save.
- **Don't save frames that can't be rolled back to.** While replaying, some frames already have both players' real inputs, and every frame before them does too. No later correction can ever go back to them, so their save is skipped. That is about a third of replayed frames, about 1.2 ms each.
- **Check collision objects in one pass.** Each save checks which of the roughly 1,000 collision objects still exist. This used to look each one up separately, with a lock each time. It is now done for all of them at once, under a single lock.
- **Stay ready between rounds.** Rollback is only used during rounds, and the first save of a round used to copy everything from scratch, a hitch of 100 to 200 ms at each round intro. Between rounds, the mod now keeps saving the changed memory each frame, which costs about 1.2 ms. Two preparation steps that walk every tracked object now run in the first frames after the match has loaded. The round intros no longer have the hitch.
- **Skip what doesn't affect the fight.** Replayed frames leave out the secondary physics simulation and a block of interface and system updates. In tests over thousands of frames, skipping them never changed the fighters. Anything that did was left in.
- **Use the idle time.** The game normally spends much of each frame waiting for the next one. Rollback work goes into that wait.
- **Remove a leftover developer check.** The released game still calls a debugging helper at the start of a large number of functions. It does nothing for players and took about 5% of the time in replayed frames, so the mod disables it.

One further step was tried and switched off by default. The frame a rollback goes back to is run again by the game itself, and skipping the same two physics functions there saved about 2 ms per rollback. In testing, though, it caused a desync when it ran on one PC only, and once it made some character models look stretched. It remains available as an experimental development option.

## Keeping side effects under control

Restoring memory is only part of the job, because some things can't simply be undone. If a replayed frame releases a texture, for example, going back can't bring it back. The mod holds such actions until the frame is too old to be rolled back, then carries them out once. Effects, the camera, stage transitions and random numbers each needed similar handling.

Character intros, KOs and results don't use rollback. During those, both players' inputs take effect 6 frames later instead, which avoids stuttering when nobody is fighting.

## Spectators

In the stock game, a spectator's PC runs the match itself, from both players' inputs, which one of the players' PCs sends it every frame. Each spectator follows one of the two players.

Rollback initially broke this. A player's PC sent each frame's inputs as soon as the frame ran, guesses included. When a guess turned out wrong and the frame was replayed, the corrected input was never sent, so the spectator's copy of the match drifted away from the real one after the first wrong guess.

The mod still records each frame's inputs the way the game does, but holds them back until no rollback can go back to that frame, and only then sends them. If a rollback replays a held frame, its inputs are thrown away and recorded again from the replay. Spectators only ever get final inputs:

- **Spectators don't need the mod.** The messages and the spectator's side are unchanged, so an unmodded spectator works too.
- **The players' match doesn't change.** Their inputs, delay and rollback are the same with or without spectators.
- **Spectators see the match about 11 frames (0.18 s) later** than in the stock game. Between rounds, when rollback isn't used, everything held back is sent at once, so the end of a match isn't cut off.
- **Without rollback, nothing changes.** Against an unmodded player, or offline, the stock code runs as it is.

Before it went into the game, the change was tested against a model of the game's sender over about 815,000 frames and 25,000 rollbacks of up to 10 frames. Every stream matched the one a match without rollbacks would give. In the game, matches with a spectator looked right to the spectator.

## Current limits

- **Desyncs are rare but not solved.** In an early test of a long lobby session, a few rounds had the fighters' positions drift very slightly apart between the PCs. The inputs, health and round results stayed the same. The cause is still being looked for.
