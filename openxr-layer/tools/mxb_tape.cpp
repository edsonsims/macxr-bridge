// SPDX-License-Identifier: MIT
//
// mxb-tape: looks inside a session tape written by the OpenXR layer.
//
//   mxb-tape info <file>          streams, sample counts, time range, recording info
//   mxb-tape csv <file> <key>     one stream as CSV (spaces and views: pose; actions: value; hands: wrist)
//   mxb-tape head <file>          the head pose (VIEW in the first recorded base space) as CSV

#include "../src/tape.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mxb;

namespace
{

const char* KindName(StreamKind k)
{
    switch (k)
    {
    case StreamKind::Space: return "space";
    case StreamKind::Views: return "views";
    case StreamKind::Action: return "action";
    case StreamKind::Hand: return "hand";
    case StreamKind::Profile: return "profile";
    }
    return "?";
}

void PrintPose(double t, uint64_t flags, const XrPosef& p)
{
    std::printf("%.6f,%llu,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n", t, static_cast<unsigned long long>(flags), p.position.x, p.position.y,
                p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
}

int Csv(const TapeReader& tape, const std::string& key)
{
    const Stream* st = tape.Find(key);
    if (st == nullptr)
    {
        std::fprintf(stderr, "no stream %s\n", key.c_str());
        return 1;
    }
    for (size_t i = 0; i < st->Count(); ++i)
    {
        const double t = st->times[i];
        const uint8_t* p = st->Sample(i);
        const uint32_t n = st->Size(i);
        switch (st->kind)
        {
        case StreamKind::Space:
        {
            if (i == 0) std::printf("t,flags,px,py,pz,qx,qy,qz,qw\n");
            SpaceRec r{};
            std::memcpy(&r, p, std::min<size_t>(sizeof(r), n));
            PrintPose(t, r.locationFlags, r.pose);
            break;
        }
        case StreamKind::Views:
        {
            if (i == 0) std::printf("t,flags,px,py,pz,qx,qy,qz,qw   (view 0)\n");
            ViewsHeader h{};
            ViewRec v{};
            if (n < sizeof(h) + sizeof(v)) break;
            std::memcpy(&h, p, sizeof(h));
            std::memcpy(&v, p + sizeof(h), sizeof(v));
            PrintPose(t, h.viewStateFlags, v.pose);
            break;
        }
        case StreamKind::Action:
        {
            if (i == 0) std::printf("t,active,bool,x,y\n");
            ActionRec r{};
            std::memcpy(&r, p, std::min<size_t>(sizeof(r), n));
            std::printf("%.6f,%u,%u,%.6f,%.6f\n", t, r.isActive, r.boolValue, r.x, r.y);
            break;
        }
        case StreamKind::Hand:
        {
            if (i == 0) std::printf("t,flags,px,py,pz,qx,qy,qz,qw   (wrist)\n");
            HandHeader h{};
            if (n < sizeof(h)) break;
            std::memcpy(&h, p, sizeof(h));
            JointRec j{};
            if (h.jointCount > 1 && n >= sizeof(h) + 2 * sizeof(JointRec))
                std::memcpy(&j, p + sizeof(h) + sizeof(JointRec), sizeof(j)); // XR_HAND_JOINT_WRIST_EXT = 1
            PrintPose(t, h.isActive ? j.locationFlags : 0, j.pose);
            break;
        }
        case StreamKind::Profile:
            if (i == 0) std::printf("t,profile\n");
            std::printf("%.6f,%.*s\n", t, static_cast<int>(n), reinterpret_cast<const char*>(p));
            break;
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: %s info|head <file>\n       %s csv <file> <stream key>\n", argv[0], argv[0]);
        return 2;
    }
    const std::string command = argv[1];
    TapeReader tape;
    std::string error;
    if (!tape.Load(argv[2], &error))
    {
        std::fprintf(stderr, "%s: %s\n", argv[2], error.c_str());
        return 1;
    }

    if (command == "info")
    {
        for (const auto& kv : tape.Info()) std::printf("%s: %s\n", kv.first.c_str(), kv.second.c_str());
        std::printf("time: %.3f .. %.3f s, %zu samples in %zu streams\n", tape.StartTime(), tape.EndTime(), tape.SampleCount(),
                    tape.Streams().size());
        std::vector<const Stream*> streams;
        for (const auto& kv : tape.Streams()) streams.push_back(&kv.second);
        std::sort(streams.begin(), streams.end(), [](const Stream* a, const Stream* b) { return a->key < b->key; });
        for (const Stream* st : streams)
        {
            const double span = st->times.back() - st->times.front();
            std::printf("  %-8s %6zu  %7.1f Hz  %s\n", KindName(st->kind), st->Count(), span > 0 ? (st->Count() - 1) / span : 0.0,
                        st->key.c_str());
        }
        return 0;
    }
    if (command == "csv" && argc >= 4) return Csv(tape, argv[3]);
    if (command == "head")
    {
        for (const auto& kv : tape.Streams())
            if (kv.first.rfind("space|ref:VIEW|", 0) == 0) return Csv(tape, kv.first);
        std::fprintf(stderr, "no head stream (VIEW located in another space)\n");
        return 1;
    }
    std::fprintf(stderr, "unknown command %s\n", command.c_str());
    return 2;
}
