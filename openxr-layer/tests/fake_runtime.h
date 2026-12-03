// SPDX-License-Identifier: MIT
//
// A tiny OpenXR "runtime" for the layer tests. Every answer is a smooth function of time, so a test can check
// what the layer replays against the exact value it recorded. In "live" mode the fake answers with values far
// from the recorded ones (as if the headset sat on a table), so a test can tell a replayed answer from a live one.

#pragma once

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cmath>
#include <cstdint>

#if defined(_WIN32)
#define FAKE_API __declspec(dllexport)
#else
#define FAKE_API __attribute__((visibility("default")))
#endif

extern "C" {
// Steady clock of the fake (nanoseconds); XrTime = now + kXrOffsetNs, predicted display = XrTime + kLatencyNs.
FAKE_API void fake_set_now(int64_t ns);
FAKE_API void fake_set_live(int live);
// Tape-equivalent origin: u = (steady - origin) / 1e9 is the argument of the pose formulas below.
FAKE_API void fake_set_origin(int64_t ns);
FAKE_API int fake_live_queries(void);

FAKE_API XrResult XRAPI_CALL fake_get_instance_proc_addr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
FAKE_API XrResult XRAPI_CALL fake_create_api_layer_instance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo, XrInstance* instance);
FAKE_API XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* loaderInfo, XrNegotiateRuntimeRequest* runtimeRequest);
}

namespace fake
{

constexpr int64_t kXrOffsetNs = 5000000000LL;
constexpr int64_t kLatencyNs = 20000000LL;

inline XrQuaternionf Yaw(float a) { return {0.0f, std::sin(a * 0.5f), 0.0f, std::cos(a * 0.5f)}; }

// Head (VIEW space) in LOCAL at u seconds.
inline XrPosef Head(double u)
{
    XrPosef p;
    p.orientation = Yaw(static_cast<float>(0.5 * u));
    p.position = {static_cast<float>(0.3 * std::sin(u)), static_cast<float>(1.6 + 0.05 * std::cos(2.0 * u)), static_cast<float>(-0.2 * u)};
    return p;
}

// Right grip (action space) in LOCAL.
inline XrPosef Grip(double u)
{
    XrPosef p;
    p.orientation = Yaw(static_cast<float>(-0.3 * u));
    p.position = {static_cast<float>(0.2 + 0.1 * std::cos(u)), 1.1f, static_cast<float>(-0.4 + 0.05 * std::sin(3.0 * u))};
    return p;
}

// STAGE in LOCAL: fixed.
inline XrPosef Stage()
{
    XrPosef p;
    p.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    p.position = {0.0f, -1.5f, 0.0f};
    return p;
}

// Joint j of the right hand in LOCAL.
inline XrPosef Joint(double u, int j)
{
    XrPosef p;
    p.orientation = Yaw(static_cast<float>(0.1 * j + 0.2 * u));
    p.position = {static_cast<float>(0.25 + 0.01 * j), static_cast<float>(1.0 + 0.02 * std::sin(u + j)), static_cast<float>(-0.3 - 0.1 * u)};
    return p;
}

constexpr float kEyeOffset = 0.032f;

// Action values by frame index (the test syncs once per frame).
inline float Trigger(int frame) { return static_cast<float>(frame % 100) / 100.0f; }
inline bool Select(int frame) { return frame >= 30 && frame < 60; }
inline XrVector2f Stick(int frame) { return {std::sin(frame * 0.1f), std::cos(frame * 0.1f)}; }
inline float Pinch(int frame) { return static_cast<float>(frame % 10) / 10.0f; }
inline const char* Profile(int frame)
{
    return frame < 50 ? "/interaction_profiles/oculus/touch_controller" : "/interaction_profiles/ext/hand_interaction_ext";
}

} // namespace fake
