# YouCam for Windows

Fork of [antirez/youcam](https://github.com/antirez/youcam), adapted for **Windows 11 x64**. Floating webcam and screen recorder. [MIT license](LICENSE).

## Download

[**Download YouCam.exe**](https://github.com/GarauGarau/youcam-windows/releases/latest/download/YouCam.exe) and run it. No installation needed.

## Changes and additions

- Rewritten in C++ using native Windows APIs.
- Record a screen, an area, a window with an optional webcam overlay, or the webcam alone.
- Vertical camera recording with a plain portrait preview and optional frame crop.
- Full-resolution capture and MP4 recording at a constant 30 fps.
- Webcam cropping, rounded corners and shadows.
- Full-screen camera stage with an animated background.
- Borderless full-screen webcam recording, with no frame, shadow or background.
- Microphone selection, volume control and pause/resume.
- Optional PC playback audio, independently selectable from the microphone.
- Float32 WAV audio alongside each MP4, preserving native rate and channels in microphone-only mode.

## Use

Choose your webcam from **Camera…**. Your choice is remembered; no brand is preferred.

Drag to move, scroll to resize, double-click to crop. Right-click for settings. Choose **Recording source** and **Audio input**, then record. Videos are saved to your Desktop.

Choose **Recording source → Full-screen webcam (no frame/background)** to fill the screen
with the webcam alone. It preserves proportions and center-crops the edges when the camera
and monitor have different aspect ratios; there are no borders, shadows, backgrounds or black
bands. The MP4 matches this view at the monitor's physical resolution. Mirror and crop still
work. **Camera only (full frame)** instead saves the complete sensor image at native resolution.
The existing **Camera stage (animated background)** remains available, with its own size setting.

Enable **Record PC audio (default output)** in the recording panel or **Audio input** to include
sound played through the default Windows output device selected when recording starts. This
works with every recording source and captures that output's audio, including other apps when
recording a single window. Select a microphone to record both, or **Microphone off** for PC audio
only. To record silent video, turn both off. PC audio defaults to off and your choice is remembered.
Choose audio sources before recording; they are locked until the current file is saved. If a device
is disconnected, the recording stops with an error and saves the material already received.

- **F11 / Esc:** open the last full-screen camera style / close it.
- **Ctrl+Alt+Shift+R:** start / stop recording.
- **Ctrl+Alt+Shift+P:** pause / resume.

For a physically rotated camera such as an OBSBOT, choose **Recording source → Vertical camera (video + audio + WAV)**.
Turn the camera before starting: a landscape stream is rotated 90° clockwise at full resolution
(for example, 3840 × 2160 becomes 2160 × 3840); a native portrait stream keeps its orientation.
If the picture is upside down, right-click and choose **Flip vertical camera 180°**.
Double-click to crop the upright frame, then **Apply crop**; **Full frame** restores it.
The preview follows the crop's proportions. This mode records only the camera pixels, with no
mirroring, shapes, borders or background. Its crop is remembered separately from the other camera modes.
Select your microphone in **Audio input** to save an MP4 with audio and the matching uncompressed
float32 WAV on the Desktop. **Microphone off** with PC audio off saves only the video. Rotate and crop before recording;
if the camera changes stream dimensions during recording, the current video is saved and a new recording is needed.

## Audio for editing

With either audio source enabled, recording creates two files with the same name on your Desktop:

- **MP4**: video with AAC audio at 192 kb/s for playback.
- **WAV**: the lossless audio master for Fast Audio or your editor. Align it with the start of the video, and mute the MP4's audio to avoid doubling it. Start delays, pauses and the final duration are handled automatically.

Microphone-only capture uses the endpoint's native format and requests WASAPI RAW mode to bypass optional Windows speech effects. If RAW is unavailable, the endpoint's normal shared mode is used. All input channels remain separate in the WAV; MP4 audio is converted to mono/stereo and 44.1/48 kHz as needed for AAC compatibility. No denoising, EQ, compressor or gate is applied by YouCam.

With PC audio enabled, Windows converts
the selected inputs to 48 kHz stereo float using its high-quality sample-rate converter. Both the
MP4 and float32 WAV contain the same stereo mix, aligned by capture timestamps. When both inputs
are enabled, each is mixed at half amplitude (about −6 dB) to leave room for their sum; PC-only
audio retains its level. The gain slider controls only the microphone. The mixed WAV does not
contain separate editable source tracks. Quiet PC output, startup delays and pauses retain their
correct position on the recording timeline.

The WAV stores 32-bit floating point samples, preserving the microphone's available precision and software gain headroom. This does not turn a 16/24-bit microphone into a 32-bit ADC or repair clipping in the transmitter. At 48 kHz stereo it uses about 1.38 GB/hour; recordings beyond 4 GB use RF64. Keep the microphone gain low enough to avoid hardware overload and do voice processing in Fast Audio.

For a DJI Mic Mini, use its USB receiver. The connected receiver tested at 48 kHz / 24-bit stereo; RAW capture exposed 48 kHz stereo float and retained detail below the 16-bit level. Receiver noise cancellation and gain settings remain hardware settings; YouCam does not change them.

Version 2.1.2 records the screen/area webcam directly from camera frames, at its
physical preview position and original capture time. The visible preview is
excluded from screen capture while recording, avoiding a second trip through
the desktop compositor. Screen images also retain their capture timestamps.

Version 2.1.3 drives the preview from arriving camera frames. Screen motion
continues at the recording cadence between webcam frames. On cameras that
support it, YouCam requests a constant frame rate while auto-exposure is active
and restores the previous exposure-priority setting when the camera closes.
In low light this can produce a darker image. Resolution and the 30 fps MP4
format are preserved. On AMD display driver 32.0.22024.19001, YouCam skips the
H.264 hardware encoder that crashed during recording and tries software H.264.

Version 2.1.4 uses the same sample timeline for MP4 audio and the WAV master.
Microphone packets keep their capture times even when the device clock runs
fast or slow. Overlapping samples are trimmed and sub-millisecond gaps are
interpolated between adjacent samples. Startup delays and missing packets of
1 ms or more produce timed silence. The microphone-only WAV retains the native
sample rate, channels and float32 precision.
Packets and pictures captured immediately before Pause or Stop can arrive up
to 250 ms later and still land at the correct position. The final video frame
covers the last recorded audio sample.

Version 2.1.5 fixes crackling when a microphone delivers consecutive samples
with uneven packet timestamps. YouCam keeps these packets together and adjusts
gradually for sustained clock drift to keep the WAV and MP4 in sync with video.
Missing packets and idle PC playback retain their place on the timeline.

## Build

Install Microsoft C++ Build Tools with the Windows SDK and CMake. From a Developer Command Prompt:

```bat
build.cmd
test.cmd
```

Output: `build\Release\YouCam.exe`. Windows N may need the Media Feature Pack.

For a local hardware cadence check, run `build\Release\camera_check.exe "OBSBOT"`
with all or part of the camera name. `build\Release\app_tests.exe --live-recording "OBSBOT"`
measures displayed and encoded camera frames during screen, native-camera and
borderless recordings. It also captures the borderless window in a second
Windows Graphics Capture session, decodes the MP4s and removes the temporary files.

`build\Release\sync_tests.exe --devices "OBSBOT" "DJI"` tests any connected
camera and microphone matching those names. Append the desired duration in
seconds for a longer run. It replaces the incoming picture
and sound with markers on the devices' capture clocks and measures their offsets
in the decoded MP4 and WAV before and after a pause. The temporary recordings
contain only the markers.

`audio_tests` checks lossless precision, channels, gain headroom, timing and AAC compatibility. `sync_tests` decodes both the MP4 and WAV to check synchronization, including pause/resume. Hardware checks are opt-in: `build\Release\microphone_check.exe` probes connected DJI inputs; add `--capture path.wav` to save a three-second local test. It never uploads audio.

`mixed_audio_sync` additionally checks simultaneous microphone/PC audio, delayed loopback packets,
PC-only recording and silent output across pause/resume. `build\Release\audio_tests.exe --devices`
checks real loopback packets and microphone conversion using silent playback, without saving audio.

Version 2.1.1 reduced per-frame work while preserving recording behavior.
[Refactor validation and reproducible comparison](docs/REFACTOR_VALIDATION.md).
