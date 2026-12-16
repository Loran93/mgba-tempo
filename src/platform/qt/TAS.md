# Replaying GBA audio tests

Use **Tools → TAS (GBA) → Record TAS** with the game loaded, play the scene and choose **Stop TAS**. Recording ends at 216,000 frames at the latest. The file is written when recording stops. Use **Play TAS** with the same ROM revision, BIOS and emulator build. You can change speed during playback.

The `.fftas` format stores the initial state, save data and ten GBA buttons per frame. It can contain private information such as player names. Use trusted replays and back up your saves. Recording can update the game's normal save. Playback uses a temporary copy. Speed changes, cheats, link play and external sensors are outside the format.

The player compares VRAM, palette and OAM every 300 frames and on the last frame. Playback stops at the first mismatch. A matching checkpoint only verifies those video buffers. Audio needs a separate comparison.

## Command-line checks

From the Windows package directory, open PowerShell and run the same replay at each speed. Use a fresh output name for every PCM capture.

```powershell
1..4 | ForEach-Object {
    .\tas-check.exe game.gba scene.fftas $_ --native "native-$_.pcm" > "mix-$_.csv"
}
```

`--native` saves interleaved stereo PCM before the replacement mix, signed 16-bit little-endian at 48 kHz. During fast-forward this intermediate signal may already have native voices removed. The CSV measures the mixed buffer and includes sequence starts, peak, RMS, full-scale sample count and checkpoint status. Compare the same scene with unmodified mGBA at 1×. Counts alone cannot establish pitch or timbre accuracy.

For an A/B test, set one variable in a fresh process, repeat the same inputs and remove the variable afterwards.

| Variable | Change |
| --- | --- |
| `FF_AUDIO_DISABLE_LONG_REPEAT=1` | Bypass the experimental filter for repeated long effects. |
| `FF_AUDIO_LEGACY_BURSTS=1` | Use the previous timing for rapid sequences. |
| `FF_AUDIO_JINGLE_PRIORITY=0` | Disable priority handling for overlapping fanfares. |
| `FF_AUDIO_TRACK_GROUPS=0` | Disable the [grouped driver](../../../tools/track-groups.md). |

The [long-effect comparison](../../../tools/tas-long-effects.py) and [short-clip comparison](../../../tools/tas-effects.py) use Python 3 and a local copy of `tas-check.exe`.

## Scripted input

```powershell
.\tas-check.exe --record game.gba state.ss1 keys.bin new.fftas > capture.csv
```

Each frame is one little-endian 16-bit word. Bits 0 to 9 are A, B, Select, Start, Right, Left, Up, Down, R and L. The output replay must be a new file.
