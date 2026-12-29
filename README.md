<img src="res/tempo-splash.png" width="240" alt="mGBA Tempo">

# mGBA Tempo

An experimental fork of [mGBA](https://mgba.io/) for playing Game Boy Advance games at **2×, 3× or 4×** while keeping the music and sound effects close to their original pitch and tempo.

[Public Beta 2 for Windows x64](https://github.com/Loran93/mgba-tempo/releases/tag/v0.1.0-beta.2) · [Build instructions](doc/tempo/build.md) · [Recording a test case](src/platform/qt/TAS.md)

## Getting started

1. Extract the entire Windows ZIP to a writable folder. Back up your saves before testing.
2. Run **mGBA Tempo.exe** and open your GBA game.
3. Choose **Emulation → Fast forward speed**. Hold **Tab** to speed up or press **Shift+Tab** to toggle fast-forward.

Under **Audio/Video**, leave **Keep music at 1×** and **Keep sound effects at 1×** enabled. Both are on by default. **Pause fast forward during cutscenes** is optional and off by default.

## How it works

The emulator still runs the game at the selected speed. For supported versions of the MP2K sound driver, Tempo reads the active music players and tracks in emulated memory. A second sequencer plays the notes and samples using the audio output clock. The ROM stays unchanged.

This works particularly well for a song that keeps playing while you walk across a map. A battle is harder. At 4×, hits spaced a second apart in the game arrive just 250 ms apart. Playing each effect for its full duration would quickly fill the mix. Tempo limits some rapid repeats and fades older sounds when a new one takes priority.

Starting a game at 1× uses native audio. When you release fast-forward, the current song can stay on the reconstructed player until a track change to avoid jumping to a different part of the song.

Sword of Mana uses a different sound driver. Tempo watches its command queue and runs a second GBA instance at normal speed to play the music and effects together. Both 1× options must be enabled. Switching back to normal speed returns to the audio of the current game frame, so the music can jump. This mode uses extra CPU time.

## What to listen for

| Game tested | Current limitations |
| --- | --- |
| Pokémon Ruby | Short fanfares can overlap or fade early. Repeated parts of long battle effects can play closer together. |
| Golden Sun | The repeat filter changes the spacing of thunder. Continuous noise such as rain can still sound different. |
| Breath of Fire | Closely spaced hits are useful for checking whether the repeat filter drops an attack. |
| Sword of Mana | Rapid effects can merge. Music and effects share a mixer, so the separate effects level has no effect in this mode. |
| Metroid Fusion | The [grouped driver](tools/track-groups.md) is experimental. Instrument envelopes and the balance between music and effects can differ from 1×. |

Compatibility depends on the sound driver. Games that use an unsupported driver or stream pre-mixed audio can still sound sped up. If an effect gets lost at 4×, try the same scene at 2× and compare it with normal playback.

For a bug report, include the game region and revision, the speed and the steps to reproduce the sound. Mention whether you switched speeds or loaded a state. Please keep ROMs and personal save data out of public reports.

## Credits and license

Tempo builds on [FF-Audio1x](https://github.com/emu-bgm1x/ff-audio1x) by **emu-bgm1x**. The starting point was [their mGBA audio branch at f144411](https://github.com/emu-bgm1x/mgba/commit/f144411a3c8dbaee5f0cea76e5ee7ff94a790396).

Thanks to **Jeffrey Pfau** and the [mGBA contributors](https://github.com/mgba-emu/mgba) for the emulator. The Tempo artwork adapts the mGBA icon. This is an independent fork. I used AI tools extensively during development and testing.

mGBA Tempo is distributed under the [Mozilla Public License 2.0](LICENSE). See the [original mGBA README](README.upstream.md) for upstream documentation and third-party credits. The Windows package includes dependency notices in `licenses/`.
