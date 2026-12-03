# OpenXR session layer

`XR_APILAYER_MXB_session_tape` is an OpenXR API layer that records what an app asks the runtime about tracking and
input, and answers those questions from the recording later. It works with **any** OpenXR runtime because it only sits
on the API between the app and the runtime: Quest Link on Windows, the Meta XR Simulator, the MacXR Bridge runtime
(OXRSys) on the Mac, Monado on Linux.

The MacXR Bridge Unity package uses it for session record and replay. On Windows it is what makes sessions possible at
all; on the Mac it records a second, runtime-independent tape next to the runtime's own, so sessions recorded on a
Mac replay on Windows too.

## What it records and replays

| OpenXR calls | What that covers |
|---|---|
| `xrLocateViews` | Each eye's pose and field of view |
| `xrLocateSpace`, `xrLocateSpaces`(`KHR`) | The head (`VIEW`), controllers and any other action pose (grip, aim, eye gaze), with velocities |
| `xrSyncActions`, `xrGetActionState{Boolean,Float,Vector2f,Pose}` | Buttons, triggers, sticks, pinches, microgestures, anything bound to an action |
| `xrLocateHandJointsEXT` (+ `XrHandJointVelocitiesEXT`, `XrHandTrackingAimStateFB`, `XrHandTrackingScaleFB`) | Hand joints, pinch strength, the aim pose, hand scale |
| `xrGetCurrentInteractionProfile` + `xrPollEvent` | Controllers vs hands; replays send `XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED` when the recording switched |

Not recorded: anchors and scene entities (their spaces have no stable name, so they are always answered live), eye and
face tracking outside actions, body tracking, haptics, and the images (camera, depth): the Unity package records those
itself.

### Names instead of handles

Handles change from run to run, so the tape names everything:

| Thing | Key |
|---|---|
| Reference space | `ref:LOCAL`, `ref:LOCAL_FLOOR`, `ref:STAGE`, `ref:VIEW`, `ref:UNBOUNDED` (plus `@x,y,z,qx,qy,qz,qw` in 1e-4 units when the space has an offset pose) |
| Action space | `act:<action set>/<action>:<subaction path>` (same pose suffix) |
| Hand tracker | `left:<joint set>`, `right:<joint set>` |
| Streams | `views\|<view configuration>\|<space>`, `space\|<space>\|<base>`, `action\|<set>/<action>\|<subaction path>`, `hand\|<tracker>\|<base>`, `profile\|<top-level path>` |

### Answers during a replay

- A stream on the tape: interpolated between the two samples around the replay time (poses slerped, fields of view and
  velocities lerped; action values are held, with `changedSinceLastSync` computed between your syncs).
- A space pair recorded the other way round is inverted; a pair recorded through a third space is composed
  (`grip in VIEW` from `grip in LOCAL` and `VIEW in LOCAL`). Views and hands recorded in another base space are moved
  over the same way.
- An action, action pose or hand that never appeared on the tape: inactive, untracked (nothing was pressed).
- Two reference spaces never located together, and spaces without a name: the runtime's live answer.

### Time

