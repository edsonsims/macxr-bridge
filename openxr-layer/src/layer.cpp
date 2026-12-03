// SPDX-License-Identifier: MIT
//
// MacXR Bridge OpenXR layer: XR_APILAYER_MXB_session_tape.
//
// Records what the app asks the runtime about tracking and input, and answers those questions from a tape during
// a replay. It works with any OpenXR runtime because it only touches the API between the app and the runtime:
//
//   xrLocateViews, xrLocateSpace, xrLocateSpaces(KHR)   head, eyes, controllers, anything with a named space
//   xrSyncActions, xrGetActionState*                     buttons, triggers, sticks, pinches, microgestures
//   xrLocateHandJointsEXT (+ FB aim and scale)            hand joints, pinch strength, aim pose
//   xrGetCurrentInteractionProfile, xrPollEvent           controllers vs hands, profile change events
//
// Handles change from run to run, so every handle is named: reference spaces by type ("ref:LOCAL"), action
// spaces by action set, action and subaction path, hand trackers by hand and joint set. Spaces the layer cannot
// name (anchors, scene entities) are always answered live by the runtime.
//
// Time: samples are stamped in "tape time", seconds since recording started, on the layer's steady clock. An
// XrTime is turned into steady time with the offset measured at each xrWaitFrame, so a question about a past
// time (the passthrough camera's capture time) lands on the right moment of the tape too.

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include "mxb_layer.h"
#include "pose_math.h"
#include "tape.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

using namespace mxb;

namespace
{

constexpr const char* kLayerName = "XR_APILAYER_MXB_session_tape";
constexpr int kLayerVersion = 1;

// ---------------------------------------------------------------------------------------------------------------
// Utilities

template <typename H>
uint64_t HK(H handle)
{
    uint64_t v = 0;
    std::memcpy(&v, &handle, sizeof(handle) < sizeof(v) ? sizeof(handle) : sizeof(v));
    return v;
}

template <typename H>
H FromHK(uint64_t v)
{
    H handle{};
    std::memcpy(&handle, &v, sizeof(handle) < sizeof(v) ? sizeof(handle) : sizeof(v));
    return handle;
}

std::string GetEnv(const char* name)
{
#if defined(_WIN32)
    wchar_t wname[128];
    const int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 128);
    if (n <= 0) return {};
    const DWORD size = GetEnvironmentVariableW(wname, nullptr, 0);
    if (size == 0) return {};
    std::wstring value(size, L'\0');
    const DWORD got = GetEnvironmentVariableW(wname, &value[0], size);
    value.resize(got);
    const int len = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, &out[0], len, nullptr, nullptr);
    out.resize(static_cast<size_t>(len - 1));
    return out;
#else
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
#endif
}

std::mutex gLogMutex;
std::string gLastMessage;

void Log(const char* format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    static const std::string logPath = GetEnv("MXB_LAYER_LOG");
    std::lock_guard<std::mutex> lock(gLogMutex);
    gLastMessage = text;
    std::fprintf(stderr, "[MXB layer] %s\n", text);
#if defined(_WIN32)
    OutputDebugStringA("[MXB layer] ");
    OutputDebugStringA(text);
    OutputDebugStringA("\n");
#endif
    if (!logPath.empty())
    {
        if (FILE* f = OpenFileUtf8(logPath, "ab"))
        {
            std::fprintf(f, "%s\n", text);
            std::fclose(f);
        }
    }
}

std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                char b[8];
                std::snprintf(b, sizeof(b), "\\u%04x", c);
                out += b;
            }
            else
            {
                out += c;
            }
        }
    }
    return out;
}

template <typename T>
T* FindNext(void* next, XrStructureType type)
{
    auto* p = static_cast<XrBaseOutStructure*>(next);
    while (p != nullptr)
    {
        if (p->type == type) return reinterpret_cast<T*>(p);
        p = p->next;
    }
    return nullptr;
}

// Pose suffix for a space key: empty for identity, otherwise the pose in 0.1 mm / 1e-4 units (no locale).
std::string PoseSuffix(const XrPosef& p)
{
    const float v[7] = {p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z,
                        p.orientation.w};
    long long q[7];
    bool identity = true;
    for (int i = 0; i < 7; ++i)
    {
        q[i] = static_cast<long long>(std::llround(static_cast<double>(v[i]) * 10000.0));
        const long long expected = i == 6 ? 10000 : 0;
        if (q[i] != expected) identity = false;
    }
    if (identity) return {};
    char text[160];
    std::snprintf(text, sizeof(text), "@%lld,%lld,%lld,%lld,%lld,%lld,%lld", q[0], q[1], q[2], q[3], q[4], q[5], q[6]);
    return text;
}

