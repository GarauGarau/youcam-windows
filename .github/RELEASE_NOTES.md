Fork of [antirez/youcam](https://github.com/antirez/youcam), adapted for Windows 11 x64. MIT license.

Download **YouCam.exe** below and run it. No installation needed. The ZIP also includes the README and license.

Version 2.1.5 fixes crackling caused by fluctuating microphone packet timestamps.
It preserves consecutive samples and compensates gradually for clock drift in both
the WAV master and MP4 audio.

- Native C++ screen and webcam recording, with no additional runtime to install.
- Screen, area, window with optional webcam overlay, webcam only, and full-screen camera stage.
- Webcam cropping, shadows and an animated stage background.
- Frame-driven webcam preview and full-resolution 30 fps MP4 recording.
- Microphone and optional PC playback audio synchronized across pauses and device clock drift.
- Lossless float32 WAV master alongside each recording with audio. Microphone-only recordings retain the native channels and sample rate.
- WASAPI RAW capture where available, unclipped software gain, and 192 kb/s AAC in the MP4.
- Choose any available webcam; the app remembers your choice without preferring a brand.
- YC application icon with a transparent background, including the window and system tray icons.

Videos are saved to your Desktop. Enable **Record PC audio (default output)** to include computer playback. Windows N may need the Media Feature Pack.