Samples are stamped in tape time: seconds since recording started, on the layer's steady clock. An `XrTime` is turned
into steady time with the offset measured at every `xrWaitFrame` (`predictedDisplayTime` minus now, smoothed), so a
question about a past moment (the passthrough camera's capture time) lands on the matching moment of the tape. A
question whose time is more than 10 s away from now uses another clock: it is not recorded, and a replay answers it as
if it were about now.

The replay clock is external: `mxb_layer_replay_clock(t, speed)` sets tape time `t` now, advancing at `speed` (0 =
paused). The Unity package calls it every frame from its session timeline, so pause, seek, frame stepping and slow
motion move the tracking together with the recorded camera frames. Recording during a replay records what the app
saw.

## Control API

[`include/mxb_layer.h`](include/mxb_layer.h): `mxb_layer_record_start/stop`, `mxb_layer_replay_start/clock/loop/stop`,
`mxb_layer_state`, `mxb_layer_replay_time`, `mxb_layer_tape_duration`, `mxb_layer_status` (one line of JSON). An app
gets them from the library the loader already loaded: `GetModuleHandle`/`GetProcAddress` on Windows,
`dlopen(RTLD_NOLOAD)`/`dlsym` elsewhere. Paths are UTF-8.

Without any code, environment variables do the same for the next OpenXR instance:

| Variable | Effect |
|---|---|
| `MXB_LAYER_RECORD=<file>` | Records from the first instance until the process exits |
| `MXB_LAYER_REPLAY=<file>` | Replays from the first instance (internal clock, speed 1) |
| `MXB_LAYER_LOOP=1` | Loops that replay |
| `MXB_LAYER_LOG=<file>` | Appends the layer's messages to a file (they also go to stderr and, on Windows, the debugger) |
| `DISABLE_XR_APILAYER_MXB_SESSION_TAPE=1` | The loader skips the layer |

## Enabling it

The loader needs a manifest and two variables:

```text
XR_API_LAYER_PATH=<folder with XrApiLayer_mxb_session_tape.json>
XR_ENABLE_API_LAYERS=XR_APILAYER_MXB_session_tape
```

The Unity package does this inside the Editor before Play: it writes a manifest with the library's absolute path to
`<project>/Library/MacXRBridge/OpenXRLayer/` and loads the same library itself, so the Editor talks to the copy the
loader uses. On Windows the loader ignores `XR_API_LAYER_PATH` in elevated processes: don't run Unity as administrator.

## Building

```bash
cmake -S openxr-layer -B build/openxr-layer -DCMAKE_BUILD_TYPE=Release
cmake --build build/openxr-layer --config Release
ctest --test-dir build/openxr-layer -C Release --output-on-failure
```

- macOS: `zsh scripts/15-build-openxr-layer.sh` builds, tests and copies it into the Unity package
  (`OpenXRLayer~/macos`).
- Windows: the package ships it (`OpenXRLayer~/windows-x64`). `scripts\windows\build-openxr-layer.ps1` rebuilds it with
  MSVC; `tools/build-windows-layer.sh` cross-compiles the shipped DLL from macOS or Linux (Zig 0.14.1, the Windows 10+
  Universal CRT, no other dependencies).
- `-DMXB_LAYER_LOADER_TEST=ON` also builds the Khronos loader (OpenXR-SDK 1.1.57, downloaded) and runs the tests through
  it.

The tests load the built layer and a fake runtime as shared libraries. The fake answers with known functions of time,
so every replayed value is checked against the recorded one: views, spaces (direct, inverted, composed), velocities,
`xrLocateSpaces`, actions and their change flags, hand joints with aim and scale, profile events, pause, speed, seek,
past timestamps, re-recording during a replay, looping, a tape cut short and a missing tape. The GitHub workflow runs
them on Windows (MSVC), directly and through the loader, against the DLL built there and against the one in the package.

## Tape format

Little-endian. `"MXBT"`, `u32` version (1), then records `u8 type, u32 size, payload`:

| Type | Payload |
|---|---|
| 1 stream | `u32 id, u8 kind (1 space, 2 views, 3 action, 4 hand, 5 profile), u16 length, key` |
| 2 sample | `u32 id, f64 t, data` (packed structs in [`src/tape.h`](src/tape.h)) |
| 3 info | `u16 length, key, u16 length, value` (layer, runtime, app, recorded, replayed-from) |

A tape cut short (the app was killed) keeps every complete record. `mxb-tape` (built with the layer) looks inside one:

```bash
mxb-tape info session/openxr.tape      # streams, rates, time range, who recorded it
mxb-tape head session/openxr.tape      # the head pose as CSV
mxb-tape csv  session/openxr.tape 'hand|right:0|ref:LOCAL_FLOOR'
```

## License

MIT, like the rest of the repository outside `oxrsys/`. `third_party/openxr/` holds the Khronos OpenXR 1.1.57 headers
(Apache-2.0 OR MIT, see `third_party/openxr/LICENSES/`).
