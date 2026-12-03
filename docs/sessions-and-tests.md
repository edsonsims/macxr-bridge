# Sessions and tests

Record a real mixed reality session once with the headset. Then replay it in Play Mode as often as you like without
wearing it, and turn it into an automated test of your app's perception.

<p align="center"><img src="media/replay-without-headset.gif" width="800" alt="A recorded session replayed in Play Mode with the headset off, next to the Panel's replay timeline"></p>

Everything here is in the **Sessions** section of **Window ▸ MacXR Bridge ▸ Panel**, and available as `session …`
commands (see [commands.md](commands.md)). It works on the Mac with the MacXR Bridge runtime and on Windows with Quest
Link ([windows.md](windows.md)), and a session recorded on one replays on the other.

## Record

1. Press Play with the Quest connected (on Windows, on Quest Link) and wear the headset.
2. `session rec [name] [fps=N]` (or **Record session** in the Panel). Look around and do what you want to test.
3. `session stop`.

The session goes to `<project>/Sessions/<name>-<yyyyMMdd-HHmmss>/`:

| File | What |
|---|---|
| `cam/` and `camera.csv` | Every camera frame (JPEG, quality 90, stored upright) with its timestamp, size and intrinsics |
| `depth.bin` and `depth.csv` | Raw environment depth frames and each frame's view pose, already in Unity world space |
| `poses.csv` | The head pose (position and rotation) for every Unity frame |
| `tracking.bin` | Mac: the raw tracking stream from the headset (head, controllers, all hand joints, buttons, microgestures), recorded by the runtime |
| `openxr.tape` | Any platform: what the app asked OpenXR about tracking and input (views, head, controllers, actions, hand joints, the interaction profile), recorded by the [OpenXR session layer](../openxr-layer/README.md) |
| `room.json` | The MRUK room at the time (`MRUK.SaveSceneToJsonString`) |
| `meta.txt` | Name, date, Unity version, scene, tracking space and the runtime's LOCAL reference |

A 17-second session is about 87 MB (498 camera frames, 80 depth frames, 1,504 poses); the OpenXR tape adds about
0.4 MB per second. `fps=N` caps the camera frame rate to save space. On Windows, depth is not recorded, and without a
playing `PassthroughCameraAccess` a session records tracking and the room only.

## Replay

`session play [name|last] [loop] [speed=X] [paused] [norig] [tape=runtime|layer]`. The Quest app can be closed and the
headset off: Play Mode runs on the recording.

During a replay:
- The recorded camera frames feed `PassthroughCameraAccess`, so your detection sees what the headset saw.
- The recorded depth is injected into the runtime, so `XR_META_environment_raycast` and `EnvironmentRaycastManager`
  answer from the session, not the live headset.
- The room loads from `room.json` (MRUK world locking is off during the replay).
- The tracking tape answers the app's OpenXR questions, so head, hands, pinches and microgestures arrive exactly
  as if the headset sent them: the Interaction SDK and your own code react to them. On the Mac the runtime replays
  `tracking.bin` from inside; anywhere else (and with `tape=layer`) the OpenXR layer replays `openxr.tape`.
- Replays are **hermetic**: the recorded LOCAL reference and tracking space are restored (and the live ones put back
  afterwards), recorded depth never expires and pose prediction is off. The replayed head matches `poses.csv` within
  1 cm and 0.1°, whatever the idle headset is doing.
- Older sessions without `tracking.bin` move the camera rig instead; `norig` leaves the head free.

**Timeline**: `session pause`, `session resume`, `session seek <s|+s|-s>`, `session step [n]` (camera frames, negative
to go back), `session speed <0.25–2>`. The Panel has a slider, frame-step buttons and speed presets. Camera, depth and
tracking share one clock.

### Two tracking tapes

| | `tracking.bin` | `openxr.tape` |
|---|---|---|
| Written by | the Mac runtime, from the headset's own stream | the OpenXR session layer, from the app's OpenXR calls |
| Platforms | Mac (OXRSys) | any OpenXR runtime: Quest Link, the XR Simulator, OXRSys |
| Replay | inside the runtime: the app can't tell it from the headset | between the app and the runtime: the app gets the recorded answers |

