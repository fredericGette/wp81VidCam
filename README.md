# wp81vidcam

Records a video with the back camera of a Lumia (Windows Phone 8.1) from the command line. The video is encoded in H.264, and saved in an MP4 file or streamed over TCP.

## Usage

```
wp81vidcam [options] [output.mp4]
  -h            Show this help
  -v            Verbose: print each step and the formats
  -l            List the video resolutions and frame rates (for -s and -r), and exit
  -s <w>x<h>    Video resolution, e.g. 640x480 (default 1280x720 if available, else the largest)
  -r <fps>      Frame rate, e.g. 15 (default: the highest of the resolution)
  -q <quality>  Encoding profile: auto (default: the resolution of the camera), 1080p, 720p, wvga,
                ntsc, pal, vga, qvga
  -b <kbps>     H.264 bitrate in kbit/s (default: the one of the profile)
  -t <seconds>  Duration (default: until Ctrl+C or Enter)
  -P            Preview: also run a preview stream (to Windows.Phone.Media.Capture.MediaCapturePreviewSink)
                during the recording. Not needed on the Lumia 520: the record stream drives the auto
                exposure/focus/white balance by itself (default: no preview)
  -a            Audible: play the camera sounds when the recording starts and stops (default: no sound)
  -p <port>     Network: listen on this TCP port and stream to the first client (no file):
                - MPEG-TS over HTTP to an HTTP client, e.g. VLC: http://<phone>:<port>/
                - raw H.264 to a client sending nothing, e.g.
                  ffplay -fflags nobuffer -flags low_delay -framerate 30 -f h264 tcp://<phone>:<port>
```

Default output: `C:\Data\Users\Public\Documents\vidcam.mp4` (the shared folder, visible from the PC over USB).

