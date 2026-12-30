# ARIB caption regression

LAV Splitter exposes FFmpeg ARIB caption packets as DirectShow `MEDIATYPE_Subtitle` with
subtype `{7524A2C6-EBA4-45E0-8A5D-350BE431187C}` and `FORMAT_SubtitleInfo`.
A compatible player such as PotPlayer handles the original STD-B24 controls, text and graphics.
No caption decoder or font installation is required in the splitter.

Default mode considers broadcast captions after the existing default and forced selections
when no subtitle language is specified. A specified language, forced-only mode, disabled
subtitles and advanced selection keep their usual meaning. The first language announced
in a valid management group can fill in missing language metadata.

On seekable local MPEG-TS files a separate, file-only FFmpeg reader looks for a management
group and the current statement on the selected PID. A subtitle PES can be stored before
the video seek position even when its presentation time is later. Such packets retain
their original timestamps and bytes, with file offsets used to avoid duplicate delivery.
A subtitle at or beyond an explicit segment stop is discarded without ending video early.

Only the recovery copy of a timed statement gets a shorter terminal TIME sequence and
a new CRC. The resolution is 100 ms. Untimed cues retain their original bytes, so their
display and expiry depend on the player and subsequent packets. Recovery uses the first
announced language within a PID and supports complete single groups. Linked groups,
incremental screens, external glyph history and nonterminal timing sequences may need
further data during playback.

The backward search expands from 8 to 512 MiB, joining ranges only at matching management
groups. Seeks start with a one-second deadline. If a previous range supplied a management
group to join against, entering the 320 MiB or 512 MiB range adds 500 ms each, up to two
seconds total. The byte budget stays at 544 MiB. Language detection is limited to 32 MiB
and 250 ms. The queue for early PES packets is limited
to five seconds of lead, 256 samples and 1 MiB. Live, network and unrelated custom readers
use normal packet delivery.

## Running the tests

Build the Release splitter and DirectShow base classes first. Run these commands from the
repository root in the matching Visual Studio Native Tools prompt. The script builds both
tests and runs the standalone parser checks. The graph test loads the specified filter
directly and uses runtime settings. It does not register filters or change player settings.

```bat
tests\arib\build.cmd
bin_build\arib\x64\graph-regression.exe bin_x64\LAVSplitter.ax "D:\samples\NHK.ts"
```

For a Win32 build, use the x86 prompt and substitute `bin_build\arib\x86` and `bin_Win32`.
The graph test needs the external NHK BS recording of The Covers from 2026-12-27 at 18:45
(5,878,069,664 bytes, service 101, ARIB PID 0x130). The fixture is not distributed here.
Use the original transport stream. Remuxing or trimming can invalidate the expected times.

| Check | Expected result |
| --- | --- |
| Track enumeration and selection | Japanese LCID, `jpn`, `ARIB`, native subtype, language preferences including empty tokens, forced-only, disabled and advanced modes |
| Seek to 01:55 | No text from the expired 01:47.413 screen |
| Seek to 02:05 | Management followed by the 02:03.896 dialogue near segment start |
| Seek to 05:15 and 33:50 | Long untimed notes recovered with their original CRC |
| Seek just before 02:03.896, 02:13.172, 25:26.397 and 28:20.121 | Early PES packets arrive once, with their original timestamps and CRCs |
| Stop before or at the next caption | Video is delivered and the next caption is excluded |
| Play through 25:26.397 | Original 136.3 s music cue and original CRC |
| Seek to 26:30 and 27:41 | Same cue with 72.7 s and 1.7 s left |
| Disable and re-enable during playback | No packets while disabled, new segment at the current video sample |
| Reject a type at QueryAccept or ReceiveConnection | Switch fails, previous selection and connection remain usable, retry succeeds |
| Disable on an ARIB-only renderer | Retain the connection, send no samples, re-enable normally |
| Delegate the switch and interrupt the first sample | A seek retries the type change, switching off during delivery completes without deadlock |
| Repeat the earlier seek to 26:28 | First request takes effect, 74.7 s left |

The graph uses a compressed-video sink to report playback position and inspects the subtitle
samples, timestamps and CRCs. Check actual rendering separately in a player with ARIB support.
