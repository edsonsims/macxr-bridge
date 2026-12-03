// SPDX-License-Identifier: MIT

#include "tape.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <numeric>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mxb
{
namespace
{
constexpr char kMagic[4] = {'M', 'X', 'B', 'T'};
constexpr uint8_t kRecStream = 1;
constexpr uint8_t kRecSample = 2;
constexpr uint8_t kRecInfo = 3;
constexpr uint32_t kMaxRecord = 1u << 20;

template <typename T>
bool ReadPod(const uint8_t*& p, const uint8_t* end, T* out)
{
    if (static_cast<size_t>(end - p) < sizeof(T)) return false;
    std::memcpy(out, p, sizeof(T));
    p += sizeof(T);
    return true;
}

bool ReadString16(const uint8_t*& p, const uint8_t* end, std::string* out)
{
    uint16_t n = 0;
    if (!ReadPod(p, end, &n) || static_cast<size_t>(end - p) < n) return false;
    out->assign(reinterpret_cast<const char*>(p), n);
    p += n;
    return true;
}
} // namespace

FILE* OpenFileUtf8(const std::string& path, const char* mode)
{
#if defined(_WIN32)
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return nullptr;
    std::wstring wpath(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen);
    std::wstring wmode(mode, mode + std::strlen(mode));
    return _wfopen(wpath.c_str(), wmode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// Stream

size_t Stream::IndexAt(double t) const
{
    auto it = std::upper_bound(times.begin(), times.end(), t);
    if (it == times.begin()) return 0;
    return static_cast<size_t>(it - times.begin()) - 1;
}

void Stream::Bracket(double t, size_t* a, size_t* b, float* f) const
{
    const size_t n = times.size();
    if (n == 0)
    {
        *a = *b = 0;
        *f = 0.0f;
        return;
    }
    if (t <= times.front())
    {
        *a = *b = 0;
        *f = 0.0f;
        return;
    }
    if (t >= times.back())
    {
        *a = *b = n - 1;
        *f = 0.0f;
        return;
    }
    const size_t i = IndexAt(t);
    *a = i;
    *b = i + 1 < n ? i + 1 : i;
    const double span = times[*b] - times[*a];
    *f = span > 1e-9 ? static_cast<float>((t - times[*a]) / span) : 0.0f;
}

// ---------------------------------------------------------------------------------------------------------------
// Reader

bool TapeReader::Load(const std::string& path, std::string* error)
{
    auto fail = [&](const char* why) {
        if (error != nullptr) *error = why;
        return false;
    };

    FILE* file = OpenFileUtf8(path, "rb");
    if (file == nullptr) return fail("cannot open the tape");
    std::vector<uint8_t> bytes;
    {
        uint8_t chunk[1 << 16];
        size_t n = 0;
        while ((n = std::fread(chunk, 1, sizeof(chunk), file)) > 0) bytes.insert(bytes.end(), chunk, chunk + n);
    }
    std::fclose(file);

    const uint8_t* p = bytes.data();
    const uint8_t* end = p + bytes.size();
    uint32_t version = 0;
    if (bytes.size() < 8 || std::memcmp(p, kMagic, 4) != 0) return fail("not a MacXR Bridge OpenXR tape");
    p += 4;
    ReadPod(p, end, &version);
    if (version != kTapeVersion) return fail("unsupported tape version");

    struct Raw
    {
        double t;
        uint32_t offset;
        uint32_t size;
    };
    std::unordered_map<uint32_t, std::string> keys;
    std::unordered_map<std::string, std::vector<Raw>> raw;
    std::unordered_map<std::string, Stream> streams;
    std::map<std::string, std::string> info;

    while (p < end)
    {
        uint8_t type = 0;
        uint32_t size = 0;
        if (!ReadPod(p, end, &type) || !ReadPod(p, end, &size) || size > kMaxRecord || static_cast<size_t>(end - p) < size)
            break; // a tape cut short (the app was killed while recording) keeps what was complete
        const uint8_t* q = p;
        const uint8_t* qend = p + size;
        p += size;

        if (type == kRecStream)
        {
            uint32_t id = 0;
            uint8_t kind = 0;
            std::string key;
            if (!ReadPod(q, qend, &id) || !ReadPod(q, qend, &kind) || !ReadString16(q, qend, &key)) continue;
            keys[id] = key;
            Stream& s = streams[key];
            s.key = key;
            s.kind = static_cast<StreamKind>(kind);
        }
        else if (type == kRecSample)
        {
            uint32_t id = 0;
            double t = 0.0;
            if (!ReadPod(q, qend, &id) || !ReadPod(q, qend, &t)) continue;
            auto k = keys.find(id);
            if (k == keys.end()) continue;
            Stream& s = streams[k->second];
            const uint32_t n = static_cast<uint32_t>(qend - q);
            raw[k->second].push_back({t, static_cast<uint32_t>(s.data.size()), n});
            s.data.insert(s.data.end(), q, qend);
        }
        else if (type == kRecInfo)
        {
            std::string key, value;
            if (ReadString16(q, qend, &key) && ReadString16(q, qend, &value)) info[key] = value;
        }
    }

    bool any = false;
    double start = 0.0, stop = 0.0;
    size_t samples = 0;
    for (auto& entry : streams)
    {
        Stream& s = entry.second;
        std::vector<Raw>& r = raw[entry.first];
        // Samples can arrive out of order (a query for a past time, e.g. the camera's capture time).
        std::stable_sort(r.begin(), r.end(), [](const Raw& a, const Raw& b) { return a.t < b.t; });
        s.times.reserve(r.size());
        s.offsets.reserve(r.size());
        s.sizes.reserve(r.size());
        for (const Raw& x : r)
        {
            s.times.push_back(x.t);
            s.offsets.push_back(x.offset);
            s.sizes.push_back(x.size);
        }
        samples += r.size();
        if (!r.empty())
        {
            if (!any || r.front().t < start) start = r.front().t;
            if (!any || r.back().t > stop) stop = r.back().t;
            any = true;
        }
    }
    for (auto it = streams.begin(); it != streams.end();)
        it = it->second.Count() == 0 ? streams.erase(it) : std::next(it);

    if (streams.empty()) return fail("the tape has no samples");
    streams_ = std::move(streams);
    info_ = std::move(info);
    start_ = start;
    end_ = stop;
    samples_ = samples;
    return true;
}

const Stream* TapeReader::Find(const std::string& key) const
{
    auto it = streams_.find(key);
    return it == streams_.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------------------------------------------------------
// Writer

TapeWriter::~TapeWriter() { Close(); }

bool TapeWriter::Open(const std::string& path, std::string* error)
{
    Close();
    file_ = OpenFileUtf8(path, "wb");
    if (file_ == nullptr)
    {
        if (error != nullptr) *error = "cannot create the tape file";
        return false;
    }
    std::fwrite(kMagic, 1, 4, file_);
    std::fwrite(&kTapeVersion, sizeof(kTapeVersion), 1, file_);
    std::fflush(file_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = false;
        pending_.clear();
        ids_.clear();
        samples_ = 0;
    }
    thread_ = std::thread([this] { Run(); });
    return true;
}

size_t TapeWriter::Close()
{
    if (thread_.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    if (file_ != nullptr)
    {
        std::fclose(file_);
        file_ = nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return samples_;
}

size_t TapeWriter::Samples() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return samples_;
}

void TapeWriter::Run()
{
    std::vector<uint8_t> out;
    for (;;)
    {
        bool stop = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stop_; });
            out.swap(pending_);
            stop = stop_;
        }
        if (!out.empty() && file_ != nullptr)
        {
            std::fwrite(out.data(), 1, out.size(), file_);
            std::fflush(file_);
        }
        out.clear();
        if (stop) break;
    }
}

void TapeWriter::Append(const void* data, size_t size)
{
    const uint8_t* b = static_cast<const uint8_t*>(data);
    pending_.insert(pending_.end(), b, b + size);
}

void TapeWriter::Info(const std::string& key, const std::string& value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr) return;
    const uint16_t kn = static_cast<uint16_t>(std::min<size_t>(key.size(), 0xffff));
    const uint16_t vn = static_cast<uint16_t>(std::min<size_t>(value.size(), 0xffff));
    const uint8_t type = kRecInfo;
    const uint32_t size = 2u + kn + 2u + vn;
    Append(&type, 1);
    Append(&size, 4);
    Append(&kn, 2);
    Append(key.data(), kn);
    Append(&vn, 2);
    Append(value.data(), vn);
}

void TapeWriter::Write(const std::string& key, StreamKind kind, double t, const void* data, size_t size)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr || size > kMaxRecord - 16) return;
    auto it = ids_.find(key);
    uint32_t id = 0;
    if (it == ids_.end())
    {
        id = static_cast<uint32_t>(ids_.size() + 1);
        ids_.emplace(key, id);
        const uint16_t kn = static_cast<uint16_t>(std::min<size_t>(key.size(), 0xffff));
        const uint8_t type = kRecStream;
        const uint8_t k = static_cast<uint8_t>(kind);
        const uint32_t recSize = 4u + 1u + 2u + kn;
        Append(&type, 1);
        Append(&recSize, 4);
        Append(&id, 4);
        Append(&k, 1);
        Append(&kn, 2);
        Append(key.data(), kn);
    }
    else
    {
        id = it->second;
    }
    const uint8_t type = kRecSample;
    const uint32_t recSize = static_cast<uint32_t>(4 + 8 + size);
    Append(&type, 1);
    Append(&recSize, 4);
    Append(&id, 4);
    Append(&t, 8);
    Append(data, size);
    ++samples_;
}

} // namespace mxb
