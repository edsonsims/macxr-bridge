// SPDX-License-Identifier: MIT
//
// MacXR Bridge OpenXR layer (XR_APILAYER_MXB_session_tape): control API.
//
// The layer sits between an OpenXR app and any runtime (Quest Link, Meta XR Simulator, OXRSys, ...). It records
// what the app asks the runtime about tracking and input (views, spaces, actions, hand joints, the interaction
// profile) and plays it back later, so a recorded session can drive the app again without anyone moving.
//
// The app finds these functions in the already-loaded layer library (GetModuleHandle/GetProcAddress on Windows,
// dlopen(RTLD_NOLOAD)/dlsym elsewhere). Paths are UTF-8. Every function is safe to call from any thread, and
// before or after an OpenXR instance exists: recording and replay are process-wide.

#pragma once

#include <stdint.h>

#if defined(_WIN32)
#define MXB_LAYER_API __declspec(dllexport)
#else
#define MXB_LAYER_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Layer API version (1).
MXB_LAYER_API int mxb_layer_version(void);

// Number of OpenXR instances currently running through the layer.
MXB_LAYER_API int mxb_layer_instances(void);

// Starts writing a tape to path (tape time 0 = now). Recording continues across instances until stopped.
// Returns 1 on success.
MXB_LAYER_API int mxb_layer_record_start(const char* path);

// Stops recording and closes the file. Returns the number of samples written.
MXB_LAYER_API int mxb_layer_record_stop(void);

// Loads a tape and starts answering the app from it (tape time 0 now, speed 1). Returns the number of samples
// loaded, 0 on failure (see mxb_layer_status for why).
MXB_LAYER_API int mxb_layer_replay_start(const char* path);

// The replay clock: tape time t now, advancing at speed (0 = paused, 0.25 = slow motion). Call when it changes,
// or every frame to keep the tape locked to another clock (camera frames, audio).
MXB_LAYER_API void mxb_layer_replay_clock(double t, double speed);

// When looping is on, the internal clock wraps at the end of the tape (used when nothing drives the clock).
MXB_LAYER_API void mxb_layer_replay_loop(int loop);

MXB_LAYER_API void mxb_layer_replay_stop(void);

// Bit 0: recording, bit 1: replaying.
MXB_LAYER_API int mxb_layer_state(void);

// Current tape time of the replay, and the loaded tape's last sample time (seconds).
MXB_LAYER_API double mxb_layer_replay_time(void);
MXB_LAYER_API double mxb_layer_tape_duration(void);

// One line of JSON with the layer's state, counters and last message. Returns the full length (the text is
// truncated to size - 1 and always terminated).
MXB_LAYER_API int mxb_layer_status(char* buffer, int size);

// Tests only: freezes the layer's clock at nanoseconds (>= 0), or back to the real clock (-1).
MXB_LAYER_API void mxb_layer_test_set_now(int64_t nanoseconds);

#ifdef __cplusplus
}
#endif
