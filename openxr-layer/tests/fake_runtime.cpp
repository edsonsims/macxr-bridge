// SPDX-License-Identifier: MIT

#include "fake_runtime.h"

#include "../src/pose_math.h"

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace mxb;

namespace
{

std::mutex gMutex;
std::atomic<int64_t> gNow{1000000000000LL};
std::atomic<int> gLive{0};
std::atomic<int> gLiveQueries{0};
int64_t gOrigin = 0;
int gSyncs = 0;
uint64_t gNextHandle = 0x1000;

struct FakeSpace
{
    bool action = false;
    XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef offset = Identity();
};

std::map<uint64_t, FakeSpace> gSpaces;
std::map<uint64_t, std::string> gActions; // action handle -> action name
std::map<std::string, XrPath> gPathIds;
std::vector<std::string> gPathNames{""};

template <typename H>
H NewHandle()
{
    std::lock_guard<std::mutex> lock(gMutex);
    const uint64_t v = gNextHandle++;
    H h{};
    std::memcpy(&h, &v, sizeof(h) < sizeof(v) ? sizeof(h) : sizeof(v));
    return h;
}

template <typename H>
uint64_t Key(H h)
{
    uint64_t v = 0;
    std::memcpy(&v, &h, sizeof(h) < sizeof(v) ? sizeof(h) : sizeof(v));
    return v;
}

int Frame() { return gSyncs > 0 ? gSyncs - 1 : 0; }

double U(XrTime t) { return static_cast<double>(t - fake::kXrOffsetNs - fake::kLatencyNs - gOrigin) / 1e9; }

XrPosef LivePose()
{
    XrPosef p = Identity();
    p.position = {99.0f, 99.0f, 99.0f};
    return p;
}

XrPosef InLocal(const FakeSpace& s, double u)
{
    XrPosef p = Identity();
    if (s.action) p = fake::Grip(u);
    else if (s.type == XR_REFERENCE_SPACE_TYPE_VIEW) p = fake::Head(u);
    else if (s.type == XR_REFERENCE_SPACE_TYPE_STAGE) p = fake::Stage();
    return Compose(s.offset, p);
}

XrPath PathOf(const std::string& s)
{
    std::lock_guard<std::mutex> lock(gMutex);
    auto it = gPathIds.find(s);
    if (it != gPathIds.end()) return it->second;
    const XrPath id = gPathNames.size();
    gPathNames.push_back(s);
    gPathIds[s] = id;
    return id;
}

bool Locate(XrSpace space, XrSpace base, XrTime time, XrPosef* pose)
{
    std::lock_guard<std::mutex> lock(gMutex);
    auto a = gSpaces.find(Key(space));
    auto b = gSpaces.find(Key(base));
    if (a == gSpaces.end() || b == gSpaces.end()) return false;
    if (gLive.load())
    {
        ++gLiveQueries;
        *pose = LivePose();
        return true;
    }
    const double u = U(time);
    *pose = Compose(InLocal(a->second, u), Inverse(InLocal(b->second, u)));
    return true;
}

constexpr uint64_t kAllLocation = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                  XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;

XrVector3f Linear(XrTime t) { return {static_cast<float>(0.3 * std::cos(U(t))), 0.0f, -0.2f}; }

// --- Functions ------------------------------------------------------------------------------------------------

XRAPI_ATTR XrResult XRAPI_CALL EnumerateInstanceExtensionProperties(const char*, uint32_t capacity, uint32_t* count, XrExtensionProperties* props)
{
    static const char* kNames[] = {XR_EXT_HAND_TRACKING_EXTENSION_NAME, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME,
                                   XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME, XR_KHR_LOCATE_SPACES_EXTENSION_NAME};
    const uint32_t n = 4;
    if (count != nullptr) *count = n;
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < n) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; ++i)
    {
        std::snprintf(props[i].extensionName, sizeof(props[i].extensionName), "%s", kNames[i]);
        props[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL CreateInstance(const XrInstanceCreateInfo*, XrInstance* instance)
{
    *instance = NewHandle<XrInstance>();
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroyInstance(XrInstance) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL GetInstanceProperties(XrInstance, XrInstanceProperties* props)
{
    props->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    std::snprintf(props->runtimeName, sizeof(props->runtimeName), "Fake Runtime");
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL StringToPath(XrInstance, const char* s, XrPath* path)
{
    *path = PathOf(s);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL PathToString(XrInstance, XrPath path, uint32_t capacity, uint32_t* count, char* buffer)
{
    std::string s;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        if (path == XR_NULL_PATH || path >= gPathNames.size()) return XR_ERROR_PATH_INVALID;
        s = gPathNames[path];
    }
    *count = static_cast<uint32_t>(s.size() + 1);
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < s.size() + 1) return XR_ERROR_SIZE_INSUFFICIENT;
    std::memcpy(buffer, s.c_str(), s.size() + 1);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL CreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* session)
{
    *session = NewHandle<XrSession>();
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroySession(XrSession) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL CreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo* info, XrSpace* space)
{
    *space = NewHandle<XrSpace>();
    FakeSpace s;
    s.type = info->referenceSpaceType;
    s.offset = info->poseInReferenceSpace;
    std::lock_guard<std::mutex> lock(gMutex);
    gSpaces[Key(*space)] = s;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL CreateActionSpace(XrSession, const XrActionSpaceCreateInfo* info, XrSpace* space)
{
    *space = NewHandle<XrSpace>();
    FakeSpace s;
    s.action = true;
    s.offset = info->poseInActionSpace;
    std::lock_guard<std::mutex> lock(gMutex);
    gSpaces[Key(*space)] = s;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroySpace(XrSpace space)
{
    std::lock_guard<std::mutex> lock(gMutex);
    gSpaces.erase(Key(space));
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL CreateActionSet(XrInstance, const XrActionSetCreateInfo*, XrActionSet* set)
{
    *set = NewHandle<XrActionSet>();
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroyActionSet(XrActionSet) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL CreateAction(XrActionSet, const XrActionCreateInfo* info, XrAction* action)
{
    *action = NewHandle<XrAction>();
    std::lock_guard<std::mutex> lock(gMutex);
    gActions[Key(*action)] = info->actionName;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroyAction(XrAction action)
{
    std::lock_guard<std::mutex> lock(gMutex);
    gActions.erase(Key(action));
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL SyncActions(XrSession, const XrActionsSyncInfo*)
{
    std::lock_guard<std::mutex> lock(gMutex);
    ++gSyncs;
    return XR_SUCCESS;
}

std::string ActionName(XrAction a)
{
    std::lock_guard<std::mutex> lock(gMutex);
    auto it = gActions.find(Key(a));
    return it != gActions.end() ? it->second : std::string();
}

XRAPI_ATTR XrResult XRAPI_CALL GetActionStateBoolean(XrSession, const XrActionStateGetInfo* info, XrActionStateBoolean* state)
{
    const std::string name = ActionName(info->action);
    const bool live = gLive.load() != 0;
    if (live) ++gLiveQueries;
    state->isActive = live ? XR_FALSE : XR_TRUE;
    state->currentState = !live && (name == "select" ? fake::Select(Frame()) : (Frame() % 2) == 1) ? XR_TRUE : XR_FALSE;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL GetActionStateFloat(XrSession, const XrActionStateGetInfo*, XrActionStateFloat* state)
{
    const bool live = gLive.load() != 0;
    if (live) ++gLiveQueries;
    state->isActive = live ? XR_FALSE : XR_TRUE;
    state->currentState = live ? 0.0f : fake::Trigger(Frame());
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL GetActionStateVector2f(XrSession, const XrActionStateGetInfo*, XrActionStateVector2f* state)
{
    const bool live = gLive.load() != 0;
    if (live) ++gLiveQueries;
    state->isActive = live ? XR_FALSE : XR_TRUE;
    state->currentState = live ? XrVector2f{0.0f, 0.0f} : fake::Stick(Frame());
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL GetActionStatePose(XrSession, const XrActionStateGetInfo*, XrActionStatePose* state)
{
    state->isActive = gLive.load() ? XR_FALSE : XR_TRUE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL GetCurrentInteractionProfile(XrSession, XrPath, XrInteractionProfileState* state)
{
    state->interactionProfile = PathOf(gLive.load() ? "/interaction_profiles/khr/simple_controller" : fake::Profile(Frame()));
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL PollEvent(XrInstance, XrEventDataBuffer*) { return XR_EVENT_UNAVAILABLE; }

XRAPI_ATTR XrResult XRAPI_CALL WaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* state)
{
    state->predictedDisplayTime = gNow.load() + fake::kXrOffsetNs + fake::kLatencyNs;
    state->predictedDisplayPeriod = 11111111;
    state->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* viewState, uint32_t capacity,
                                           uint32_t* count, XrView* views)
{
    *count = 2;
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    // The head in the base space, from a VIEW space the fake keeps for itself.
    XrPosef head = Identity();
    {
        std::lock_guard<std::mutex> lock(gMutex);
        auto b = gSpaces.find(Key(info->space));
        if (b == gSpaces.end()) return XR_ERROR_HANDLE_INVALID;
        if (gLive.load()) head = LivePose();
        else
        {
            FakeSpace v;
            v.type = XR_REFERENCE_SPACE_TYPE_VIEW;
            const double u = U(info->displayTime);
            head = Compose(InLocal(v, u), Inverse(InLocal(b->second, u)));
        }
    }
    if (gLive.load()) ++gLiveQueries;
    viewState->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                                XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    for (int i = 0; i < 2; ++i)
    {
        XrPosef eye = Identity();
        eye.position.x = i == 0 ? -fake::kEyeOffset : fake::kEyeOffset;
        views[i].pose = Compose(eye, head);
        views[i].fov = {-0.9f, 0.8f, 0.7f, -0.75f};
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL LocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* location)
{
    XrPosef pose;
    if (!Locate(space, base, time, &pose)) return XR_ERROR_HANDLE_INVALID;
    location->locationFlags = kAllLocation;
    location->pose = pose;
    for (auto* p = static_cast<XrBaseOutStructure*>(location->next); p != nullptr; p = p->next)
    {
        if (p->type != XR_TYPE_SPACE_VELOCITY) continue;
        auto* v = reinterpret_cast<XrSpaceVelocity*>(p);
        v->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
        v->linearVelocity = gLive.load() ? XrVector3f{9.0f, 9.0f, 9.0f} : Linear(time);
        v->angularVelocity = {0.0f, 0.25f, 0.0f};
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL LocateSpaces(XrSession, const XrSpacesLocateInfo* info, XrSpaceLocations* locations)
{
    XrSpaceVelocities* vels = nullptr;
    for (auto* p = static_cast<XrBaseOutStructure*>(locations->next); p != nullptr; p = p->next)
        if (p->type == XR_TYPE_SPACE_VELOCITIES) vels = reinterpret_cast<XrSpaceVelocities*>(p);
    for (uint32_t i = 0; i < info->spaceCount && i < locations->locationCount; ++i)
    {
        XrPosef pose;
        if (!Locate(info->spaces[i], info->baseSpace, info->time, &pose)) return XR_ERROR_HANDLE_INVALID;
        locations->locations[i].locationFlags = kAllLocation;
        locations->locations[i].pose = pose;
        if (vels != nullptr && i < vels->velocityCount)
        {
            vels->velocities[i].velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT;
            vels->velocities[i].linearVelocity = gLive.load() ? XrVector3f{9.0f, 9.0f, 9.0f} : Linear(info->time);
            vels->velocities[i].angularVelocity = {0.0f, 0.0f, 0.0f};
        }
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL CreateHandTracker(XrSession, const XrHandTrackerCreateInfoEXT*, XrHandTrackerEXT* tracker)
{
    *tracker = NewHandle<XrHandTrackerEXT>();
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL DestroyHandTracker(XrHandTrackerEXT) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL LocateHandJoints(XrHandTrackerEXT, const XrHandJointsLocateInfoEXT* info, XrHandJointLocationsEXT* locations)
{
    const bool live = gLive.load() != 0;
    if (live) ++gLiveQueries;
    XrPosef baseInLocal = Identity();
    {
        std::lock_guard<std::mutex> lock(gMutex);
        auto b = gSpaces.find(Key(info->baseSpace));
        if (b == gSpaces.end()) return XR_ERROR_HANDLE_INVALID;
        baseInLocal = InLocal(b->second, U(info->time));
    }
    const double u = U(info->time);
    locations->isActive = live ? XR_FALSE : XR_TRUE;
    for (uint32_t j = 0; j < locations->jointCount; ++j)
    {
        locations->jointLocations[j].locationFlags = live ? 0 : kAllLocation;
        locations->jointLocations[j].pose = live ? LivePose() : Compose(fake::Joint(u, static_cast<int>(j)), Inverse(baseInLocal));
        locations->jointLocations[j].radius = 0.01f + 0.001f * j;
    }
    for (auto* p = static_cast<XrBaseOutStructure*>(locations->next); p != nullptr; p = p->next)
    {
        if (p->type == XR_TYPE_HAND_TRACKING_AIM_STATE_FB)
        {
            auto* aim = reinterpret_cast<XrHandTrackingAimStateFB*>(p);
            aim->status = live ? 0 : (XR_HAND_TRACKING_AIM_COMPUTED_BIT_FB | XR_HAND_TRACKING_AIM_VALID_BIT_FB);
            aim->aimPose = live ? LivePose() : Compose(fake::Joint(u, 0), Inverse(baseInLocal));
            int frame = 0;
            {
                std::lock_guard<std::mutex> lock(gMutex);
                frame = Frame();
            }
            aim->pinchStrengthIndex = live ? 0.0f : fake::Pinch(frame);
            aim->pinchStrengthMiddle = aim->pinchStrengthRing = aim->pinchStrengthLittle = 0.0f;
        }
        else if (p->type == XR_TYPE_HAND_TRACKING_SCALE_FB)
        {
            auto* scale = reinterpret_cast<XrHandTrackingScaleFB*>(p);
            scale->sensorOutput = live ? 0.5f : 1.05f;
            scale->currentOutput = live ? 0.5f : 1.0f;
        }
    }
    return XR_SUCCESS;
}

struct Fn
{
    const char* name;
    PFN_xrVoidFunction fn;
};

#define FAKE_FN(api, impl) {api, reinterpret_cast<PFN_xrVoidFunction>(&impl)}
const Fn kFunctions[] = {
    FAKE_FN("xrEnumerateInstanceExtensionProperties", EnumerateInstanceExtensionProperties),
    FAKE_FN("xrCreateInstance", CreateInstance),
    FAKE_FN("xrDestroyInstance", DestroyInstance),
    FAKE_FN("xrGetInstanceProperties", GetInstanceProperties),
    FAKE_FN("xrStringToPath", StringToPath),
    FAKE_FN("xrPathToString", PathToString),
    FAKE_FN("xrCreateSession", CreateSession),
    FAKE_FN("xrDestroySession", DestroySession),
    FAKE_FN("xrCreateReferenceSpace", CreateReferenceSpace),
    FAKE_FN("xrCreateActionSpace", CreateActionSpace),
    FAKE_FN("xrDestroySpace", DestroySpace),
    FAKE_FN("xrCreateActionSet", CreateActionSet),
    FAKE_FN("xrDestroyActionSet", DestroyActionSet),
    FAKE_FN("xrCreateAction", CreateAction),
    FAKE_FN("xrDestroyAction", DestroyAction),
    FAKE_FN("xrSyncActions", SyncActions),
    FAKE_FN("xrGetActionStateBoolean", GetActionStateBoolean),
    FAKE_FN("xrGetActionStateFloat", GetActionStateFloat),
    FAKE_FN("xrGetActionStateVector2f", GetActionStateVector2f),
    FAKE_FN("xrGetActionStatePose", GetActionStatePose),
    FAKE_FN("xrGetCurrentInteractionProfile", GetCurrentInteractionProfile),
    FAKE_FN("xrPollEvent", PollEvent),
    FAKE_FN("xrWaitFrame", WaitFrame),
    FAKE_FN("xrLocateViews", LocateViews),
    FAKE_FN("xrLocateSpace", LocateSpace),
    FAKE_FN("xrLocateSpaces", LocateSpaces),
    FAKE_FN("xrLocateSpacesKHR", LocateSpaces),
    FAKE_FN("xrCreateHandTrackerEXT", CreateHandTracker),
    FAKE_FN("xrDestroyHandTrackerEXT", DestroyHandTracker),
    FAKE_FN("xrLocateHandJointsEXT", LocateHandJoints),
};
#undef FAKE_FN

} // namespace

extern "C" {

FAKE_API void fake_set_now(int64_t ns) { gNow.store(ns); }

FAKE_API void fake_set_live(int live) { gLive.store(live); }

FAKE_API void fake_set_origin(int64_t ns)
{
    std::lock_guard<std::mutex> lock(gMutex);
    gOrigin = ns;
    gSyncs = 0;
}

FAKE_API int fake_live_queries(void) { return gLiveQueries.load(); }

FAKE_API XrResult XRAPI_CALL fake_get_instance_proc_addr(XrInstance, const char* name, PFN_xrVoidFunction* function)
{
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0)
    {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_get_instance_proc_addr);
        return XR_SUCCESS;
    }
    for (const Fn& f : kFunctions)
    {
        if (std::strcmp(f.name, name) == 0)
        {
            *function = f.fn;
            return XR_SUCCESS;
        }
    }
    *function = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

FAKE_API XrResult XRAPI_CALL fake_create_api_layer_instance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo*, XrInstance* instance)
{
    return CreateInstance(info, instance);
}

FAKE_API XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* loaderInfo, XrNegotiateRuntimeRequest* request)
{
    if (loaderInfo == nullptr || request == nullptr || request->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST)
        return XR_ERROR_INITIALIZATION_FAILED;
    request->runtimeInterfaceVersion = 1;
    request->runtimeApiVersion = XR_CURRENT_API_VERSION < loaderInfo->maxApiVersion ? XR_CURRENT_API_VERSION : loaderInfo->maxApiVersion;
    request->getInstanceProcAddr = &fake_get_instance_proc_addr;
    return XR_SUCCESS;
}

} // extern "C"
