# Grouped audio driver

Some games store related tracks in groups and have no standard MP2K SoundInfo block. Tempo tries standard MP2K detection first. The fallback validates the sequence and voice pointers against ROM tables and reads the FIFO timer to determine the playback rate for fixed-pitch samples.

The Windows Qt build and `tas-check` enable this fallback by default. Both 1× audio options must be active. To disable the fallback for a comparison, set `FF_AUDIO_TRACK_GROUPS=0` before launching a new process. Set it to `1` to force detection on other builds that include the Qt implementation.

A loaded header alone does not start a sound. The player waits for a command or a change in track delay. It checks consecutive note and velocity pairs for simultaneous notes. Standard MP2K tracks retain the optional duration parameter. Grouped voices can use a different square-wave decay and gain. The stereo limiter reserves 20% headroom in the grouped mix.

## Verification

Use the [replay checker](../src/platform/qt/TAS.md) with the same game and input file in both runs. Compare a fresh start at 1× with unmodified mGBA, then repeat at 2×, 3× and 4×. Check the idle demo, transitions into a loop and the first sound after changing speed.

Compare the mixed output and the timing of individual effects. For example, two simultaneous bass notes can produce a different chord even when both runs report the same sequence ID and start frame. A zero clip count cannot rule out intersample peaks or a missing instrument.
