// SPDX-License-Identifier: MIT
//
// MacXR Bridge OpenXR layer: the session tape.
//
// A tape is a list of streams. Each stream is one thing the app asked the runtime about, named by a stable key
// ("views|1|ref/LOCAL", "space|ref/VIEW|ref/LOCAL", "action|gameplay/trigger|/user/hand/right", ...), and holds
// time-stamped samples of the answer. Keys use names, not handles, so a tape recorded in one run replays in the
// next one, where every handle is different.
//
// File layout (little-endian):
//   "MXBT" u32 version
//   records: u8 type, u32 size, payload[size]
//     1 stream : u32 id, u8 kind, u16 keyLength, key
//     2 sample : u32 id, f64 t, data[size - 12]
//     3 info   : u16 keyLength, key, u16 valueLength, value

#pragma once

#include <openxr/openxr.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mxb
{

constexpr uint32_t kTapeVersion = 1;

enum class StreamKind : uint8_t
{
    Space = 1,
    Views = 2,
    Action = 3,
    Hand = 4,
    Profile = 5,
};

#pragma pack(push, 1)
struct SpaceRec
{
    uint64_t locationFlags;
    XrPosef pose;
    uint64_t velocityFlags;
    XrVector3f linearVelocity;
    XrVector3f angularVelocity;
    uint8_t hasVelocity;
};

struct ViewsHeader
{
    uint64_t viewStateFlags;
    uint32_t viewCount;
};

struct ViewRec
{
    XrPosef pose;
    XrFovf fov;
};

enum class ActionType : uint8_t
{
    Boolean = 1,
    Float = 2,
    Vector2 = 3,
    Pose = 4,
};

struct ActionRec
{
    uint8_t type;
    uint32_t isActive;
    uint32_t boolValue;
    float x;
    float y;
};

struct HandHeader
{
    uint32_t isActive;
    uint32_t jointCount;
    uint8_t hasVelocities;
    uint8_t hasAim;
    uint8_t hasScale;
};

struct JointRec
{
    uint64_t locationFlags;
    XrPosef pose;
    float radius;
};

struct JointVelocityRec
{
    uint64_t velocityFlags;
    XrVector3f linearVelocity;
    XrVector3f angularVelocity;
};

struct AimRec
{
    uint64_t status;
    XrPosef aimPose;
    float pinchStrength[4]; // index, middle, ring, little
};

struct ScaleRec
{
    float sensorOutput;
    float currentOutput;
};
#pragma pack(pop)

static_assert(sizeof(SpaceRec) == 8 + 28 + 8 + 12 + 12 + 1, "SpaceRec layout");
static_assert(sizeof(ViewRec) == 28 + 16, "ViewRec layout");
static_assert(sizeof(ActionRec) == 17, "ActionRec layout");
static_assert(sizeof(JointRec) == 40, "JointRec layout");

// One stream loaded from a tape: samples sorted by time.
struct Stream
{
    std::string key;
    StreamKind kind = StreamKind::Space;
    std::vector<double> times;
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> sizes;
    std::vector<uint8_t> data;

    size_t Count() const { return times.size(); }
    const uint8_t* Sample(size_t i) const { return data.data() + offsets[i]; }
    uint32_t Size(size_t i) const { return sizes[i]; }

    // Index of the last sample at or before t (0 when t is before the first). Count() must be > 0.
    size_t IndexAt(double t) const;
    // The two samples around t and the blend factor between them (same index and 0 at the ends).
    void Bracket(double t, size_t* a, size_t* b, float* f) const;
};

class TapeReader
{
public:
    bool Load(const std::string& path, std::string* error);
    const Stream* Find(const std::string& key) const;

    const std::unordered_map<std::string, Stream>& Streams() const { return streams_; }
    const std::map<std::string, std::string>& Info() const { return info_; }
    double StartTime() const { return start_; }
    double EndTime() const { return end_; }
    size_t SampleCount() const { return samples_; }

private:
    std::unordered_map<std::string, Stream> streams_;
    std::map<std::string, std::string> info_;
    double start_ = 0.0;
    double end_ = 0.0;
    size_t samples_ = 0;
};

// Appends samples to a tape file. Write() only copies into memory; a background thread does the disk writes,
// so the app's render thread never waits on the disk.
class TapeWriter
{
public:
    ~TapeWriter();

    bool Open(const std::string& path, std::string* error);
    // Flushes and closes. Returns the number of samples written.
    size_t Close();

    void Info(const std::string& key, const std::string& value);
    void Write(const std::string& key, StreamKind kind, double t, const void* data, size_t size);

    size_t Samples() const;

private:
    void Run();
    void Append(const void* data, size_t size);

    FILE* file_ = nullptr;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
    bool stop_ = false;
    std::vector<uint8_t> pending_;
    std::unordered_map<std::string, uint32_t> ids_;
    size_t samples_ = 0;
};

// fopen with a UTF-8 path on every platform.
FILE* OpenFileUtf8(const std::string& path, const char* mode);

} // namespace mxb