A replay uses `tracking.bin` when the runtime can replay it and `openxr.tape` otherwise; `tape=layer` or
`tape=runtime` picks one. On the Mac, with the layer built (`scripts/15-build-openxr-layer.sh`), recordings write both.

`session play <name> retape` gives an older Mac session its `openxr.tape`: it replays the session once through the
runtime, straight through at speed 1 (the timeline is locked), and saves what the app saw, so check that the replay
moves the head before retaping (`pos CenterEyeAnchor` at two moments), or check the result with `mxb-tape head
<session>/openxr.tape`. A replay stopped early leaves the session untouched.

Also: `session list`, `session stop`. A mixed reality video of a replay works too (`record start` during it).

## Perception tests

### Baseline

`session baseline [name]` replays the session and saves what your app did as `expect.json` in its folder:

```json
{
  "detections": [ { "label": "laptop", "minCount": 22 }, { "label": "tv monitor", "minCount": 3 } ],
  "placed": [
    { "label": "laptop", "position": { "x": -0.164, "y": 1.237, "z": 0.724 }, "tolerance": 0.15 }
  ],
  "forbidden": []
}
```

- `detections`: classes the detector must report at least `minCount` times (the baseline uses half of what it saw).
- `placed`: where each label must land: the median position of that label, within `tolerance` meters (15 cm by
  default).
- `forbidden`: classes that must never appear (add them by hand, for example false positives you fixed).

Edit the file as you like; it's the test's specification.

### Test

`session test [name|all] [realtime] [tape=runtime|layer]` replays and checks every expectation. The report shows each label's median
position and how far it moved, and how many raycasts fell back to the Editor raycast. Results also go to
`TestResults/macxr-sessions.xml` (JUnit). `session report` shows the last report (or the progress of a running test).
A real run:

```text
Session tests: 1/1 passed
  ✓ gestos-20261108-164954 (65 s)
      ✓ detects laptop: 45 boxes (minimum 22)
      ✓ detects tv monitor: 7 boxes (minimum 3)
      ✓ label laptop: 0 cm from expected (tolerance 15 cm; median of 45 at (-0.16, 1.24, 0.72), expected (-0.16, 1.24, 0.72))
      ✓ label tv monitor: 0 cm from expected (tolerance 15 cm; median of 7 at (0.01, 1.12, 0.26), expected (0.01, 1.12, 0.26))
```

### Deterministic by design

By default the replay runs in **lockstep** with your detector: every 6 camera frames (about 5 per second of session)
the test loads the frame, lets your app start exactly one detection, waits for the inference to finish and only then
moves on. The result doesn't depend on how fast the Mac is. Repeated runs give the same detection counts and the same
label positions. `realtime` turns lockstep off and replays at normal speed.

### What your app needs

- **Detections** are read from Meta's AI Building Blocks `ObjectDetectionAgent`
  (`OnDetectionResponseReceived`). If you detect objects another way, only the `placed` checks apply.
- **Placements** come from your app through `BridgeHooks.ReportPlacedBatch` (or `ReportPlaced`).
- **Lockstep** uses three hooks: `DetectNow`, `HoldDetection` and `DetectionStarted`. Without them, the test still
  steps through the session but gives each step a fixed 0.4 s, so results can vary with the Mac's speed.

See [connect-your-app.md](connect-your-app.md) for the hooks.

## Run tests from the command line (CI)

```bash
/Applications/Unity/Hub/Editor/<version>/Unity.app/Contents/MacOS/Unity \
  -projectPath /path/to/YourUnityProject \
  -executeMethod MacXRBridge.EditorTools.BridgeSessionTests.RunAllFromCommandLine
```

It opens the project, runs every session that has an `expect.json`, writes `TestResults/macxr-sessions.xml` and exits
with code 0 if everything passed. It needs the runtime installed (`scripts/10-build-runtime.sh` and
`scripts/50-configure-runtime.sh`) but no headset. A run took about 2 minutes (118 s), including opening the Editor.

On Windows the same method works with `Unity.exe`; Play Mode needs an OpenXR runtime that starts without a headset
(the Meta XR Simulator) or a headset kept awake on Link.

Keep the sessions you test with in version control (or in shared storage) next to the project: they're your test
fixtures.