The video has no sound (the microphone isn't used), and the recording is silent: the phone doesn't play its "record started" / "record stopped" sounds, unless `-a` is given.

### Record to a file

```
wp81vidcam.exe -t 10
wp81vidcam.exe -s 640x480 -r 30 -b 1500 C:\Data\Users\Public\Documents\test.mp4
```

The recording stops after `-t` seconds, or when Enter is pressed (or Ctrl+C). The MP4 is finalized in both cases.

### Stream over the network

```
wp81vidcam.exe -p 5000
```

The phone waits for a client on TCP port 5000 (it prints its addresses), and opens the camera when the client connects. The stream stops when the client disconnects, after `-t`, or with Enter/Ctrl+C. One client per run. The format depends on the client:

- **MPEG-TS over HTTP**, for a client sending an HTTP request (VLC, mpv, browsers, Android players). The stream carries the timestamps of the camera, so the player follows the clock of the phone: no drift, and a constant delay. Best for watching:
  ```
  vlc http://<phone-ip>:5000/                 (VLC for Android: More > New stream)
  ffplay -fflags nobuffer http://<phone-ip>:5000/
  ffmpeg -i http://<phone-ip>:5000/ -c copy out.mp4
  ```
  In VLC, lower the delay with Settings > Advanced > Network caching (e.g. 300 ms).
- **Raw H.264** (Annex-B elementary stream: start codes, SPS/PPS before each keyframe, an access unit delimiter sent right after each frame, so that a player knows at once that the frame is complete instead of waiting 1/30 s for the next one), for a client sending nothing within 500 ms of connecting:
  ```
  ffplay -fflags nobuffer -flags low_delay -framerate 30 -f h264 tcp://<phone-ip>:5000
  ffmpeg -framerate 30 -f h264 -i tcp://<phone-ip>:5000 -c copy out.mp4
  ```
  A raw H.264 stream has no timestamps: give the frame rate of the video to the player (`-framerate`). Without it a player guesses (VLC: 25 fps), plays slower than the phone sends, and the delay grows until frames are dropped.
  For the lowest delay with ffplay, also skip the analysis of the start of the stream (otherwise several seconds are buffered, and never caught up), and display each frame as soon as it's decoded:
  ```
  ffplay -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 -framedrop -vf setpts=0 -f h264 tcp://<phone-ip>:5000
  ```

While streaming, the status line shows every second the latency of the frames on the phone (in ms):
```
  12 s  360 frames  4100 KB  cam 60  enc 35/40/55  sent 41/60 ms
```
- `cam` (avg): from the capture of the frame to its input in the encoder (camera pipeline, the exposure excepted). Only when the camera source sets the capture time (`MFSampleExtension_DeviceTimestamp`) on the frames.
- `enc` (min/avg/max): from the input of the frame in the encoder to the encoded frame reaching the sink.
- `sent` (avg/max): from the input in the encoder to the frame given to the socket (`send()` blocks when the network is slower than the encoder).

The encoder of the Lumia 520 (`QcVidEncmftH2648930.dll`) doesn't copy the capture time to the encoded frames, and the presentation clock of the capture engine follows the samples (clock - sample time is always one frame): so `IMFTransform::ProcessInput` of the encoder is hooked (vtable patch, like the camera sounds) to note when each frame enters it, and the sink finds the frame again by its sample time. The encoder has a low-latency mode (`MF_LOW_LATENCY`, read from its attributes when it begins streaming and given to the hardware): measured useless on the Lumia 520, the encoder takes 17 ms per frame with or without it (no B-frames, no lookahead). With `-v`, the attributes of the first encoded frame are printed, and the first measurement explains itself. The rest of the delay seen on a screen is the network and the player.

## How it works

The application uses the WinRT `MediaCapture` API without app identity, as [wp81camdump](https://github.com/fredericGette/wp81camdump): the activation factories are obtained directly from the DLLs implementing the runtime classes. No preview is needed: unlike a photo (black without a preview on the Lumia 520, see wp81camdump), the record stream drives the auto exposure, focus and white balance by itself. Recordings with and without a preview (to the preview sink of `VideoSink_RT.dll`, `-P`) give the same frames and brightness, so the preview is off by default.

- File: `StartRecordToStreamAsync` with an MP4 (H.264) encoding profile, on a stream over the file.
- Network: `StartRecordToCustomSinkAsync` with the same profile and a custom media sink (`src/H264Sink.cpp`). MediaCapture puts the H.264 encoder in front of the sink, so the sink receives the compressed samples and writes them to the socket, as they are or wrapped in MPEG-TS (`src/TsMuxer.cpp`: PAT/PMT before each keyframe, one PES per frame with the sample time as PTS, PCR 100 ms behind).

### Notes (tested on a Lumia 520)

- Stopping: Enter, `q` + Enter, or Ctrl+C, at any time (also while waiting for a network client). Through [wp81Sshd](https://github.com/fredericGette/wp81Sshd) Ctrl+C doesn't raise a console control event: its line editor sends an empty line to the program, which stops on it.

- Camera sounds: the capture engine (`MFCaptureEngine.dll`) plays a sound when a recording starts and stops (resources 0xC30 and 0xC31 of `CoreMmRes.dll`), unless it's initialized with `MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND` = 1 (normally set by `Windows.Media.dll` only for an app giving its own video source). `IMFCaptureEngine::Initialize` is hooked to add this attribute, as for the shutter sound of wp81camdump. `-a` skips the hook.

- Video resolutions of the back camera: 160x120, 320x240, 640x480, 864x480 and 1280x720, all at 30 fps (`wp81vidcam -l`).
- Default bitrate: about 0.1 bit per pixel (2.8 Mbit/s at 720p30, 0.9 Mbit/s at 640x480). A profile created with `VideoEncodingQuality.Auto` ignores the bitrate when recording to a file (about 9.5 Mbit/s at 720p), so "auto" starts from a fixed quality and gets the size and frame rate of the camera format.
- The encoder produces H.264 Constrained Baseline profile (as reported by ffplay: no B-frames), one keyframe per second, Annex-B with SPS/PPS in each keyframe and access unit delimiters.
- MediaCapture expects the custom sink to already have its stream sink (it calls `GetStreamSinkCount` and fails with `MF_E_INVALIDREQUEST` when there is none), and it configures the encoder from the media type offered by that stream sink: the type must be complete (size, frame rate, bitrate), otherwise it tries to send uncompressed NV12 to the sink (`MF_E_INVALIDMEDIATYPE`).

## Deployment

- [Install a telnet server on the phone](https://github.com/fredericGette/wp81documentation/tree/main/telnetOverUsb#readme), in order to run the application.
- Manually copy the executable from the root of this repository to the shared folder of the phone.
> [!NOTE]
> When you connect your phone with a USB cable, this folder is visible in the Explorer of your computer. And in the phone, this folder is mounted in `C:\Data\USERS\Public\Documents`

## Building

The tool is cross-compiled for ARM32 with clang-cl against the Windows Phone 8.1 SDK. It links against `mincore.lib`, `mfplat.lib` and `mfuuid.lib`. See [How to build with VSCode, LLVM, CMake and Ninja](https://github.com/fredericGette/wp81documentation/tree/main/ConsoleApplicationBuilding/vscode#readme).

```
cd wp81vidcam
cmake --preset arm32-windows
cmake --build build
```
