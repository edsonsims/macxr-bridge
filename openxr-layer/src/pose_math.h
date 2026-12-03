// SPDX-License-Identifier: MIT
//
// Small pose helpers for the layer: composition, inverse and interpolation of XrPosef.

#pragma once

#include <openxr/openxr.h>

#include <cmath>

namespace mxb
{

inline XrQuaternionf QMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

inline XrQuaternionf QConj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }

inline XrVector3f QRotate(const XrQuaternionf& q, const XrVector3f& v)
{
    // v' = v + 2w(u x v) + 2u x (u x v)
    const XrVector3f u{q.x, q.y, q.z};
    const XrVector3f c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const XrVector3f c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return {v.x + 2.0f * (q.w * c1.x + c2.x), v.y + 2.0f * (q.w * c1.y + c2.y), v.z + 2.0f * (q.w * c1.z + c2.z)};
}

inline XrQuaternionf QNormalize(const XrQuaternionf& q)
{
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-12f) return {0.0f, 0.0f, 0.0f, 1.0f};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// Pose of A in C, from A in B and B in C.
inline XrPosef Compose(const XrPosef& aInB, const XrPosef& bInC)
{
    XrPosef out;
    out.orientation = QNormalize(QMul(bInC.orientation, aInB.orientation));
    const XrVector3f p = QRotate(bInC.orientation, aInB.position);
    out.position = {p.x + bInC.position.x, p.y + bInC.position.y, p.z + bInC.position.z};
    return out;
}

// Pose of B in A, from A in B.
inline XrPosef Inverse(const XrPosef& aInB)
{
    XrPosef out;
    out.orientation = QConj(aInB.orientation);
    const XrVector3f p = QRotate(out.orientation, aInB.position);
    out.position = {-p.x, -p.y, -p.z};
    return out;
}

inline XrPosef Identity()
{
    XrPosef p;
    p.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    p.position = {0.0f, 0.0f, 0.0f};
    return p;
}

inline float Lerp(float a, float b, float f) { return a + (b - a) * f; }

inline XrVector3f Lerp(const XrVector3f& a, const XrVector3f& b, float f)
{
    return {Lerp(a.x, b.x, f), Lerp(a.y, b.y, f), Lerp(a.z, b.z, f)};
}

inline XrQuaternionf Slerp(const XrQuaternionf& a, XrQuaternionf b, float f)
{
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f)
    {
        b = {-b.x, -b.y, -b.z, -b.w};
        d = -d;
    }
    if (d > 0.9995f)
        return QNormalize({Lerp(a.x, b.x, f), Lerp(a.y, b.y, f), Lerp(a.z, b.z, f), Lerp(a.w, b.w, f)});
    const float theta = std::acos(d);
    const float s = std::sin(theta);
    const float wa = std::sin((1.0f - f) * theta) / s;
    const float wb = std::sin(f * theta) / s;
    return {wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z, wa * a.w + wb * b.w};
}

inline XrPosef Lerp(const XrPosef& a, const XrPosef& b, float f)
{
    XrPosef out;
    out.orientation = Slerp(a.orientation, b.orientation, f);
    out.position = Lerp(a.position, b.position, f);
    return out;
}

inline XrFovf Lerp(const XrFovf& a, const XrFovf& b, float f)
{
    return {Lerp(a.angleLeft, b.angleLeft, f), Lerp(a.angleRight, b.angleRight, f), Lerp(a.angleUp, b.angleUp, f),
            Lerp(a.angleDown, b.angleDown, f)};
}

} // namespace mxb