std::string ReferenceSpaceName(XrReferenceSpaceType type)
{
    switch (static_cast<int>(type))
    {
    case XR_REFERENCE_SPACE_TYPE_VIEW: return "VIEW";
    case XR_REFERENCE_SPACE_TYPE_LOCAL: return "LOCAL";
    case XR_REFERENCE_SPACE_TYPE_STAGE: return "STAGE";
    case 1000426000: return "LOCAL_FLOOR";
    case 1000038000: return "UNBOUNDED";
    default: return std::to_string(static_cast<int>(type));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Dispatch: the next layer's (or the runtime's) functions for one instance.
//
// Plain data on purpose (offsetof below). Never freed: another thread may still be inside a call when the
// instance is destroyed, and an instance costs a few hundred bytes.

struct Dispatch
{
    XrInstance instance;
    PFN_xrGetInstanceProcAddr next;
    char runtimeName[XR_MAX_RUNTIME_NAME_SIZE];
    char appName[XR_MAX_APPLICATION_NAME_SIZE];

    PFN_xrDestroyInstance xrDestroyInstance;
    PFN_xrCreateSession xrCreateSession;
    PFN_xrDestroySession xrDestroySession;
    PFN_xrCreateReferenceSpace xrCreateReferenceSpace;
    PFN_xrCreateActionSpace xrCreateActionSpace;
    PFN_xrDestroySpace xrDestroySpace;
    PFN_xrCreateActionSet xrCreateActionSet;
    PFN_xrDestroyActionSet xrDestroyActionSet;
    PFN_xrCreateAction xrCreateAction;
    PFN_xrDestroyAction xrDestroyAction;
    PFN_xrSyncActions xrSyncActions;
    PFN_xrGetActionStateBoolean xrGetActionStateBoolean;
    PFN_xrGetActionStateFloat xrGetActionStateFloat;
    PFN_xrGetActionStateVector2f xrGetActionStateVector2f;
    PFN_xrGetActionStatePose xrGetActionStatePose;
    PFN_xrGetCurrentInteractionProfile xrGetCurrentInteractionProfile;
    PFN_xrPollEvent xrPollEvent;
    PFN_xrWaitFrame xrWaitFrame;
    PFN_xrLocateViews xrLocateViews;
    PFN_xrLocateSpace xrLocateSpace;
    PFN_xrLocateSpaces xrLocateSpaces;
    PFN_xrLocateSpacesKHR xrLocateSpacesKHR;
    PFN_xrCreateHandTrackerEXT xrCreateHandTrackerEXT;
    PFN_xrDestroyHandTrackerEXT xrDestroyHandTrackerEXT;
    PFN_xrLocateHandJointsEXT xrLocateHandJointsEXT;

    // Used by the layer itself.
    PFN_xrPathToString xrPathToString;
    PFN_xrStringToPath xrStringToPath;
    PFN_xrGetInstanceProperties xrGetInstanceProperties;
};

struct SessionInfo
{
    Dispatch* d = nullptr;
    XrSession handle = XR_NULL_HANDLE;
    // Tape time of the last two xrSyncActions while replaying (action values and their changes are read there).
    bool synced = false;
    double syncTape = 0.0;
    double prevSyncTape = 0.0;
    // Tape time of the last xrSyncActions while recording (action samples are stamped with it).
    double recordSyncTape = 0.0;
    bool profileEvent = false;
    std::unordered_map<std::string, std::string> profiles;
    std::unordered_map<std::string, XrTime> lastChange;
};

struct SpaceInfo
{
    Dispatch* d = nullptr;
    uint64_t session = 0;
    std::string key;
    bool action = false;
};

struct ActionSetInfo
{
    Dispatch* d = nullptr;
    std::string name;
};

struct ActionInfo
{
    Dispatch* d = nullptr;
    uint64_t set = 0;
    std::string key;
};

struct HandInfo
{
    Dispatch* d = nullptr;
    uint64_t session = 0;
    std::string key;
};

struct State
{
    std::mutex mutex;
    std::unordered_map<uint64_t, Dispatch*> instances;
    Dispatch* last = nullptr;
    std::unordered_map<uint64_t, SessionInfo> sessions;
    std::unordered_map<uint64_t, SpaceInfo> spaces;
    std::unordered_map<uint64_t, ActionSetInfo> actionSets;
    std::unordered_map<uint64_t, ActionInfo> actions;
    std::unordered_map<uint64_t, HandInfo> hands;
    std::unordered_map<uint64_t, std::string> paths;

    // XrTime -> steady clock. offset = predictedDisplayTime - steady now, at each xrWaitFrame (smoothed).
    bool haveOffset = false;
    bool offsetFromFrame = false;
    int64_t offsetBase = 0;
    double offsetDelta = 0.0;

    std::unique_ptr<TapeWriter> writer;
    std::string recordPath;
    int64_t recordStartNs = 0;

    std::unique_ptr<TapeReader> tape;
    std::string replayPath;
    double clockT = 0.0;
    double clockSpeed = 1.0;
    int64_t clockSetNs = 0;
    bool loop = false;
    // Indexes of the loaded tape.
    std::set<std::string> spaceNodes;
    std::vector<const Stream*> viewStreams;
    std::vector<const Stream*> handStreams;
    std::vector<const Stream*> profileStreams;

    uint64_t replayedAnswers = 0;
    uint64_t neutralAnswers = 0;
    uint64_t liveAnswers = 0;
};

State& S()
{
    static State* state = new State(); // never destroyed: the layer can be unloaded in any order
    return *state;
}

std::atomic<bool> gRecording{false};
std::atomic<bool> gReplaying{false};
std::atomic<int64_t> gTestNow{-1};
std::atomic<int> gInstanceCount{0};

int64_t NowNs()
{
    const int64_t t = gTestNow.load();
    if (t >= 0) return t;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// --- Under S().mutex -------------------------------------------------------------------------------------------

void NoteFrame(State& s, XrTime predictedDisplayTime, int64_t now)
{
    const int64_t sample = static_cast<int64_t>(predictedDisplayTime) - now;
    if (!s.offsetFromFrame)
    {
        s.offsetBase = sample;
        s.offsetDelta = 0.0;
        s.haveOffset = true;
        s.offsetFromFrame = true;
        return;
    }
    s.offsetDelta += 0.1 * (static_cast<double>(sample - s.offsetBase) - s.offsetDelta);
}

double SteadyOf(State& s, XrTime time)
{
    if (!s.haveOffset)
    {
        // No frame yet: take this question as being about "now".
        s.offsetBase = static_cast<int64_t>(time) - NowNs();
        s.offsetDelta = 0.0;
        s.haveOffset = true;
    }
    return static_cast<double>(static_cast<int64_t>(time) - s.offsetBase) - s.offsetDelta;
}

XrTime XrTimeNow(State& s)
{
    if (!s.haveOffset) return 0;
    return static_cast<XrTime>(NowNs() + s.offsetBase + static_cast<int64_t>(s.offsetDelta));
}

double RecordTime(const State& s, double steadyNs) { return (steadyNs - static_cast<double>(s.recordStartNs)) / 1e9; }

// Questions about a time this far from now use another clock (some engines pass a camera or system timestamp as an
// XrTime): they are not recorded, and a replay answers them as if they were about now.
constexpr double kMaxSkewNs = 10e9;

bool NearNow(double steadyNs) { return std::fabs(steadyNs - static_cast<double>(NowNs())) <= kMaxSkewNs; }

double ReplayTime(const State& s, double steadyNs)
{
    if (std::fabs(steadyNs - static_cast<double>(NowNs())) > kMaxSkewNs) steadyNs = static_cast<double>(NowNs());
    double t = s.clockT + (steadyNs - static_cast<double>(s.clockSetNs)) / 1e9 * s.clockSpeed;
    if (s.loop && s.tape)
    {
        const double start = std::min(0.0, s.tape->StartTime());
        const double length = s.tape->EndTime() - start;
        if (length > 1e-3)
        {
            t = std::fmod(t - start, length);
            if (t < 0.0) t += length;
            t += start;
        }
    }
    return t;
}

Dispatch* InstanceDispatch(State& s, XrInstance instance)
{
    auto it = s.instances.find(HK(instance));
    return it != s.instances.end() ? it->second : nullptr;
}

Dispatch* SessionDispatch(State& s, XrSession session)
{
    auto it = s.sessions.find(HK(session));
    return it != s.sessions.end() ? it->second.d : s.last;
}

std::string SpaceKey(State& s, XrSpace space, bool* action = nullptr)
{
    auto it = s.spaces.find(HK(space));
    if (it == s.spaces.end()) return {};
    if (action != nullptr) *action = it->second.action;
    return it->second.key;
}

// ---------------------------------------------------------------------------------------------------------------
// Paths (no lock held: calls into the runtime)

std::string PathString(Dispatch* d, XrPath path)
{
    if (path == XR_NULL_PATH) return "*";
    State& s = S();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.paths.find(path);
        if (it != s.paths.end()) return it->second;
    }
    if (d == nullptr || d->xrPathToString == nullptr) return "#" + std::to_string(path);
    char text[XR_MAX_PATH_LENGTH] = {};
    uint32_t count = 0;
    if (XR_FAILED(d->xrPathToString(d->instance, path, sizeof(text), &count, text))) return "#" + std::to_string(path);
    std::string out(text);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.paths[path] = out;
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Tape reading (under S().mutex)

SpaceRec SampleSpace(const Stream& st, double t)
{
    size_t a = 0, b = 0;
    float f = 0.0f;
    st.Bracket(t, &a, &b, &f);
    SpaceRec ra{}, rb{};
    std::memcpy(&ra, st.Sample(a), std::min<size_t>(sizeof(ra), st.Size(a)));
    if (a == b || f <= 0.0f) return ra;
    std::memcpy(&rb, st.Sample(b), std::min<size_t>(sizeof(rb), st.Size(b)));
    constexpr uint64_t kValid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((ra.locationFlags & kValid) != kValid || (rb.locationFlags & kValid) != kValid) return ra;
    SpaceRec out = ra;
    out.pose = Lerp(ra.pose, rb.pose, f);
    if (ra.hasVelocity && rb.hasVelocity)
    {
        out.linearVelocity = Lerp(ra.linearVelocity, rb.linearVelocity, f);
        out.angularVelocity = Lerp(ra.angularVelocity, rb.angularVelocity, f);
    }
    return out;
}

// sk in bk, straight from one stream (either direction).
bool DirectSpace(State& s, const std::string& sk, const std::string& bk, double t, SpaceRec* out)
{
    if (const Stream* st = s.tape->Find("space|" + sk + "|" + bk))
    {
        *out = SampleSpace(*st, t);
        return true;
    }
    if (const Stream* st = s.tape->Find("space|" + bk + "|" + sk))
    {
        const SpaceRec r = SampleSpace(*st, t);
        *out = r;
        out->pose = Inverse(r.pose);
        out->hasVelocity = 0;
        out->velocityFlags = 0;
        return true;
    }
    return false;
}

// sk in bk from the tape: directly, inverted, or through one other recorded space.
bool ResolveSpace(State& s, const std::string& sk, const std::string& bk, double t, SpaceRec* out)
{
    if (sk == bk)
    {
        *out = SpaceRec{};
        out->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                             XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        out->pose = Identity();
        out->hasVelocity = 1;
        out->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
        return true;
    }
    if (DirectSpace(s, sk, bk, t, out)) return true;
    for (const std::string& x : s.spaceNodes)
    {
        if (x == sk || x == bk) continue;
        SpaceRec a{}, b{};
        if (DirectSpace(s, sk, x, t, &a) && DirectSpace(s, x, bk, t, &b))
        {
            *out = a;
            out->pose = Compose(a.pose, b.pose);
            out->locationFlags = a.locationFlags & b.locationFlags;
            out->hasVelocity = 0;
            out->velocityFlags = 0;
            return true;
        }
    }
    return false;
}

struct ViewsSample
{
    uint64_t flags = 0;
    std::vector<ViewRec> views;
};

ViewsSample DecodeViews(const Stream& st, size_t i)
{
    ViewsSample out;
    ViewsHeader h{};
    if (st.Size(i) < sizeof(h)) return out;
    std::memcpy(&h, st.Sample(i), sizeof(h));
    const uint32_t n = std::min<uint32_t>(h.viewCount, static_cast<uint32_t>((st.Size(i) - sizeof(h)) / sizeof(ViewRec)));
    out.flags = h.viewStateFlags;
    out.views.resize(n);
    if (n > 0) std::memcpy(out.views.data(), st.Sample(i) + sizeof(h), n * sizeof(ViewRec));
    return out;
}

ViewsSample SampleViews(const Stream& st, double t)
{
    size_t a = 0, b = 0;
    float f = 0.0f;
    st.Bracket(t, &a, &b, &f);
    ViewsSample va = DecodeViews(st, a);
    if (a == b || f <= 0.0f) return va;
    const ViewsSample vb = DecodeViews(st, b);
    constexpr uint64_t kValid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    if (va.views.size() != vb.views.size() || (va.flags & kValid) != kValid || (vb.flags & kValid) != kValid) return va;
    for (size_t i = 0; i < va.views.size(); ++i)
    {
        va.views[i].pose = Lerp(va.views[i].pose, vb.views[i].pose, f);
        va.views[i].fov = Lerp(va.views[i].fov, vb.views[i].fov, f);
    }
    return va;
}

struct HandSample
{
    HandHeader header{};
    std::vector<JointRec> joints;
    std::vector<JointVelocityRec> velocities;
    AimRec aim{};
    ScaleRec scale{};
};

HandSample DecodeHand(const Stream& st, size_t i)
{
    HandSample out;
    const uint8_t* p = st.Sample(i);
    const uint8_t* end = p + st.Size(i);
    if (static_cast<size_t>(end - p) < sizeof(HandHeader)) return out;
    std::memcpy(&out.header, p, sizeof(HandHeader));
    p += sizeof(HandHeader);
    const uint32_t n = std::min<uint32_t>(out.header.jointCount, 64);
    if (static_cast<size_t>(end - p) < n * sizeof(JointRec)) return HandSample{};
    out.joints.resize(n);
    std::memcpy(out.joints.data(), p, n * sizeof(JointRec));
    p += n * sizeof(JointRec);
    if (out.header.hasVelocities)
    {
        if (static_cast<size_t>(end - p) < n * sizeof(JointVelocityRec)) return out;
        out.velocities.resize(n);
        std::memcpy(out.velocities.data(), p, n * sizeof(JointVelocityRec));
        p += n * sizeof(JointVelocityRec);
    }
    if (out.header.hasAim && static_cast<size_t>(end - p) >= sizeof(AimRec))
    {
        std::memcpy(&out.aim, p, sizeof(AimRec));
        p += sizeof(AimRec);
    }
    if (out.header.hasScale && static_cast<size_t>(end - p) >= sizeof(ScaleRec)) std::memcpy(&out.scale, p, sizeof(ScaleRec));
    return out;
}

HandSample SampleHand(const Stream& st, double t)
{
    size_t a = 0, b = 0;
    float f = 0.0f;
    st.Bracket(t, &a, &b, &f);
    HandSample ha = DecodeHand(st, a);
    if (a == b || f <= 0.0f) return ha;
    const HandSample hb = DecodeHand(st, b);
    if (!ha.header.isActive || !hb.header.isActive || ha.joints.size() != hb.joints.size()) return ha;
    constexpr uint64_t kValid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    for (size_t j = 0; j < ha.joints.size(); ++j)
    {
        if ((ha.joints[j].locationFlags & kValid) != kValid || (hb.joints[j].locationFlags & kValid) != kValid) continue;
        ha.joints[j].pose = Lerp(ha.joints[j].pose, hb.joints[j].pose, f);
        ha.joints[j].radius = Lerp(ha.joints[j].radius, hb.joints[j].radius, f);
    }
    if (ha.header.hasAim && hb.header.hasAim)
    {
        ha.aim.aimPose = Lerp(ha.aim.aimPose, hb.aim.aimPose, f);
        for (int k = 0; k < 4; ++k) ha.aim.pinchStrength[k] = Lerp(ha.aim.pinchStrength[k], hb.aim.pinchStrength[k], f);
    }
    return ha;
}

ActionRec DecodeAction(const Stream& st, size_t i)
{
    ActionRec r{};
    std::memcpy(&r, st.Sample(i), std::min<size_t>(sizeof(r), st.Size(i)));
    return r;
}

std::string DecodeProfile(const Stream& st, size_t i)
{
    return std::string(reinterpret_cast<const char*>(st.Sample(i)), st.Size(i));
}

// Splits "kind|a|b" stream keys.
std::vector<std::string> SplitKey(const std::string& key)
{
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;)
    {
        const size_t bar = key.find('|', start);
        parts.push_back(key.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    return parts;
}

void IndexTape(State& s)
{
    s.spaceNodes.clear();
    s.viewStreams.clear();
    s.handStreams.clear();
    s.profileStreams.clear();
    for (const auto& entry : s.tape->Streams())
    {
        const Stream& st = entry.second;
        const std::vector<std::string> parts = SplitKey(st.key);
        switch (st.kind)
        {
        case StreamKind::Space:
            if (parts.size() == 3)
            {
                s.spaceNodes.insert(parts[1]);
                s.spaceNodes.insert(parts[2]);
            }
            break;
        case StreamKind::Views: s.viewStreams.push_back(&st); break;
        case StreamKind::Hand: s.handStreams.push_back(&st); break;
        case StreamKind::Profile: s.profileStreams.push_back(&st); break;
        default: break;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Recording helpers (under S().mutex)

void Record(State& s, const std::string& key, StreamKind kind, double t, const void* data, size_t size)
{
    if (s.writer) s.writer->Write(key, kind, t, data, size);
}

// ---------------------------------------------------------------------------------------------------------------
// Hooks

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroyInstance(XrInstance instance)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = InstanceDispatch(s, instance);
    }
    if (d == nullptr || d->xrDestroyInstance == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroyInstance(instance);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.instances.erase(HK(instance));
    auto drop = [d](auto& map) {
        for (auto it = map.begin(); it != map.end();) it = it->second.d == d ? map.erase(it) : std::next(it);
    };
    drop(s.sessions);
    drop(s.spaces);
    drop(s.actionSets);
    drop(s.actions);
    drop(s.hands);
    s.paths.clear();
    if (s.last == d) s.last = s.instances.empty() ? nullptr : s.instances.begin()->second;
    gInstanceCount.store(static_cast<int>(s.instances.size()));
    Log("instance destroyed");
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = InstanceDispatch(s, instance);
    }
    if (d == nullptr || d->xrCreateSession == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateSession(instance, info, session);
    if (XR_SUCCEEDED(r) && session != nullptr)
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        SessionInfo si;
        si.d = d;
        si.handle = *session;
        si.profileEvent = gReplaying.load();
        s.sessions[HK(*session)] = std::move(si);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroySession(XrSession session)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = SessionDispatch(s, session);
    }
    if (d == nullptr || d->xrDestroySession == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroySession(session);
    std::lock_guard<std::mutex> lock(s.mutex);
    const uint64_t key = HK(session);
    s.sessions.erase(key);
    for (auto it = s.spaces.begin(); it != s.spaces.end();) it = it->second.session == key ? s.spaces.erase(it) : std::next(it);
    for (auto it = s.hands.begin(); it != s.hands.end();) it = it->second.session == key ? s.hands.erase(it) : std::next(it);
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* info, XrSpace* space)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = SessionDispatch(s, session);
    }
    if (d == nullptr || d->xrCreateReferenceSpace == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateReferenceSpace(session, info, space);
    if (XR_SUCCEEDED(r) && info != nullptr && space != nullptr)
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        SpaceInfo si;
        si.d = d;
        si.session = HK(session);
        si.key = "ref:" + ReferenceSpaceName(info->referenceSpaceType) + PoseSuffix(info->poseInReferenceSpace);
        s.spaces[HK(*space)] = std::move(si);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace* space)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = SessionDispatch(s, session);
    }
    if (d == nullptr || d->xrCreateActionSpace == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateActionSpace(session, info, space);
    if (XR_SUCCEEDED(r) && info != nullptr && space != nullptr)
    {
        const std::string sub = PathString(d, info->subactionPath);
        std::lock_guard<std::mutex> lock(s.mutex);
        auto a = s.actions.find(HK(info->action));
        if (a != s.actions.end())
        {
            SpaceInfo si;
            si.d = d;
            si.session = HK(session);
            si.key = "act:" + a->second.key + ":" + sub + PoseSuffix(info->poseInActionSpace);
            si.action = true;
            s.spaces[HK(*space)] = std::move(si);
        }
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroySpace(XrSpace space)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.spaces.find(HK(space));
        d = it != s.spaces.end() ? it->second.d : s.last;
    }
    if (d == nullptr || d->xrDestroySpace == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroySpace(space);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.spaces.erase(HK(space));
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* info, XrActionSet* set)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = InstanceDispatch(s, instance);
    }
    if (d == nullptr || d->xrCreateActionSet == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateActionSet(instance, info, set);
    if (XR_SUCCEEDED(r) && info != nullptr && set != nullptr)
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        ActionSetInfo ai;
        ai.d = d;
        ai.name = info->actionSetName;
        s.actionSets[HK(*set)] = std::move(ai);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroyActionSet(XrActionSet set)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.actionSets.find(HK(set));
        d = it != s.actionSets.end() ? it->second.d : s.last;
    }
    if (d == nullptr || d->xrDestroyActionSet == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroyActionSet(set);
    std::lock_guard<std::mutex> lock(s.mutex);
    const uint64_t key = HK(set);
    s.actionSets.erase(key);
    for (auto it = s.actions.begin(); it != s.actions.end();) it = it->second.set == key ? s.actions.erase(it) : std::next(it);
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction* action)
{
    State& s = S();
    Dispatch* d = nullptr;
    std::string setName;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.actionSets.find(HK(set));
        if (it != s.actionSets.end())
        {
            d = it->second.d;
            setName = it->second.name;
        }
        else
        {
            d = s.last;
        }
    }
    if (d == nullptr || d->xrCreateAction == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateAction(set, info, action);
    if (XR_SUCCEEDED(r) && info != nullptr && action != nullptr && !setName.empty())
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        ActionInfo ai;
        ai.d = d;
        ai.set = HK(set);
        ai.key = setName + "/" + info->actionName;
        s.actions[HK(*action)] = std::move(ai);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroyAction(XrAction action)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.actions.find(HK(action));
        d = it != s.actions.end() ? it->second.d : s.last;
    }
    if (d == nullptr || d->xrDestroyAction == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroyAction(action);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.actions.erase(HK(action));
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrSyncActions(XrSession session, const XrActionsSyncInfo* info)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = SessionDispatch(s, session);
    }
    if (d == nullptr || d->xrSyncActions == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrSyncActions(session, info);
    if (!gRecording.load() && !gReplaying.load()) return r;

    std::lock_guard<std::mutex> lock(s.mutex);
    auto it = s.sessions.find(HK(session));
    if (it == s.sessions.end()) return r;
    SessionInfo& si = it->second;
    const double now = static_cast<double>(NowNs());
    if (s.writer) si.recordSyncTape = RecordTime(s, now);
    if (gReplaying.load() && s.tape)
    {
        const double t = ReplayTime(s, now);
        si.prevSyncTape = si.synced ? si.syncTape : t;
        si.syncTape = t;
        si.synced = true;
        for (const Stream* st : s.profileStreams)
        {
            const std::string value = DecodeProfile(*st, st->IndexAt(t));
            auto p = si.profiles.find(st->key);
            if (p == si.profiles.end() || p->second != value)
            {
                si.profiles[st->key] = value;
                si.profileEvent = true;
            }
        }
    }
    return r;
}

struct ActionValue
{
    bool active = false;
    bool b = false;
    float x = 0.0f;
    float y = 0.0f;
};

// The recorded value at the last sync and whether it changed since the sync before. Under S().mutex.
void ReplayAction(State& s, XrSession session, const std::string& key, ActionValue* out, bool* changed, XrTime* lastChange)
{
    auto it = s.sessions.find(HK(session));
    const double now = it != s.sessions.end() && it->second.synced ? it->second.syncTape : ReplayTime(s, static_cast<double>(NowNs()));
    const double prev = it != s.sessions.end() && it->second.synced ? it->second.prevSyncTape : now;
    ActionValue a, b;
    if (const Stream* st = s.tape->Find(key))
    {
        const ActionRec ra = DecodeAction(*st, st->IndexAt(now));
        const ActionRec rb = DecodeAction(*st, st->IndexAt(prev));
        a = {ra.isActive != 0, ra.boolValue != 0, ra.x, ra.y};
        b = {rb.isActive != 0, rb.boolValue != 0, rb.x, rb.y};
        ++s.replayedAnswers;
    }
    else
    {
        ++s.neutralAnswers; // not on the tape: nothing was pressed
    }
    *out = a;
    *changed = a.active && (a.b != b.b || a.x != b.x || a.y != b.y);
    XrTime stamp = 0;
    if (it != s.sessions.end())
    {
        XrTime& lc = it->second.lastChange[key];
        if (*changed || lc == 0) lc = XrTimeNow(s);
        stamp = lc;
    }
    *lastChange = stamp;
}

void RecordAction(State& s, XrSession session, const std::string& key, ActionType type, const ActionValue& v)
{
    if (!s.writer) return;
    auto it = s.sessions.find(HK(session));
    const double t = it != s.sessions.end() ? it->second.recordSyncTape : RecordTime(s, static_cast<double>(NowNs()));
    ActionRec rec{};
    rec.type = static_cast<uint8_t>(type);
    rec.isActive = v.active ? 1u : 0u;
    rec.boolValue = v.b ? 1u : 0u;
    rec.x = v.x;
    rec.y = v.y;
    Record(s, key, StreamKind::Action, t, &rec, sizeof(rec));
}

// "action|<set>/<action>|<subaction path>"; empty when the action is unknown.
std::string ActionStreamKey(Dispatch* d, const XrActionStateGetInfo* info)
{
    std::string actionKey;
    {
        State& s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.actions.find(HK(info->action));
        if (it == s.actions.end()) return {};
        actionKey = it->second.key;
    }
    return "action|" + actionKey + "|" + PathString(d, info->subactionPath);
}

Dispatch* LockedSessionDispatch(XrSession session)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    return SessionDispatch(s, session);
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo* info, XrActionStateBoolean* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrGetActionStateBoolean == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrGetActionStateBoolean(session, info, state);
    if (XR_FAILED(r) || info == nullptr || state == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    const std::string key = ActionStreamKey(d, info);
    if (key.empty()) return r;
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (gReplaying.load() && s.tape)
    {
        ActionValue v;
        bool changed = false;
        XrTime lc = 0;
        ReplayAction(s, session, key, &v, &changed, &lc);
        state->isActive = v.active ? XR_TRUE : XR_FALSE;
        state->currentState = v.active && v.b ? XR_TRUE : XR_FALSE;
        state->changedSinceLastSync = changed ? XR_TRUE : XR_FALSE;
        state->lastChangeTime = lc;
    }
    if (gRecording.load())
        RecordAction(s, session, key, ActionType::Boolean, {state->isActive != 0, state->currentState != 0, 0.0f, 0.0f});
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo* info, XrActionStateFloat* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrGetActionStateFloat == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrGetActionStateFloat(session, info, state);
    if (XR_FAILED(r) || info == nullptr || state == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    const std::string key = ActionStreamKey(d, info);
    if (key.empty()) return r;
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (gReplaying.load() && s.tape)
    {
        ActionValue v;
        bool changed = false;
        XrTime lc = 0;
        ReplayAction(s, session, key, &v, &changed, &lc);
        state->isActive = v.active ? XR_TRUE : XR_FALSE;
        state->currentState = v.active ? v.x : 0.0f;
        state->changedSinceLastSync = changed ? XR_TRUE : XR_FALSE;
        state->lastChangeTime = lc;
    }
    if (gRecording.load()) RecordAction(s, session, key, ActionType::Float, {state->isActive != 0, false, state->currentState, 0.0f});
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo* info, XrActionStateVector2f* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrGetActionStateVector2f == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrGetActionStateVector2f(session, info, state);
    if (XR_FAILED(r) || info == nullptr || state == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    const std::string key = ActionStreamKey(d, info);
    if (key.empty()) return r;
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (gReplaying.load() && s.tape)
    {
        ActionValue v;
        bool changed = false;
        XrTime lc = 0;
        ReplayAction(s, session, key, &v, &changed, &lc);
        state->isActive = v.active ? XR_TRUE : XR_FALSE;
        state->currentState = v.active ? XrVector2f{v.x, v.y} : XrVector2f{0.0f, 0.0f};
        state->changedSinceLastSync = changed ? XR_TRUE : XR_FALSE;
        state->lastChangeTime = lc;
    }
    if (gRecording.load())
        RecordAction(s, session, key, ActionType::Vector2, {state->isActive != 0, false, state->currentState.x, state->currentState.y});
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetActionStatePose(XrSession session, const XrActionStateGetInfo* info, XrActionStatePose* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrGetActionStatePose == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrGetActionStatePose(session, info, state);
    if (XR_FAILED(r) || info == nullptr || state == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    const std::string key = ActionStreamKey(d, info);
    if (key.empty()) return r;
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (gReplaying.load() && s.tape)
    {
        ActionValue v;
        bool changed = false;
        XrTime lc = 0;
        ReplayAction(s, session, key, &v, &changed, &lc);
        state->isActive = v.active ? XR_TRUE : XR_FALSE;
    }
    if (gRecording.load()) RecordAction(s, session, key, ActionType::Pose, {state->isActive != 0, false, 0.0f, 0.0f});
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetCurrentInteractionProfile(XrSession session, XrPath topLevelUserPath, XrInteractionProfileState* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrGetCurrentInteractionProfile == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrGetCurrentInteractionProfile(session, topLevelUserPath, state);
    if (XR_FAILED(r) || state == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    const std::string key = "profile|" + PathString(d, topLevelUserPath);
    State& s = S();

    if (gReplaying.load())
    {
        bool found = false;
        std::string profile;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.tape)
            {
                if (const Stream* st = s.tape->Find(key))
                {
                    auto it = s.sessions.find(HK(session));
                    const double t = it != s.sessions.end() && it->second.synced ? it->second.syncTape
                                                                                 : ReplayTime(s, static_cast<double>(NowNs()));
                    profile = DecodeProfile(*st, st->IndexAt(t));
                    found = true;
                }
            }
        }
        if (found)
        {
            XrPath path = XR_NULL_PATH;
            if (!profile.empty() && d->xrStringToPath != nullptr) d->xrStringToPath(d->instance, profile.c_str(), &path);
            state->interactionProfile = path;
        }
    }
    if (gRecording.load())
    {
        const std::string profile = state->interactionProfile == XR_NULL_PATH ? std::string() : PathString(d, state->interactionProfile);
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.sessions.find(HK(session));
        const double t = it != s.sessions.end() ? it->second.recordSyncTape : RecordTime(s, static_cast<double>(NowNs()));
        Record(s, key, StreamKind::Profile, t, profile.data(), profile.size());
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrPollEvent(XrInstance instance, XrEventDataBuffer* event)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = InstanceDispatch(s, instance);
    }
    if (d == nullptr || d->xrPollEvent == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrPollEvent(instance, event);
    if (r != XR_EVENT_UNAVAILABLE || event == nullptr) return r;
    std::lock_guard<std::mutex> lock(s.mutex);
    for (auto& entry : s.sessions)
    {
        SessionInfo& si = entry.second;
        if (si.d != d || !si.profileEvent) continue;
        si.profileEvent = false;
        // The replay switched between controllers and hands (or started/stopped): let the app ask again.
        auto* e = reinterpret_cast<XrEventDataInteractionProfileChanged*>(event);
        e->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
        e->next = nullptr;
        e->session = si.handle;
        return XR_SUCCESS;
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrWaitFrame == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrWaitFrame(session, info, state);
    if (XR_SUCCEEDED(r) && state != nullptr && state->predictedDisplayTime > 0)
    {
        const int64_t now = NowNs();
        State& s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        NoteFrame(s, state->predictedDisplayTime, now);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateViews(XrSession session, const XrViewLocateInfo* info, XrViewState* viewState,
                                                  uint32_t capacity, uint32_t* countOutput, XrView* views)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrLocateViews == nullptr) return XR_ERROR_HANDLE_INVALID;
    XrResult r = d->xrLocateViews(session, info, viewState, capacity, countOutput, views);
    if (info == nullptr || (!gRecording.load() && !gReplaying.load())) return r;
    if (XR_FAILED(r) && r != XR_ERROR_SIZE_INSUFFICIENT) return r;

    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    const std::string spaceKey = SpaceKey(s, info->space);
    if (spaceKey.empty()) return r;
    const std::string config = std::to_string(static_cast<int>(info->viewConfigurationType));
    const std::string key = "views|" + config + "|" + spaceKey;

    if (gReplaying.load() && s.tape)
    {
        const double t = ReplayTime(s, SteadyOf(s, info->displayTime));
        ViewsSample sample;
        bool found = false;
        if (const Stream* st = s.tape->Find(key))
        {
            sample = SampleViews(*st, t);
            found = true;
        }
        else
        {
            // Recorded in another base space: move the views over with the recorded relation between the two.
            for (const Stream* st : s.viewStreams)
            {
                const std::vector<std::string> parts = SplitKey(st->key);
                if (parts.size() != 3 || parts[1] != config) continue;
                SpaceRec rel{};
                if (!ResolveSpace(s, parts[2], spaceKey, t, &rel)) continue;
                sample = SampleViews(*st, t);
                for (ViewRec& v : sample.views) v.pose = Compose(v.pose, rel.pose);
                found = true;
                break;
            }
        }
        if (found)
        {
            ++s.replayedAnswers;
            const uint32_t n = static_cast<uint32_t>(sample.views.size());
            if (countOutput != nullptr) *countOutput = n;
            if (capacity == 0)
            {
                r = XR_SUCCESS;
            }
            else if (capacity < n)
            {
                r = XR_ERROR_SIZE_INSUFFICIENT;
            }
            else
            {
                if (viewState != nullptr) viewState->viewStateFlags = sample.flags;
                for (uint32_t i = 0; i < n && views != nullptr; ++i)
                {
                    views[i].pose = sample.views[i].pose;
                    views[i].fov = sample.views[i].fov;
                }
                r = XR_SUCCESS;
            }
        }
        else
        {
            ++s.liveAnswers;
        }
    }

    if (gRecording.load() && XR_SUCCEEDED(r) && capacity > 0 && countOutput != nullptr && views != nullptr && viewState != nullptr)
    {
        const uint32_t n = std::min(*countOutput, capacity);
        std::vector<uint8_t> buffer(sizeof(ViewsHeader) + n * sizeof(ViewRec));
        ViewsHeader h{viewState->viewStateFlags, n};
        std::memcpy(buffer.data(), &h, sizeof(h));
        for (uint32_t i = 0; i < n; ++i)
        {
            ViewRec v{views[i].pose, views[i].fov};
            std::memcpy(buffer.data() + sizeof(h) + i * sizeof(ViewRec), &v, sizeof(v));
        }
        const double steady = SteadyOf(s, info->displayTime);
        if (NearNow(steady)) Record(s, key, StreamKind::Views, RecordTime(s, steady), buffer.data(), buffer.size());
    }
    return r;
}

// Replays and/or records one space location. Under S().mutex.
void LocateOne(State& s, const std::string& sk, bool skAction, const std::string& bk, bool bkAction, XrTime time,
               uint64_t* locationFlags, XrPosef* pose, XrSpaceVelocityData* velocity)
{
    if (gReplaying.load() && s.tape)
    {
        const double t = ReplayTime(s, SteadyOf(s, time));
        SpaceRec rec{};
        if (ResolveSpace(s, sk, bk, t, &rec))
        {
            ++s.replayedAnswers;
            *locationFlags = rec.locationFlags;
            *pose = rec.pose;
            if (velocity != nullptr)
            {
                velocity->velocityFlags = rec.hasVelocity ? rec.velocityFlags : 0;
                velocity->linearVelocity = rec.hasVelocity ? rec.linearVelocity : XrVector3f{0, 0, 0};
                velocity->angularVelocity = rec.hasVelocity ? rec.angularVelocity : XrVector3f{0, 0, 0};
            }
        }
        else if (skAction || bkAction)
        {
            // A controller or other action pose that was never located during the recording: not tracked.
            ++s.neutralAnswers;
            *locationFlags = 0;
            if (velocity != nullptr) velocity->velocityFlags = 0;
        }
        else
        {
            ++s.liveAnswers; // two reference spaces never located together: the runtime's answer stands
        }
    }
    if (gRecording.load() && s.writer)
    {
        SpaceRec rec{};
        rec.locationFlags = *locationFlags;
        rec.pose = *pose;
        if (velocity != nullptr)
        {
            rec.hasVelocity = 1;
            rec.velocityFlags = velocity->velocityFlags;
            rec.linearVelocity = velocity->linearVelocity;
            rec.angularVelocity = velocity->angularVelocity;
        }
        const double steady = SteadyOf(s, time);
        if (NearNow(steady)) Record(s, "space|" + sk + "|" + bk, StreamKind::Space, RecordTime(s, steady), &rec, sizeof(rec));
    }
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateSpace(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.spaces.find(HK(space));
        if (it == s.spaces.end()) it = s.spaces.find(HK(baseSpace));
        d = it != s.spaces.end() ? it->second.d : s.last;
    }
    if (d == nullptr || d->xrLocateSpace == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrLocateSpace(space, baseSpace, time, location);
    if (XR_FAILED(r) || location == nullptr || (!gRecording.load() && !gReplaying.load())) return r;

    std::lock_guard<std::mutex> lock(s.mutex);
    bool skAction = false, bkAction = false;
    const std::string sk = SpaceKey(s, space, &skAction);
    const std::string bk = SpaceKey(s, baseSpace, &bkAction);
    if (sk.empty() || bk.empty()) return r; // anchors and other spaces without a name: always live

    auto* vel = FindNext<XrSpaceVelocity>(location->next, XR_TYPE_SPACE_VELOCITY);
    XrSpaceVelocityData v{};
    if (vel != nullptr) v = {vel->velocityFlags, vel->linearVelocity, vel->angularVelocity};
    uint64_t flags = location->locationFlags;
    LocateOne(s, sk, skAction, bk, bkAction, time, &flags, &location->pose, vel != nullptr ? &v : nullptr);
    location->locationFlags = flags;
    if (vel != nullptr)
    {
        vel->velocityFlags = v.velocityFlags;
        vel->linearVelocity = v.linearVelocity;
        vel->angularVelocity = v.angularVelocity;
    }
    return r;
}

XrResult LocateSpacesCommon(PFN_xrLocateSpaces next, XrSession session, const XrSpacesLocateInfo* info, XrSpaceLocations* locations)
{
    if (next == nullptr) return XR_ERROR_FUNCTION_UNSUPPORTED;
    const XrResult r = next(session, info, locations);
    if (XR_FAILED(r) || info == nullptr || locations == nullptr || locations->locations == nullptr ||
        (!gRecording.load() && !gReplaying.load()))
        return r;

    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    bool bkAction = false;
    const std::string bk = SpaceKey(s, info->baseSpace, &bkAction);
    if (bk.empty()) return r;
    auto* vels = FindNext<XrSpaceVelocities>(locations->next, XR_TYPE_SPACE_VELOCITIES);
    const uint32_t n = std::min(info->spaceCount, locations->locationCount);
    for (uint32_t i = 0; i < n; ++i)
    {
        bool skAction = false;
        const std::string sk = SpaceKey(s, info->spaces[i], &skAction);
        if (sk.empty()) continue;
        XrSpaceLocationData& loc = locations->locations[i];
        XrSpaceVelocityData* v = vels != nullptr && vels->velocities != nullptr && i < vels->velocityCount ? &vels->velocities[i] : nullptr;
        uint64_t flags = loc.locationFlags;
        LocateOne(s, sk, skAction, bk, bkAction, info->time, &flags, &loc.pose, v);
        loc.locationFlags = flags;
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateSpaces(XrSession session, const XrSpacesLocateInfo* info, XrSpaceLocations* locations)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr) return XR_ERROR_HANDLE_INVALID;
    return LocateSpacesCommon(d->xrLocateSpaces, session, info, locations);
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateSpacesKHR(XrSession session, const XrSpacesLocateInfoKHR* info, XrSpaceLocationsKHR* locations)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr) return XR_ERROR_HANDLE_INVALID;
    return LocateSpacesCommon(d->xrLocateSpacesKHR, session, info, locations);
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateHandTrackerEXT(XrSession session, const XrHandTrackerCreateInfoEXT* info, XrHandTrackerEXT* tracker)
{
    Dispatch* d = LockedSessionDispatch(session);
    if (d == nullptr || d->xrCreateHandTrackerEXT == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrCreateHandTrackerEXT(session, info, tracker);
    if (XR_SUCCEEDED(r) && info != nullptr && tracker != nullptr)
    {
        State& s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        HandInfo hi;
        hi.d = d;
        hi.session = HK(session);
        hi.key = std::string(info->hand == XR_HAND_LEFT_EXT ? "left" : "right") + ":" + std::to_string(static_cast<int>(info->handJointSet));
        s.hands[HK(*tracker)] = std::move(hi);
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrDestroyHandTrackerEXT(XrHandTrackerEXT tracker)
{
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.hands.find(HK(tracker));
        d = it != s.hands.end() ? it->second.d : s.last;
    }
    if (d == nullptr || d->xrDestroyHandTrackerEXT == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrDestroyHandTrackerEXT(tracker);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.hands.erase(HK(tracker));
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrLocateHandJointsEXT(XrHandTrackerEXT tracker, const XrHandJointsLocateInfoEXT* info, XrHandJointLocationsEXT* locations)
{
    State& s = S();
    Dispatch* d = nullptr;
    std::string handKey;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.hands.find(HK(tracker));
        if (it != s.hands.end())
        {
            d = it->second.d;
            handKey = it->second.key;
        }
        else
        {
            d = s.last;
        }
    }
    if (d == nullptr || d->xrLocateHandJointsEXT == nullptr) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = d->xrLocateHandJointsEXT(tracker, info, locations);
    if (XR_FAILED(r) || info == nullptr || locations == nullptr || handKey.empty() || (!gRecording.load() && !gReplaying.load()))
        return r;

    std::lock_guard<std::mutex> lock(s.mutex);
    const std::string bk = SpaceKey(s, info->baseSpace);
    if (bk.empty()) return r;
    const std::string key = "hand|" + handKey + "|" + bk;
    auto* vel = FindNext<XrHandJointVelocitiesEXT>(locations->next, XR_TYPE_HAND_JOINT_VELOCITIES_EXT);
    auto* aim = FindNext<XrHandTrackingAimStateFB>(locations->next, XR_TYPE_HAND_TRACKING_AIM_STATE_FB);
    auto* scale = FindNext<XrHandTrackingScaleFB>(locations->next, XR_TYPE_HAND_TRACKING_SCALE_FB);
    const uint32_t jointCount = locations->jointLocations != nullptr ? locations->jointCount : 0;

    if (gReplaying.load() && s.tape)
    {
        const double t = ReplayTime(s, SteadyOf(s, info->time));
        HandSample h;
        bool found = false;
        if (const Stream* st = s.tape->Find(key))
        {
            h = SampleHand(*st, t);
            found = true;
        }
        else
        {
            for (const Stream* st : s.handStreams)
            {
                const std::vector<std::string> parts = SplitKey(st->key);
                SpaceRec rel{};
                if (parts.size() != 3 || parts[1] != handKey || !ResolveSpace(s, parts[2], bk, t, &rel)) continue;
                h = SampleHand(*st, t);
                for (JointRec& j : h.joints) j.pose = Compose(j.pose, rel.pose);
                h.aim.aimPose = Compose(h.aim.aimPose, rel.pose);
                h.header.hasVelocities = 0;
                found = true;
                break;
            }
        }
        if (found) ++s.replayedAnswers;
        else ++s.neutralAnswers;
        locations->isActive = found && h.header.isActive ? XR_TRUE : XR_FALSE;
        for (uint32_t j = 0; j < jointCount; ++j)
        {
            XrHandJointLocationEXT& out = locations->jointLocations[j];
            if (found && j < h.joints.size())
            {
                out.locationFlags = h.joints[j].locationFlags;
                out.pose = h.joints[j].pose;
                out.radius = h.joints[j].radius;
            }
            else
            {
                out.locationFlags = 0;
            }
        }
        if (vel != nullptr && vel->jointVelocities != nullptr)
        {
            for (uint32_t j = 0; j < vel->jointCount; ++j)
            {
                XrHandJointVelocityEXT& out = vel->jointVelocities[j];
                if (found && h.header.hasVelocities && j < h.velocities.size())
                {
                    out.velocityFlags = h.velocities[j].velocityFlags;
                    out.linearVelocity = h.velocities[j].linearVelocity;
                    out.angularVelocity = h.velocities[j].angularVelocity;
                }
                else
                {
                    out.velocityFlags = 0;
                }
            }
        }
        if (aim != nullptr)
        {
            if (found && h.header.hasAim)
            {
                aim->status = h.aim.status;
                aim->aimPose = h.aim.aimPose;
                aim->pinchStrengthIndex = h.aim.pinchStrength[0];
                aim->pinchStrengthMiddle = h.aim.pinchStrength[1];
                aim->pinchStrengthRing = h.aim.pinchStrength[2];
                aim->pinchStrengthLittle = h.aim.pinchStrength[3];
            }
            else
            {
                aim->status = 0;
                aim->pinchStrengthIndex = aim->pinchStrengthMiddle = aim->pinchStrengthRing = aim->pinchStrengthLittle = 0.0f;
            }
        }
        if (scale != nullptr && found && h.header.hasScale)
        {
            scale->sensorOutput = h.scale.sensorOutput;
            scale->currentOutput = h.scale.currentOutput;
        }
    }

    if (gRecording.load() && s.writer)
    {
        HandHeader hh{};
        hh.isActive = locations->isActive;
        hh.jointCount = jointCount;
        hh.hasVelocities = vel != nullptr && vel->jointVelocities != nullptr && vel->jointCount == jointCount ? 1 : 0;
        hh.hasAim = aim != nullptr ? 1 : 0;
        hh.hasScale = scale != nullptr ? 1 : 0;
        std::vector<uint8_t> buffer;
        buffer.reserve(sizeof(hh) + jointCount * (sizeof(JointRec) + sizeof(JointVelocityRec)) + sizeof(AimRec) + sizeof(ScaleRec));
        auto put = [&buffer](const void* p, size_t n) {
            const uint8_t* b = static_cast<const uint8_t*>(p);
            buffer.insert(buffer.end(), b, b + n);
        };
        put(&hh, sizeof(hh));
        for (uint32_t j = 0; j < jointCount; ++j)
        {
            const XrHandJointLocationEXT& in = locations->jointLocations[j];
            JointRec jr{in.locationFlags, in.pose, in.radius};
            put(&jr, sizeof(jr));
        }
        if (hh.hasVelocities)
        {
            for (uint32_t j = 0; j < jointCount; ++j)
            {
                const XrHandJointVelocityEXT& in = vel->jointVelocities[j];
                JointVelocityRec vr{in.velocityFlags, in.linearVelocity, in.angularVelocity};
                put(&vr, sizeof(vr));
            }
        }
        if (hh.hasAim)
        {
            AimRec ar{aim->status, aim->aimPose, {aim->pinchStrengthIndex, aim->pinchStrengthMiddle, aim->pinchStrengthRing, aim->pinchStrengthLittle}};
            put(&ar, sizeof(ar));
        }
        if (hh.hasScale)
        {
            ScaleRec sr{scale->sensorOutput, scale->currentOutput};
            put(&sr, sizeof(sr));
        }
        const double steady = SteadyOf(s, info->time);
        if (NearNow(steady)) Record(s, key, StreamKind::Hand, RecordTime(s, steady), buffer.data(), buffer.size());
    }
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// Hook table

struct HookEntry
{
    const char* name;
    PFN_xrVoidFunction hook;
    size_t offset;
};

#define MXB_HOOK(fn) {#fn, reinterpret_cast<PFN_xrVoidFunction>(&Hook_##fn), offsetof(Dispatch, fn)}

const HookEntry kHooks[] = {
    MXB_HOOK(xrDestroyInstance),
    MXB_HOOK(xrCreateSession),
    MXB_HOOK(xrDestroySession),
    MXB_HOOK(xrCreateReferenceSpace),
    MXB_HOOK(xrCreateActionSpace),
    MXB_HOOK(xrDestroySpace),
    MXB_HOOK(xrCreateActionSet),
    MXB_HOOK(xrDestroyActionSet),
    MXB_HOOK(xrCreateAction),
    MXB_HOOK(xrDestroyAction),
    MXB_HOOK(xrSyncActions),
    MXB_HOOK(xrGetActionStateBoolean),
    MXB_HOOK(xrGetActionStateFloat),
    MXB_HOOK(xrGetActionStateVector2f),
    MXB_HOOK(xrGetActionStatePose),
    MXB_HOOK(xrGetCurrentInteractionProfile),
    MXB_HOOK(xrPollEvent),
    MXB_HOOK(xrWaitFrame),
    MXB_HOOK(xrLocateViews),
    MXB_HOOK(xrLocateSpace),
    MXB_HOOK(xrLocateSpaces),
    MXB_HOOK(xrLocateSpacesKHR),
    MXB_HOOK(xrCreateHandTrackerEXT),
    MXB_HOOK(xrDestroyHandTrackerEXT),
    MXB_HOOK(xrLocateHandJointsEXT),
};

#undef MXB_HOOK

const HookEntry* FindHook(const char* name)
{
    for (const HookEntry& h : kHooks)
        if (std::strcmp(h.name, name) == 0) return &h;
    return nullptr;
}

PFN_xrVoidFunction GetSlot(Dispatch* d, size_t offset)
{
    PFN_xrVoidFunction fn = nullptr;
    std::memcpy(&fn, reinterpret_cast<char*>(d) + offset, sizeof(fn));
    return fn;
}

void SetSlot(Dispatch* d, size_t offset, PFN_xrVoidFunction fn)
{
    std::memcpy(reinterpret_cast<char*>(d) + offset, &fn, sizeof(fn));
}

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function)
{
    if (name == nullptr || function == nullptr) return XR_ERROR_VALIDATION_FAILURE;
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0)
    {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    State& s = S();
    Dispatch* d = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        d = InstanceDispatch(s, instance);
        if (d == nullptr && instance == XR_NULL_HANDLE) d = s.last;
    }
    if (d == nullptr)
    {
        *function = nullptr;
        return XR_ERROR_HANDLE_INVALID;
    }
    const XrResult r = d->next(instance, name, function);
    if (XR_FAILED(r) || *function == nullptr || instance == XR_NULL_HANDLE) return r;
    if (const HookEntry* h = FindHook(name))
    {
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (GetSlot(d, h->offset) == nullptr) SetSlot(d, h->offset, *function);
        }
        *function = h->hook;
    }
    return r;
}

void StartFromEnvironment();

XRAPI_ATTR XrResult XRAPI_CALL Hook_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo, XrInstance* instance)
{
    if (layerInfo == nullptr || layerInfo->nextInfo == nullptr || instance == nullptr) return XR_ERROR_INITIALIZATION_FAILED;
    XrApiLayerNextInfo* nextInfo = layerInfo->nextInfo;
    if (nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO || nextInfo->nextGetInstanceProcAddr == nullptr ||
        nextInfo->nextCreateApiLayerInstance == nullptr)
        return XR_ERROR_INITIALIZATION_FAILED;

    XrApiLayerCreateInfo forward = *layerInfo;
    forward.nextInfo = nextInfo->next;
    const XrResult r = nextInfo->nextCreateApiLayerInstance(info, &forward, instance);
    if (XR_FAILED(r)) return r;

    auto* d = new Dispatch();
    std::memset(d, 0, sizeof(*d));
    d->instance = *instance;
    d->next = nextInfo->nextGetInstanceProcAddr;
    for (const HookEntry& h : kHooks)
    {
        PFN_xrVoidFunction fn = nullptr;
        if (XR_SUCCEEDED(d->next(*instance, h.name, &fn)) && fn != nullptr) SetSlot(d, h.offset, fn);
    }
    d->next(*instance, "xrPathToString", reinterpret_cast<PFN_xrVoidFunction*>(&d->xrPathToString));
    d->next(*instance, "xrStringToPath", reinterpret_cast<PFN_xrVoidFunction*>(&d->xrStringToPath));
    d->next(*instance, "xrGetInstanceProperties", reinterpret_cast<PFN_xrVoidFunction*>(&d->xrGetInstanceProperties));
    if (d->xrGetInstanceProperties != nullptr)
    {
        XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
        if (XR_SUCCEEDED(d->xrGetInstanceProperties(*instance, &props)))
            std::snprintf(d->runtimeName, sizeof(d->runtimeName), "%s", props.runtimeName);
    }
    if (info != nullptr) std::snprintf(d->appName, sizeof(d->appName), "%s", info->applicationInfo.applicationName);

    {
        State& s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.instances[HK(*instance)] = d;
        s.last = d;
        s.haveOffset = false;
        s.offsetFromFrame = false;
        s.paths.clear();
        gInstanceCount.store(static_cast<int>(s.instances.size()));
    }
    Log("instance created: app \"%s\", runtime \"%s\"", d->appName, d->runtimeName);
    StartFromEnvironment();
    return r;
}

void StartFromEnvironment()
{
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string replay = GetEnv("MXB_LAYER_REPLAY");
        const std::string record = GetEnv("MXB_LAYER_RECORD");
        if (!replay.empty() && mxb_layer_replay_start(replay.c_str()) > 0) mxb_layer_replay_loop(GetEnv("MXB_LAYER_LOOP") == "1");
        if (!record.empty()) mxb_layer_record_start(record.c_str());
    });
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------
// Loader entry point

extern "C" MXB_LAYER_API XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo, const char* layerName,
                                                                               XrNegotiateApiLayerRequest* request)
{
    if (loaderInfo == nullptr || request == nullptr) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO || loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo))
        return XR_ERROR_INITIALIZATION_FAILED;
    if (request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST || request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
        request->structSize != sizeof(XrNegotiateApiLayerRequest))
        return XR_ERROR_INITIALIZATION_FAILED;
    if (layerName != nullptr && std::strcmp(layerName, kLayerName) != 0) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION || loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;

    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_CURRENT_API_VERSION < loaderInfo->maxApiVersion ? XR_CURRENT_API_VERSION : loaderInfo->maxApiVersion;
    request->getInstanceProcAddr = &Hook_xrGetInstanceProcAddr;
    request->createApiLayerInstance = &Hook_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

// ---------------------------------------------------------------------------------------------------------------
// Control API

extern "C" {

MXB_LAYER_API int mxb_layer_version(void) { return kLayerVersion; }

MXB_LAYER_API int mxb_layer_instances(void) { return gInstanceCount.load(); }

MXB_LAYER_API int mxb_layer_record_start(const char* path)
{
    if (path == nullptr || path[0] == '\0') return 0;
    auto writer = std::make_unique<TapeWriter>();
    std::string error;
    if (!writer->Open(path, &error))
    {
        Log("record: %s (%s)", error.c_str(), path);
        return 0;
    }
    State& s = S();
    std::unique_ptr<TapeWriter> previous;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        writer->Info("layer", std::string(kLayerName) + " " + std::to_string(kLayerVersion));
        if (s.last != nullptr)
        {
            writer->Info("runtime", s.last->runtimeName);
            writer->Info("app", s.last->appName);
        }
        const std::time_t now = std::time(nullptr);
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
        writer->Info("recorded", stamp);
        writer->Info("replayed-from", gReplaying.load() ? s.replayPath : std::string());
        previous = std::move(s.writer);
        s.writer = std::move(writer);
        s.recordPath = path;
        s.recordStartNs = NowNs();
        for (auto& entry : s.sessions) entry.second.recordSyncTape = 0.0;
        gRecording.store(true);
    }
    if (previous) previous->Close();
    Log("recording to %s", path);
    return 1;
}

MXB_LAYER_API int mxb_layer_record_stop(void)
{
    State& s = S();
    std::unique_ptr<TapeWriter> writer;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        gRecording.store(false);
        writer = std::move(s.writer);
    }
    const size_t samples = writer ? writer->Close() : 0;
    if (writer) Log("recorded %zu samples", samples);
    return static_cast<int>(samples);
}

MXB_LAYER_API int mxb_layer_replay_start(const char* path)
{
    if (path == nullptr || path[0] == '\0') return 0;
    auto tape = std::make_unique<TapeReader>();
    std::string error;
    if (!tape->Load(path, &error))
    {
        Log("replay: %s (%s)", error.c_str(), path);
        return 0;
    }
    State& s = S();
    size_t samples = 0, streams = 0;
    double length = 0.0;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.tape = std::move(tape);
        s.replayPath = path;
        IndexTape(s);
        s.clockT = 0.0;
        s.clockSpeed = 1.0;
        s.clockSetNs = NowNs();
        s.loop = false;
        s.replayedAnswers = s.neutralAnswers = s.liveAnswers = 0;
        for (auto& entry : s.sessions)
        {
            entry.second.synced = false;
            entry.second.profiles.clear();
            entry.second.lastChange.clear();
            entry.second.profileEvent = true;
        }
        samples = s.tape->SampleCount();
        streams = s.tape->Streams().size();
        length = s.tape->EndTime();
        gReplaying.store(true);
    }
    Log("replaying %s: %zu streams, %zu samples, %.1f s", path, streams, samples, length);
    return static_cast<int>(std::min<size_t>(samples, 0x7fffffff));
}

MXB_LAYER_API void mxb_layer_replay_clock(double t, double speed)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.clockT = t;
    s.clockSpeed = speed;
    s.clockSetNs = NowNs();
}

MXB_LAYER_API void mxb_layer_replay_loop(int loop)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.loop = loop != 0;
}

MXB_LAYER_API void mxb_layer_replay_stop(void)
{
    State& s = S();
    bool was = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        was = gReplaying.exchange(false);
        s.tape.reset();
        s.spaceNodes.clear();
        s.viewStreams.clear();
        s.handStreams.clear();
        s.profileStreams.clear();
        for (auto& entry : s.sessions) entry.second.profileEvent = was;
    }
    if (was) Log("replay stopped");
}

MXB_LAYER_API int mxb_layer_state(void) { return (gRecording.load() ? 1 : 0) | (gReplaying.load() ? 2 : 0); }

MXB_LAYER_API double mxb_layer_replay_time(void)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    return gReplaying.load() && s.tape ? ReplayTime(s, static_cast<double>(NowNs())) : 0.0;
}

MXB_LAYER_API double mxb_layer_tape_duration(void)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.tape ? s.tape->EndTime() : 0.0;
}

