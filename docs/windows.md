# Windows (preview)

On Windows, Quest Link already runs Unity Play Mode on the headset. MacXR Bridge adds the tools Link doesn't have:
record a real session once and replay it in Play Mode, perception regression tests, mixed reality video from the
Editor, the spectator stream, the in-headset debug view and the command bridge. Sessions recorded on Windows and on the
Mac replay on both.

> **Preview.** The Windows side is new. The OpenXR layer it rests on is tested on Windows by the GitHub workflow (MSVC
> build, unit tests, the real Khronos loader, the DLL shipped in the package) and end to end in Unity on the Mac, but
> not yet on a PC with Quest Link. The [first test](#first-test-on-a-pc) below is the checklist for that.

## How it works on Windows

Quest Link is the OpenXR runtime; nothing replaces it. Two pieces make sessions work:

- **The OpenXR session layer** (`openxr-layer/`, shipped as `OpenXRLayer~/windows-x64/XrApiLayer_mxb_session_tape.dll`
  in the Unity package). It sits between Unity and Link and records what the app asks OpenXR about tracking and input
  (head and eyes, controllers, buttons and sticks, hand joints, pinches, microgestures, controllers vs hands). During a
  replay it answers those questions from the recording. The package turns it on inside the Editor before Play:
  nothing is installed system-wide. Details: [openxr-layer/README.md](../openxr-layer/README.md).
- **The passthrough camera** comes from MRUK's `PassthroughCameraAccess`, which Link already feeds in the Editor. The
  package reads its frames, intrinsics and camera pose for recordings, and during a replay feeds the recorded frames
  back into it (then hands it back to Link).

| Tool | Windows | Notes |
|---|---|---|
| Session record and replay (camera, room, head, hands, controllers, buttons, microgestures) | Yes | Tracking through the OpenXR layer (`openxr.tape`); environment depth is not recorded on Windows |
| Replay timeline: pause, seek, frame step, 0.25×–2× | Yes | Tracking follows the timeline |
| Perception tests (`session baseline`, `session test`, JUnit) | Yes | Same expectations file as on the Mac |
| Replay sessions recorded on the Mac | Yes | They need an `openxr.tape`: Mac sessions record one when the layer is built; older ones get one with `session play <name> retape` on the Mac ([sessions-and-tests.md](sessions-and-tests.md#two-tracking-tapes)) |
| Mixed reality video (camera + app → MP4) | Yes | Needs ffmpeg; encodes with x264 on the CPU (`MacXRBridge.VideoEncoder` picks another, e.g. `h264_nvenc`); app audio included, headset microphone not |
| Spectator window and MJPEG stream | Yes | Windows may ask to allow Unity through the firewall |
| In-headset debug view, detection diagnostics, room and anchor tools | Yes | The debug view's depth points come from the Mac runtime: on Windows it shows the detection rays only |
| Command bridge | Yes | `sh`/`shbg` run PowerShell |
| Headset microphone as an input, app audio in the headset | Link does this itself | The Mac's driver and audio relay are not used |
| The Mac runtime, the Quest app, the headset HUD's battery/bitrate stats | No | Mac only |

## Requirements

- Windows 10 or 11, x64.
- Unity 6000.0 with Meta XR Core SDK and MRUK (tested on the Mac with 207), the OpenXR plug-in, and the project's XR set
  to OpenXR for Standalone (the Setup window can do it).
- Meta Horizon Link, set as the active OpenXR runtime. For the passthrough camera in the Editor, MRUK needs Link v85 or
  newer and the headset on Horizon OS v85 or newer. In Link's Settings > Beta, turn on the developer runtime features
  and the passthrough and spatial data options your app uses (names vary between Link versions).
- A Quest 3 or 3S on Link (cable or Air Link).
- Optional: ffmpeg for video (`winget install --id Gyan.FFmpeg -e`); adb, to keep the headset awake during unattended
  replays (Android SDK platform-tools or Meta Quest Developer Hub); Visual Studio 2022 with C++ to rebuild the layer.

## Install

```powershell
git clone https://github.com/edsonsims/macxr-bridge.git
cd macxr-bridge
powershell -ExecutionPolicy Bypass -File scripts\windows\setup.ps1 -Project C:\path\to\YourUnityProject -InstallFfmpeg
```

`setup.ps1` checks the active OpenXR runtime, test-loads the layer DLL on your PC, finds ffmpeg and adb, and with
`-Project` adds the Unity package to your project (`scripts\windows\add-unity-package.ps1` does only that). Without
`-Project` and `-InstallFfmpeg` it only reads.

Then open the project in Unity (not as administrator: the OpenXR loader ignores layers in elevated processes) and open
**Window ▸ MacXR Bridge ▸ Setup & Diagnostics**. Everything should be green: OpenXR runtime (Link), OpenXR session layer
("on"), Project (OpenXR on Windows).

## Use

Everything is in **Window ▸ MacXR Bridge ▸ Panel** and in the `session` and `layer` commands
([commands.md](commands.md)). Sessions work as on the Mac ([sessions-and-tests.md](sessions-and-tests.md)):

1. Play with the headset on. The Panel shows `OpenXR layer: active on "<Link's runtime name>", idle`.
2. **Record session**, do what you want to test, **Stop session**. The folder has `openxr.tape` next to the camera
   frames, `poses.csv` and `room.json`.
3. **Replay** it. The head, hands and controllers follow the recording; the app's detection sees the recorded camera.

To replay without wearing the headset, leave it on the desk with Link connected and keep its proximity sensor
"covered" so it doesn't sleep:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\windows\keep-awake.ps1
```

(It needs adb and USB debugging. The Meta XR Simulator should also work as a headset-free runtime for replays,
since the layer works with any runtime; it hasn't been tried yet.)

## First test on a PC

A checklist, in order. Each step says what you should see; the first one that doesn't match is the one to report.

1. **Setup script.** `setup.ps1` prints `[ok] the layer loads on this PC (API version 1)` and an active runtime ending in
   `oculus_openxr_64.json` (or Link's equivalent).
2. **Unity loads the package.** No compile errors. Setup & Diagnostics: *OpenXR session layer — on (loads with OpenXR
   when Play starts)*. The command `status` (or `.macxr/status.json`) shows `"platform": "Windows"` and
   `XR_ENABLE_API_LAYERS` containing `XR_APILAYER_MXB_session_tape`.
3. **The layer loads with Link.** Press Play with the headset on. The Panel (or the command `layer`) shows
   `active on "<runtime>"`. If it says *on, but this Play's OpenXR instance did not load it*, see
   [Troubleshooting](#troubleshooting).
4. **Live Play Mode is unchanged.** Head, hands, controllers and passthrough behave as without MacXR Bridge (the layer
   only listens). If anything differs, turn the layer off (`layer off`, Stop, Play) and compare.
5. **The camera reaches the tools.** `camera` saves `.macxr/camera.png` from Link's passthrough camera; **Spectator
   window** shows the camera with the app on top.
6. **Record a session** of about 20 s: look around, show your hands, pinch, use a controller if your app does. In the
   folder: `openxr.tape` (a few MB), `cam/` with JPEGs, `poses.csv`, `room.json`. `session` while recording shows
   `tracking yes (OpenXR layer)`.
7. **Replay it with the headset on your head, standing still.** The view should move by itself as recorded, the hands
   should appear and pinch, and the app should react as it did. `session pause`, `session seek 5`, `session step 1`:
   the head follows. `layer` shows `replaying (<t> s)`.
8. **Replay it with the headset on the desk** (keep-awake running). Same as 7 in the Game view.
9. **Perception test.** `session baseline <name>`, then `session test <name>`: passes, and passes again on a second run.
10. **A Mac session.** Copy a session folder that has `openxr.tape` from the Mac into `Sessions\` and replay it.
11. **Mixed reality video.** Record 10 s; an MP4 appears in `Recordings\`.

Send back what you see, plus `.macxr\status.json`, `.macxr\unity.log` and `%LOCALAPPDATA%\Unity\Editor\Editor.log`.

## Troubleshooting

**The layer is on but doesn't load in Play** (`on, but this Play's OpenXR instance did not load it`):
- Unity runs as administrator: restart it normally.
- Something else replaced `XR_ENABLE_API_LAYERS` or `XR_API_LAYER_PATH` after Unity started: check them with
  `env XR_ENABLE_API_LAYERS` and `env XR_API_LAYER_PATH`. Turning the layer off and on (`layer off`, `layer on`)
  writes them again; then Stop and Play.
- The loader's own messages: set the user environment variable `XR_LOADER_DEBUG=all`, restart Unity, and look in
  `Editor.log` for `XR_APILAYER_MXB_session_tape`.
- An antivirus quarantined the DLL: `setup.ps1` would then fail to load it.

**The replay doesn't move the head.** `layer` while replaying: `replayed` should grow. If `live` grows instead, the
app asks about spaces the tape doesn't have; `mxb-tape info <session>\openxr.tape` (built by
`build-openxr-layer.ps1`) lists what was recorded. Send that output.

**Hands or controllers don't replay.** Controllers vs hands follows the recorded interaction profile; the app gets a
profile-changed event when a replay starts and stops. Apps that only read the profile at startup may need a moment
of the recording with the other input.

**No camera frames in a recording.** The scene needs an active `PassthroughCameraAccess` that is playing (Link v85+,
Horizon OS v85+, camera permission). Without it the session still records tracking and the room.

**Updating the DLL fails.** A running Unity keeps it open: close Unity, then pull or rebuild.

## Building the layer

The package ships the DLL, so this is only for changing the layer:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\windows\build-openxr-layer.ps1            # MSVC build, tests, copy into the package
powershell -ExecutionPolicy Bypass -File scripts\windows\build-openxr-layer.ps1 -LoaderTest # also through the Khronos loader
```

The shipped DLL is cross-compiled with `tools/build-windows-layer.sh` (Zig 0.14.1, needs only the Universal CRT that
comes with Windows 10 and 11); the GitHub workflow tests it on Windows on every change.
