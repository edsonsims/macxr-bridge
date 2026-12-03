// SPDX-License-Identifier: MIT
//
// Layer tests. The layer and the fake runtime are loaded as shared libraries, the way an app gets them, so the
// exported entry points are tested too.
//
//   mxb_layer_tests direct <layer library> <fake runtime library> <work folder>
//       The test plays the loader: it negotiates with the layer and puts the fake runtime behind it.
//   mxb_layer_tests loader <layer library> <fake runtime library> <work folder>
//       Through the real Khronos loader (XR_RUNTIME_JSON, XR_API_LAYER_PATH and XR_ENABLE_API_LAYERS set by the
//       caller), exactly like a Unity Editor would load it.

#include "fake_runtime.h"

#include "../src/pose_math.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#if defined(MXB_WITH_LOADER)
extern "C" XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
extern "C" XRAPI_ATTR XrResult XRAPI_CALL xrCreateInstance(const XrInstanceCreateInfo* info, XrInstance* instance);
#endif

using namespace mxb;

namespace
{

int gFailures = 0;
int gChecks = 0;

#define CHECK(cond, ...)                                                                                                \
    do                                                                                                                  \
    {                                                                                                                   \
        ++gChecks;                                                                                                      \
        if (!(cond))                                                                                                    \
        {                                                                                                               \
            ++gFailures;                                                                                                \
            std::printf("FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond);                                               \
            std::printf(__VA_ARGS__);                                                                                   \
            std::printf("\n");                                                                                          \
        }                                                                                                               \
    } while (0)

struct Library
{
#if defined(_WIN32)
    HMODULE handle = nullptr;
    bool Open(const std::string& path)
    {
        std::wstring w(path.begin(), path.end());
        handle = LoadLibraryW(w.c_str());
        return handle != nullptr;
    }
    void* Symbol(const char* name) const { return reinterpret_cast<void*>(GetProcAddress(handle, name)); }
#else
    void* handle = nullptr;
    bool Open(const std::string& path)
    {
        handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) std::printf("dlopen %s: %s\n", path.c_str(), dlerror());
        return handle != nullptr;
    }
    void* Symbol(const char* name) const { return dlsym(handle, name); }
#endif
    template <typename T>
    bool Get(const char* name, T* out) const
    {
        *out = reinterpret_cast<T>(Symbol(name));
        if (*out == nullptr) std::printf("missing export: %s\n", name);
        return *out != nullptr;
    }
};

struct LayerControl
{
    PFN_xrNegotiateLoaderApiLayerInterface negotiate = nullptr;
    int (*version)() = nullptr;
    int (*instances)() = nullptr;
    int (*recordStart)(const char*) = nullptr;
    int (*recordStop)() = nullptr;
    int (*replayStart)(const char*) = nullptr;
    void (*replayClock)(double, double) = nullptr;
    void (*replayLoop)(int) = nullptr;
    void (*replayStop)() = nullptr;
    int (*state)() = nullptr;
    double (*replayTime)() = nullptr;
    double (*tapeDuration)() = nullptr;
    int (*status)(char*, int) = nullptr;
    void (*setNow)(int64_t) = nullptr;

    bool Load(const Library& lib)
    {
        bool ok = lib.Get("xrNegotiateLoaderApiLayerInterface", &negotiate);
        ok &= lib.Get("mxb_layer_version", &version);
        ok &= lib.Get("mxb_layer_instances", &instances);
        ok &= lib.Get("mxb_layer_record_start", &recordStart);
        ok &= lib.Get("mxb_layer_record_stop", &recordStop);
        ok &= lib.Get("mxb_layer_replay_start", &replayStart);
        ok &= lib.Get("mxb_layer_replay_clock", &replayClock);
        ok &= lib.Get("mxb_layer_replay_loop", &replayLoop);
        ok &= lib.Get("mxb_layer_replay_stop", &replayStop);
        ok &= lib.Get("mxb_layer_state", &state);
        ok &= lib.Get("mxb_layer_replay_time", &replayTime);
        ok &= lib.Get("mxb_layer_tape_duration", &tapeDuration);
        ok &= lib.Get("mxb_layer_status", &status);
        ok &= lib.Get("mxb_layer_test_set_now", &setNow);
        return ok;
    }

    std::string Status() const
    {
        char text[4096];
        status(text, sizeof(text));
        return text;
    }
};

struct FakeControl
{
    void (*setNow)(int64_t) = nullptr;
    void (*setLive)(int) = nullptr;
    void (*setOrigin)(int64_t) = nullptr;
    int (*liveQueries)() = nullptr;
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    PFN_xrCreateApiLayerInstance createApiLayerInstance = nullptr;

    bool Load(const Library& lib)
    {
        bool ok = lib.Get("fake_set_now", &setNow);
        ok &= lib.Get("fake_set_live", &setLive);
        ok &= lib.Get("fake_set_origin", &setOrigin);
        ok &= lib.Get("fake_live_queries", &liveQueries);
        ok &= lib.Get("fake_get_instance_proc_addr", &gipa);
        ok &= lib.Get("fake_create_api_layer_instance", &createApiLayerInstance);
        return ok;
    }
};

LayerControl gLayer;
FakeControl gFake;

void SetNow(int64_t ns)
{
    gLayer.setNow(ns);
    gFake.setNow(ns);
}

// --- A small OpenXR app ----------------------------------------------------------------------------------------

using CreateFn = std::function<XrResult(const XrInstanceCreateInfo*, XrInstance*)>;

struct App
{
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    XrInstance instance = XR_NULL_HANDLE;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE, stage = XR_NULL_HANDLE, grip = XR_NULL_HANDLE;
    XrActionSet set = XR_NULL_HANDLE;
    XrAction trigger = XR_NULL_HANDLE, select = XR_NULL_HANDLE, stick = XR_NULL_HANDLE, gripPose = XR_NULL_HANDLE, menu = XR_NULL_HANDLE;
    XrHandTrackerEXT hand = XR_NULL_HANDLE;
    XrPath right = XR_NULL_PATH;

    PFN_xrDestroyInstance DestroyInstance = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrCreateActionSpace CreateActionSpace = nullptr;
    PFN_xrCreateActionSet CreateActionSet = nullptr;
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrPathToString PathToString = nullptr;
    PFN_xrSyncActions SyncActions = nullptr;
    PFN_xrGetActionStateBoolean GetBoolean = nullptr;
    PFN_xrGetActionStateFloat GetFloat = nullptr;
    PFN_xrGetActionStateVector2f GetVector2 = nullptr;
    PFN_xrGetActionStatePose GetPose = nullptr;
    PFN_xrGetCurrentInteractionProfile GetProfile = nullptr;
    PFN_xrPollEvent PollEvent = nullptr;
    PFN_xrWaitFrame WaitFrame = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrLocateSpaces LocateSpaces = nullptr;
    PFN_xrCreateHandTrackerEXT CreateHandTracker = nullptr;
    PFN_xrLocateHandJointsEXT LocateHandJoints = nullptr;

    template <typename T>
    bool Fn(const char* name, T* out)
    {
        PFN_xrVoidFunction f = nullptr;
        if (XR_FAILED(gipa(instance, name, &f)) || f == nullptr)
        {
            std::printf("xrGetInstanceProcAddr(%s) failed\n", name);
            return false;
        }
        *out = reinterpret_cast<T>(f);
        return true;
    }

    bool Create(PFN_xrGetInstanceProcAddr getProcAddr, const CreateFn& create)
    {
        gipa = getProcAddr;
        const char* extensions[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME,
                                    XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME};
        XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
        std::snprintf(ci.applicationInfo.applicationName, sizeof(ci.applicationInfo.applicationName), "layer test");
        ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 1, 0);
        ci.enabledExtensionCount = 3;
        ci.enabledExtensionNames = extensions;
        if (XR_FAILED(create(&ci, &instance))) return false;

        bool ok = Fn("xrDestroyInstance", &DestroyInstance) && Fn("xrCreateSession", &CreateSession) &&
                  Fn("xrDestroySession", &DestroySession) && Fn("xrCreateReferenceSpace", &CreateReferenceSpace) &&
                  Fn("xrCreateActionSpace", &CreateActionSpace) && Fn("xrCreateActionSet", &CreateActionSet) &&
                  Fn("xrCreateAction", &CreateAction) && Fn("xrStringToPath", &StringToPath) && Fn("xrPathToString", &PathToString) &&
                  Fn("xrSyncActions", &SyncActions) && Fn("xrGetActionStateBoolean", &GetBoolean) &&
                  Fn("xrGetActionStateFloat", &GetFloat) && Fn("xrGetActionStateVector2f", &GetVector2) &&
                  Fn("xrGetActionStatePose", &GetPose) && Fn("xrGetCurrentInteractionProfile", &GetProfile) &&
                  Fn("xrPollEvent", &PollEvent) && Fn("xrWaitFrame", &WaitFrame) && Fn("xrLocateViews", &LocateViews) &&
                  Fn("xrLocateSpace", &LocateSpace) && Fn("xrLocateSpaces", &LocateSpaces) &&
                  Fn("xrCreateHandTrackerEXT", &CreateHandTracker) && Fn("xrLocateHandJointsEXT", &LocateHandJoints);
        if (!ok) return false;

        XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
        if (XR_FAILED(CreateSession(instance, &sci, &session))) return false;
        XrReferenceSpaceCreateInfo rci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rci.poseInReferenceSpace = Identity();
        rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        CreateReferenceSpace(session, &rci, &local);
        rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        CreateReferenceSpace(session, &rci, &view);
        rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
        CreateReferenceSpace(session, &rci, &stage);

        StringToPath(instance, "/user/hand/right", &right);
        XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::snprintf(asci.actionSetName, sizeof(asci.actionSetName), "gameplay");
        std::snprintf(asci.localizedActionSetName, sizeof(asci.localizedActionSetName), "Gameplay");
        CreateActionSet(instance, &asci, &set);
        auto action = [&](const char* name, XrActionType type, XrAction* out) {
            XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
            std::snprintf(aci.actionName, sizeof(aci.actionName), "%s", name);
            std::snprintf(aci.localizedActionName, sizeof(aci.localizedActionName), "%s", name);
            aci.actionType = type;
            aci.countSubactionPaths = 1;
            aci.subactionPaths = &right;
            CreateAction(set, &aci, out);
        };
        action("trigger", XR_ACTION_TYPE_FLOAT_INPUT, &trigger);
        action("select", XR_ACTION_TYPE_BOOLEAN_INPUT, &select);
        action("stick", XR_ACTION_TYPE_VECTOR2F_INPUT, &stick);
        action("grip", XR_ACTION_TYPE_POSE_INPUT, &gripPose);
        action("menu", XR_ACTION_TYPE_BOOLEAN_INPUT, &menu);
        XrActionSpaceCreateInfo ascis{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        ascis.action = gripPose;
        ascis.subactionPath = right;
        ascis.poseInActionSpace = Identity();
        CreateActionSpace(session, &ascis, &grip);

        XrHandTrackerCreateInfoEXT hci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
        hci.hand = XR_HAND_RIGHT_EXT;
        hci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
        return XR_SUCCEEDED(CreateHandTracker(session, &hci, &hand));
    }

    void Destroy()
    {
        if (session != XR_NULL_HANDLE) DestroySession(session);
        if (instance != XR_NULL_HANDLE) DestroyInstance(instance);
        session = XR_NULL_HANDLE;
        instance = XR_NULL_HANDLE;
    }
};

struct Frame
{
    XrTime predicted = 0;
    uint32_t viewCount = 0;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    XrSpaceLocation grip{XR_TYPE_SPACE_LOCATION};
    XrSpaceVelocity gripVelocity{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation localInView{XR_TYPE_SPACE_LOCATION};
    XrSpaceLocation gripInView{XR_TYPE_SPACE_LOCATION};
    XrSpaceLocation stageInView{XR_TYPE_SPACE_LOCATION};
    XrActionStateFloat trigger{XR_TYPE_ACTION_STATE_FLOAT};
    XrActionStateBoolean select{XR_TYPE_ACTION_STATE_BOOLEAN};
    XrActionStateBoolean menu{XR_TYPE_ACTION_STATE_BOOLEAN};
    XrActionStateVector2f stick{XR_TYPE_ACTION_STATE_VECTOR2F};
    XrActionStatePose gripPose{XR_TYPE_ACTION_STATE_POSE};
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT];
    XrHandJointLocationsEXT hand{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
    XrHandTrackingAimStateFB aim{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
    XrHandTrackingScaleFB scale{XR_TYPE_HAND_TRACKING_SCALE_FB};
    std::string profile;
};

// One app frame. The calls in the recorded set make 10 samples; "extra" adds questions only asked on replay.
Frame RunFrame(App& a, bool extra = false)
{
    Frame f;
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    a.WaitFrame(a.session, nullptr, &fs);
    f.predicted = fs.predictedDisplayTime;

    XrActiveActionSet active{a.set, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    a.SyncActions(a.session, &sync);

    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.subactionPath = a.right;
    gi.action = a.trigger;
    a.GetFloat(a.session, &gi, &f.trigger);
    gi.action = a.select;
    a.GetBoolean(a.session, &gi, &f.select);
    gi.action = a.stick;
    a.GetVector2(a.session, &gi, &f.stick);
    gi.action = a.gripPose;
    a.GetPose(a.session, &gi, &f.gripPose);

    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = f.predicted;
    vli.space = a.local;
    a.LocateViews(a.session, &vli, &f.viewState, 2, &f.viewCount, f.views);

    a.LocateSpace(a.view, a.local, f.predicted, &f.head);
    f.grip.next = &f.gripVelocity;
    a.LocateSpace(a.grip, a.local, f.predicted, &f.grip);
    a.LocateSpace(a.local, a.view, f.predicted, &f.localInView);

    f.hand.jointCount = XR_HAND_JOINT_COUNT_EXT;
    f.hand.jointLocations = f.joints;
    f.hand.next = &f.aim;
    f.aim.next = &f.scale;
    XrHandJointsLocateInfoEXT hli{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
    hli.baseSpace = a.local;
    hli.time = f.predicted;
    a.LocateHandJoints(a.hand, &hli, &f.hand);

    XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
    a.GetProfile(a.session, a.right, &ps);
    if (ps.interactionProfile != XR_NULL_PATH)
    {
        char text[XR_MAX_PATH_LENGTH];
        uint32_t n = 0;
        a.PathToString(a.instance, ps.interactionProfile, sizeof(text), &n, text);
        f.profile = text;
    }

    if (extra)
    {
        a.LocateSpace(a.grip, a.view, f.predicted, &f.gripInView);
        a.LocateSpace(a.stage, a.view, f.predicted, &f.stageInView);
        gi.action = a.menu;
        a.GetBoolean(a.session, &gi, &f.menu);
    }
    return f;
}

bool Near(const XrPosef& a, const XrPosef& b, float tol = 1e-3f)
{
    const float dp = std::fabs(a.position.x - b.position.x) + std::fabs(a.position.y - b.position.y) + std::fabs(a.position.z - b.position.z);
    const float dot = std::fabs(a.orientation.x * b.orientation.x + a.orientation.y * b.orientation.y +
                                a.orientation.z * b.orientation.z + a.orientation.w * b.orientation.w);
    return dp < tol && dot > 1.0f - tol;
}

std::string Str(const XrPosef& p)
{
    char t[160];
    std::snprintf(t, sizeof(t), "p(%.4f %.4f %.4f) q(%.4f %.4f %.4f %.4f)", p.position.x, p.position.y, p.position.z,
                  p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
    return t;
}

XrPosef Eye(int i)
{
    XrPosef e = Identity();
    e.position.x = i == 0 ? -fake::kEyeOffset : fake::kEyeOffset;
    return e;
}

bool PollProfileEvent(App& a)
{
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    const XrResult r = a.PollEvent(a.instance, &ev);
    return r == XR_SUCCESS && ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
}

constexpr int64_t kDt = 11111111;      // 90 Hz
constexpr double kDtS = kDt / 1e9;
constexpr int64_t kT0 = 1000000000000; // recording starts at 1000 s
constexpr int64_t kT1 = 5000000000000; // replay a long time later
constexpr int kFrames = 120;
constexpr int kSamplesPerFrame = 10;

const char* kTouch = "/interaction_profiles/oculus/touch_controller";
const char* kHands = "/interaction_profiles/ext/hand_interaction_ext";

int Scenario(PFN_xrGetInstanceProcAddr gipa, const CreateFn& create, const std::string& work)
{
    const std::string tape = work + "/session.tape";
    const std::string tape2 = work + "/rerecorded.tape";
    const std::string cut = work + "/cut.tape";

    // ---- Record ---------------------------------------------------------------------------------------------
    SetNow(kT0);
    gFake.setOrigin(kT0);
    gFake.setLive(0);
    App app;
    if (!app.Create(gipa, create))
    {
        CHECK(false, "create the app");
        return gFailures; // nothing else can run without an instance
    }
    CHECK(gLayer.instances() == 1, "one instance through the layer (%d)", gLayer.instances());
    CHECK(gLayer.Status().find("Fake Runtime") != std::string::npos, "status names the runtime: %s", gLayer.Status().c_str());
    CHECK(gLayer.state() == 0, "idle");

    CHECK(gLayer.recordStart(tape.c_str()) == 1, "record start");
    CHECK(gLayer.state() == 1, "recording");
    for (int i = 0; i < kFrames; ++i)
    {
        SetNow(kT0 + i * kDt);
        const Frame f = RunFrame(app);
        if (i == 50)
        {
            // A question with a timestamp from another clock (Unix time): answered live, never recorded.
            XrSpaceLocation odd{XR_TYPE_SPACE_LOCATION};
            app.LocateSpace(app.view, app.local, static_cast<XrTime>(1796000000) * 1000000000LL, &odd);
        }
        if (i == 45)
        {
            CHECK(Near(f.head.pose, fake::Head(45 * kDtS)), "live head while recording: %s", Str(f.head.pose).c_str());
            CHECK(f.select.currentState == XR_TRUE, "live select while recording");
        }
    }
    const int recorded = gLayer.recordStop();
    CHECK(recorded == kFrames * kSamplesPerFrame, "recorded %d samples", recorded);
    app.Destroy();
    CHECK(gLayer.instances() == 0, "instance gone");

    // ---- Next run: new handles, the "headset" is on the table --------------------------------------------------
    gFake.setLive(1);
    App b;
    CHECK(b.Create(gipa, create), "create the second app");
    SetNow(kT1);
    {
        const Frame f = RunFrame(b, true);
        CHECK(f.head.pose.position.x == 99.0f, "live answer before the replay");
    }

    CHECK(gLayer.replayStart(tape.c_str()) == kFrames * kSamplesPerFrame, "replay loads every sample");
    CHECK(gLayer.state() == 2, "replaying");
    CHECK(std::fabs(gLayer.tapeDuration() - (kFrames - 1) * kDtS) < 1e-6, "tape duration %.6f", gLayer.tapeDuration());

    // Paused between two recorded frames.
    const double tq = 45.5 * kDtS;
    gLayer.replayClock(tq, 0.0);
    SetNow(kT1 + kDt);
    {
        const Frame f = RunFrame(b, true);
        CHECK(f.viewCount == 2, "two views (%u)", f.viewCount);
        CHECK(Near(f.views[0].pose, Compose(Eye(0), fake::Head(tq))), "left eye %s", Str(f.views[0].pose).c_str());
        CHECK(Near(f.views[1].pose, Compose(Eye(1), fake::Head(tq))), "right eye %s", Str(f.views[1].pose).c_str());
        CHECK(std::fabs(f.views[0].fov.angleLeft + 0.9f) < 1e-5f, "fov");
        CHECK((f.viewState.viewStateFlags & XR_VIEW_STATE_POSITION_TRACKED_BIT) != 0, "view flags");
        CHECK(Near(f.head.pose, fake::Head(tq)), "head %s vs %s", Str(f.head.pose).c_str(), Str(fake::Head(tq)).c_str());
        CHECK(Near(f.grip.pose, fake::Grip(tq)), "grip %s", Str(f.grip.pose).c_str());
        CHECK(std::fabs(f.gripVelocity.linearVelocity.x - 0.3f * std::cos(tq)) < 1e-3f, "grip velocity %.4f", f.gripVelocity.linearVelocity.x);
        CHECK(Near(f.localInView.pose, Inverse(fake::Head(tq))), "LOCAL in VIEW %s", Str(f.localInView.pose).c_str());
        CHECK(Near(f.gripInView.pose, Compose(fake::Grip(tq), Inverse(fake::Head(tq)))), "grip in VIEW through LOCAL %s",
              Str(f.gripInView.pose).c_str());
        CHECK(f.stageInView.pose.position.x == 99.0f, "STAGE was never recorded: live");
        CHECK(f.trigger.isActive && std::fabs(f.trigger.currentState - fake::Trigger(45)) < 1e-6f, "trigger %.3f", f.trigger.currentState);
        CHECK(f.select.isActive && f.select.currentState == XR_TRUE, "select");
        CHECK(!f.select.changedSinceLastSync, "no change on the first replayed sync");
        CHECK(std::fabs(f.stick.currentState.x - fake::Stick(45).x) < 1e-6f, "stick");
        CHECK(f.gripPose.isActive, "grip pose active");
        CHECK(!f.menu.isActive, "an action that was never recorded is inactive");
        CHECK(f.hand.isActive, "hand active");
        CHECK(Near(f.joints[3].pose, fake::Joint(tq, 3)), "joint 3 %s", Str(f.joints[3].pose).c_str());
        CHECK(std::fabs(f.joints[3].radius - 0.013f) < 1e-6f, "joint radius");
        CHECK(std::fabs(f.aim.pinchStrengthIndex - 0.55f) < 1e-3f, "pinch %.3f", f.aim.pinchStrengthIndex);
        CHECK(f.aim.status != 0, "aim status");
        CHECK(std::fabs(f.scale.sensorOutput - 1.05f) < 1e-6f, "hand scale");
        CHECK(f.profile == kTouch, "profile %s", f.profile.c_str());
        XrSpaceLocation odd{XR_TYPE_SPACE_LOCATION};
        b.LocateSpace(b.view, b.local, static_cast<XrTime>(1796000000) * 1000000000LL, &odd);
        CHECK(Near(odd.pose, fake::Head(tq)), "a time from another clock is answered as now %s", Str(odd.pose).c_str());
    }
    CHECK(PollProfileEvent(b), "profile event after the replay started");
    CHECK(!PollProfileEvent(b), "only one");

    // Playing at speed 1 from 25.5 frames.
    SetNow(kT1 + 2 * kDt);
    gLayer.replayClock(25.5 * kDtS, 1.0);
    {
        const Frame f = RunFrame(b);
        CHECK(f.select.currentState == XR_FALSE, "select is up at frame 25");
    }
    SetNow(kT1 + 12 * kDt);
    {
        const double t = 35.5 * kDtS;
        const Frame f = RunFrame(b);
        CHECK(std::fabs(gLayer.replayTime() - t) < 1e-6, "replay time %.6f", gLayer.replayTime());
        CHECK(f.select.currentState == XR_TRUE && f.select.changedSinceLastSync, "select went down");
        CHECK(f.trigger.changedSinceLastSync, "trigger changed");
        CHECK(std::fabs(f.trigger.currentState - fake::Trigger(35)) < 1e-6f, "trigger at 35 %.3f", f.trigger.currentState);
        CHECK(Near(f.head.pose, fake::Head(t)), "head while playing %s", Str(f.head.pose).c_str());
    }

    // Paused: nothing changes between syncs.
    gLayer.replayClock(35.5 * kDtS, 0.0);
    SetNow(kT1 + 50 * kDt);
    {
        const Frame f = RunFrame(b);
        CHECK(f.select.currentState == XR_TRUE && !f.select.changedSinceLastSync, "paused: no change");
        CHECK(Near(f.head.pose, fake::Head(35.5 * kDtS)), "paused head");
    }

    // Seek past frame 50, where the recording switched from controllers to hands.
    while (PollProfileEvent(b)) {}
    gLayer.replayClock(55.5 * kDtS, 0.0);
    SetNow(kT1 + 60 * kDt);
    {
        RunFrame(b); // the sync sees the change
        CHECK(PollProfileEvent(b), "profile event when the tape switches to hands");
        const Frame f = RunFrame(b);
        CHECK(f.profile == kHands, "profile %s", f.profile.c_str());
    }

    // xrLocateSpaces with velocities.
    {
        XrSpace spaces[2] = {b.grip, b.view};
        XrSpaceLocationData data[2];
        XrSpaceVelocityData vdata[2];
        XrSpaceVelocities vels{XR_TYPE_SPACE_VELOCITIES};
        vels.velocityCount = 2;
        vels.velocities = vdata;
        XrSpaceLocations locs{XR_TYPE_SPACE_LOCATIONS};
        locs.next = &vels;
        locs.locationCount = 2;
        locs.locations = data;
        XrSpacesLocateInfo info{XR_TYPE_SPACES_LOCATE_INFO};
        info.baseSpace = b.local;
        info.time = (kT1 + 60 * kDt) + fake::kXrOffsetNs + fake::kLatencyNs;
        info.spaceCount = 2;
        info.spaces = spaces;
        CHECK(XR_SUCCEEDED(b.LocateSpaces(b.session, &info, &locs)), "xrLocateSpaces");
        const double t = 55.5 * kDtS;
        CHECK(Near(data[0].pose, fake::Grip(t)), "grip via xrLocateSpaces %s", Str(data[0].pose).c_str());
        CHECK(Near(data[1].pose, fake::Head(t)), "head via xrLocateSpaces %s", Str(data[1].pose).c_str());
        CHECK(std::fabs(vdata[0].linearVelocity.x - 0.3f * std::cos(t)) < 1e-3f, "grip velocity via xrLocateSpaces %.4f", vdata[0].linearVelocity.x);
    }

    // Two-call idiom.
    {
        XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = (kT1 + 60 * kDt) + fake::kXrOffsetNs + fake::kLatencyNs;
        vli.space = b.local;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 0;
        CHECK(b.LocateViews(b.session, &vli, &vs, 0, &n, nullptr) == XR_SUCCESS && n == 2, "view count query");
    }

    // A past time (the camera's capture time) lands on the matching moment of the tape.
    gLayer.replayClock(60.5 * kDtS, 1.0);
    {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const XrTime now = (kT1 + 60 * kDt) + fake::kXrOffsetNs + fake::kLatencyNs;
        b.LocateSpace(b.view, b.local, now - 10 * kDt, &loc);
        CHECK(Near(loc.pose, fake::Head(50.5 * kDtS)), "head 10 frames ago %s", Str(loc.pose).c_str());
    }

    // Recording during a replay writes what the app saw.
    const int64_t kT2 = kT1 + 1000 * kDt;
    SetNow(kT2);
    gLayer.replayClock(10.5 * kDtS, 1.0);
    CHECK(gLayer.recordStart(tape2.c_str()) == 1, "record during replay");
    CHECK(gLayer.state() == 3, "recording and replaying");
    for (int k = 0; k < 20; ++k)
    {
        SetNow(kT2 + k * kDt);
        RunFrame(b);
    }
    CHECK(gLayer.recordStop() == 20 * kSamplesPerFrame, "re-recorded samples");

    // Stop: live again, and the app hears about it.
    while (PollProfileEvent(b)) {}
    gLayer.replayStop();
    CHECK(gLayer.state() == 0, "idle after stop");
    CHECK(PollProfileEvent(b), "profile event after the replay stopped");
    {
        const Frame f = RunFrame(b, true);
        CHECK(f.head.pose.position.x == 99.0f, "live after stop");
        CHECK(!f.trigger.isActive, "live trigger after stop");
        CHECK(f.profile == "/interaction_profiles/khr/simple_controller", "live profile after stop: %s", f.profile.c_str());
    }

    // The re-recorded tape holds the replayed motion, shifted by where the replay started.
    CHECK(gLayer.replayStart(tape2.c_str()) == 20 * kSamplesPerFrame, "replay the re-recorded tape");
    gLayer.replayClock(5.5 * kDtS, 0.0);
    {
        const Frame f = RunFrame(b);
        CHECK(Near(f.head.pose, fake::Head(16.0 * kDtS)), "re-recorded head %s vs %s", Str(f.head.pose).c_str(),
              Str(fake::Head(16.0 * kDtS)).c_str());
    }
    gLayer.replayStop();

    // Looping wraps the internal clock.
    CHECK(gLayer.replayStart(tape.c_str()) > 0, "replay again");
    gLayer.replayLoop(1);
    gLayer.replayClock(gLayer.tapeDuration() + 0.3, 0.0);
    {
        const Frame f = RunFrame(b);
        CHECK(Near(f.head.pose, fake::Head(0.3)), "looped head %s", Str(f.head.pose).c_str());
    }
    gLayer.replayStop();

    // A tape cut short (the app was killed while recording) still plays what it has.
    {
        std::ifstream in(tape, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::ofstream out(cut, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size() * 6 / 10));
    }
    const int partial = gLayer.replayStart(cut.c_str());
    CHECK(partial > 0 && partial < kFrames * kSamplesPerFrame, "cut tape: %d samples", partial);
    gLayer.replayStop();

    CHECK(gLayer.replayStart((work + "/missing.tape").c_str()) == 0, "missing tape");
    CHECK(gLayer.Status().find("cannot open") != std::string::npos, "status says why: %s", gLayer.Status().c_str());
    CHECK(gLayer.state() == 0, "a failed start leaves the layer idle");

    b.Destroy();
    CHECK(gLayer.instances() == 0, "no instances at the end");
    return gFailures;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 5)
    {
        std::printf("usage: %s direct|loader <layer library> <fake runtime library> <work folder>\n", argv[0]);
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0); // keep every line if a test crashes
    const std::string mode = argv[1];
    Library layer, runtime;
    if (!layer.Open(argv[2]) || !gLayer.Load(layer)) return 2;
    if (!runtime.Open(argv[3]) || !gFake.Load(runtime)) return 2;
    CHECK(gLayer.version() == 1, "layer version");

    if (mode == "direct")
    {
        XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof(XrNegotiateLoaderInfo)};
        li.minInterfaceVersion = 1;
        li.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
        li.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
        li.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
        XrNegotiateApiLayerRequest req{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(XrNegotiateApiLayerRequest)};
        CHECK(gLayer.negotiate(&li, "XR_APILAYER_MXB_session_tape", &req) == XR_SUCCESS, "negotiate");
        XrNegotiateApiLayerRequest wrong = req;
        CHECK(gLayer.negotiate(&li, "XR_APILAYER_other", &wrong) != XR_SUCCESS, "wrong layer name refused");
        if (gFailures > 0) return 1;

        const PFN_xrCreateApiLayerInstance createLayer = req.createApiLayerInstance;
        const CreateFn create = [createLayer](const XrInstanceCreateInfo* info, XrInstance* instance) {
            XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION, sizeof(XrApiLayerNextInfo)};
            std::snprintf(next.layerName, sizeof(next.layerName), "XR_APILAYER_MXB_session_tape");
            next.nextGetInstanceProcAddr = gFake.gipa;
            next.nextCreateApiLayerInstance = gFake.createApiLayerInstance;
            next.next = nullptr;
            XrApiLayerCreateInfo ci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION, sizeof(XrApiLayerCreateInfo)};
            ci.nextInfo = &next;
            return createLayer(info, &ci, instance);
        };
        Scenario(req.getInstanceProcAddr, create, argv[4]);
    }
    else if (mode == "loader")
    {
#if defined(MXB_WITH_LOADER)
        const CreateFn create = [](const XrInstanceCreateInfo* info, XrInstance* instance) {
            const XrResult r = xrCreateInstance(info, instance);
            if (XR_FAILED(r)) std::printf("xrCreateInstance through the loader: %d\n", static_cast<int>(r));
            return r;
        };
        Scenario(&xrGetInstanceProcAddr, create, argv[4]);
#else
        std::printf("built without the loader\n");
        return 2;
#endif
    }
    else
    {
        std::printf("unknown mode %s\n", mode.c_str());
        return 2;
    }

    std::printf("%s: %d checks, %d failed\n", mode.c_str(), gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