MXB_LAYER_API int mxb_layer_status(char* buffer, int size)
{
    State& s = S();
    std::string json;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        const std::string runtime = s.last != nullptr ? s.last->runtimeName : "";
        const std::string app = s.last != nullptr ? s.last->appName : "";
        char numbers[512];
        std::snprintf(numbers, sizeof(numbers),
                      "\"recordedSamples\":%zu,\"tapeStreams\":%zu,\"tapeSamples\":%zu,\"tapeDuration\":%.3f,"
                      "\"replayTime\":%.3f,\"replayed\":%llu,\"neutral\":%llu,\"live\":%llu",
                      s.writer ? s.writer->Samples() : static_cast<size_t>(0), s.tape ? s.tape->Streams().size() : static_cast<size_t>(0),
                      s.tape ? s.tape->SampleCount() : static_cast<size_t>(0), s.tape ? s.tape->EndTime() : 0.0,
                      gReplaying.load() && s.tape ? ReplayTime(s, static_cast<double>(NowNs())) : 0.0,
                      static_cast<unsigned long long>(s.replayedAnswers), static_cast<unsigned long long>(s.neutralAnswers),
                      static_cast<unsigned long long>(s.liveAnswers));
        json = std::string("{\"layer\":\"") + kLayerName + "\",\"version\":" + std::to_string(kLayerVersion) +
               ",\"instances\":" + std::to_string(s.instances.size()) + ",\"sessions\":" + std::to_string(s.sessions.size()) +
               ",\"runtime\":\"" + JsonEscape(runtime) + "\",\"app\":\"" + JsonEscape(app) + "\",\"recording\":" +
               (gRecording.load() ? "true" : "false") + ",\"recordPath\":\"" + JsonEscape(gRecording.load() ? s.recordPath : "") +
               "\",\"replaying\":" + (gReplaying.load() ? "true" : "false") + ",\"replayPath\":\"" +
               JsonEscape(gReplaying.load() ? s.replayPath : "") + "\"," + numbers;
    }
    {
        std::lock_guard<std::mutex> lock(gLogMutex);
        json += ",\"message\":\"" + JsonEscape(gLastMessage) + "\"}";
    }
    if (buffer != nullptr && size > 0)
    {
        const size_t n = std::min(json.size(), static_cast<size_t>(size - 1));
        std::memcpy(buffer, json.data(), n);
        buffer[n] = '\0';
    }
    return static_cast<int>(json.size());
}

MXB_LAYER_API void mxb_layer_test_set_now(int64_t nanoseconds) { gTestNow.store(nanoseconds); }

} // extern "C"
