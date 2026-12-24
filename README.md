# LiteRec (UNTESTED: never compiled or run)

## Build (pick one)
- **On your PC:** install "Build Tools for Visual Studio" with "Desktop development with C++" (several GB), then double-click `build.bat`.
- **No install:** upload these files (including `.github`) to a GitHub repository, open Actions > build > Run workflow, download the LiteRec artifact.

The result is one portable `LiteRec.exe`. No FFmpeg or installer needed.

## Use
Pick settings, press RECORD or Ctrl+Shift+F9. Files go to Videos as MP4. 30 Mbps is about 230 MB/min; 50 Mbps about 380 MB/min.

## Test before trusting it
1. Record 30 s with desktop audio. Check that picture, sound and cursor are right.
2. Film a stopwatch with a click sound, or clap on mic, to check sync.
3. Compare Minecraft FPS with recording off and on, in both editions.
4. Record 30 minutes. Check dropped frames and end-of-file sync.

"Capture fps" counts screen updates, so it drops on a still screen. "Encode fps" should match your setting.

## Troubleshooting
- Build errors: copy the full output and send it back to me.
- No hardware encoder / software encoder: install the Intel graphics driver from your laptop maker or Intel. Do not use "Microsoft Basic Display Adapter".
- DuplicateOutput failed: close other recorders. On dual-GPU laptops set LiteRec to "Power saving" in Settings > Display > Graphics.
- Dropped frames or game lag: choose 720p, then 45 or 30 FPS, and cap Minecraft at 60.

## Not included
MKV, lossless mode, PCM audio, custom FPS, microphone picker (uses the Windows default), adjustable audio bitrate (fixed 192 kbps AAC), hotkey settings, separate settings screen, GPU usage (use Task Manager).
An MP4 cut off by a crash or power loss will not play.
