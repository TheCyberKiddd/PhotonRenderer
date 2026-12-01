#pragma once

// Small, self-contained vector maths for the live viewer. Right-handed, +Y up,
// metres; the camera looks down its local -Z like every other sample.

#include <cmath>

namespace cyber::photon
{

constexpr float kPi = 3.14159265358979f;

struct Vec3
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

inline Vec3 V3(float x, float y, float z) noexcept
{
    return Vec3{x, y, z};
}
inline Vec3 operator+(Vec3 a, Vec3 b) noexcept
{
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline Vec3 operator-(Vec3 a, Vec3 b) noexcept
{
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline Vec3 operator-(Vec3 a) noexcept
{
    return {-a.x, -a.y, -a.z};
}
inline Vec3 operator*(Vec3 a, float s) noexcept
{
    return {a.x * s, a.y * s, a.z * s};
}
inline Vec3 operator*(float s, Vec3 a) noexcept
{
    return a * s;
}
inline Vec3 operator*(Vec3 a, Vec3 b) noexcept
{
    return {a.x * b.x, a.y * b.y, a.z * b.z};
}
inline Vec3 operator/(Vec3 a, float s) noexcept
{
    return a * (1.0f / s);
}
inline Vec3& operator+=(Vec3& a, Vec3 b) noexcept
{
    a = a + b;
    return a;
}
inline Vec3& operator-=(Vec3& a, Vec3 b) noexcept
{
    a = a - b;
    return a;
}
inline Vec3& operator*=(Vec3& a, float s) noexcept
{
    a = a * s;
    return a;
}
inline float Dot(Vec3 a, Vec3 b) noexcept
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline Vec3 Cross(Vec3 a, Vec3 b) noexcept
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float Length(Vec3 a) noexcept
{
    return std::sqrt(Dot(a, a));
}
inline Vec3 Normalize(Vec3 a) noexcept
{
    const float len = Length(a);
    return len > 1.0e-20f ? a / len : Vec3{0.0f, 1.0f, 0.0f};
}
inline float Clamp(float v, float lo, float hi) noexcept
{
    return v < lo ? lo : (v > hi ? hi : v);
}
inline float Lerp(float a, float b, float t) noexcept
{
    return a + (b - a) * t;
}
inline Vec3 Lerp(Vec3 a, Vec3 b, float t) noexcept
{
    return a + (b - a) * t;
}
inline float MaxComponent(Vec3 v) noexcept
{
    return v.x > v.y ? (v.x > v.z ? v.x : v.z) : (v.y > v.z ? v.y : v.z);
}

// Row-major 3x3 rotation.
struct Mat3
{
    Vec3 r0{1.0f, 0.0f, 0.0f};
    Vec3 r1{0.0f, 1.0f, 0.0f};
    Vec3 r2{0.0f, 0.0f, 1.0f};
};

inline Vec3 Mul(const Mat3& m, Vec3 v) noexcept
{
    return {Dot(m.r0, v), Dot(m.r1, v), Dot(m.r2, v)};
}

inline Mat3 Transpose(const Mat3& m) noexcept
{
    return {{m.r0.x, m.r1.x, m.r2.x}, {m.r0.y, m.r1.y, m.r2.y}, {m.r0.z, m.r1.z, m.r2.z}};
}

inline Mat3 Mul(const Mat3& a, const Mat3& b) noexcept
{
    const Mat3 bt = Transpose(b);
    return {{Dot(a.r0, bt.r0), Dot(a.r0, bt.r1), Dot(a.r0, bt.r2)},
            {Dot(a.r1, bt.r0), Dot(a.r1, bt.r1), Dot(a.r1, bt.r2)},
            {Dot(a.r2, bt.r0), Dot(a.r2, bt.r1), Dot(a.r2, bt.r2)}};
}

// Rotation from yaw (about +Y), pitch (about +X) and roll (about +Z), radians,
// applied roll first, then pitch, then yaw.
inline Mat3 EulerYXZ(float yaw, float pitch, float roll) noexcept
{
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float cp = std::cos(pitch), sp = std::sin(pitch);
    const float cr = std::cos(roll), sr = std::sin(roll);
    const Mat3 ry{{cy, 0.0f, sy}, {0.0f, 1.0f, 0.0f}, {-sy, 0.0f, cy}};
    const Mat3 rx{{1.0f, 0.0f, 0.0f}, {0.0f, cp, -sp}, {0.0f, sp, cp}};
    const Mat3 rz{{cr, -sr, 0.0f}, {sr, cr, 0.0f}, {0.0f, 0.0f, 1.0f}};
    return Mul(ry, Mul(rx, rz));
}

// Affine transform as three rows of a 3x4 matrix: p' = [r | t] p.
struct Affine
{
    float m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
};

inline Affine Compose(Vec3 position, const Mat3& rotation, Vec3 scale) noexcept
{
    Affine a;
    const Vec3 rows[3] = {rotation.r0, rotation.r1, rotation.r2};
    const float t[3] = {position.x, position.y, position.z};
    for (int i = 0; i < 3; ++i)
    {
        a.m[i][0] = rows[i].x * scale.x;
        a.m[i][1] = rows[i].y * scale.y;
        a.m[i][2] = rows[i].z * scale.z;
        a.m[i][3] = t[i];
    }
    return a;
}

// Inverse of position * rotation * scale without a general 3x4 inversion.
inline Affine ComposeInverse(Vec3 position, const Mat3& rotation, Vec3 scale) noexcept
{
    const Mat3 rt = Transpose(rotation);
    const Vec3 inv{1.0f / scale.x, 1.0f / scale.y, 1.0f / scale.z};
    const Vec3 rows[3] = {rt.r0 * inv.x, rt.r1 * inv.y, rt.r2 * inv.z};
    Affine a;
    for (int i = 0; i < 3; ++i)
    {
        a.m[i][0] = rows[i].x;
        a.m[i][1] = rows[i].y;
        a.m[i][2] = rows[i].z;
        a.m[i][3] = -Dot(rows[i], position);
    }
    return a;
}

inline Vec3 TransformPoint(const Affine& a, Vec3 p) noexcept
{
    return {a.m[0][0] * p.x + a.m[0][1] * p.y + a.m[0][2] * p.z + a.m[0][3],
            a.m[1][0] * p.x + a.m[1][1] * p.y + a.m[1][2] * p.z + a.m[1][3],
            a.m[2][0] * p.x + a.m[2][1] * p.y + a.m[2][2] * p.z + a.m[2][3]};
}

inline Vec3 TransformDir(const Affine& a, Vec3 d) noexcept
{
    return {a.m[0][0] * d.x + a.m[0][1] * d.y + a.m[0][2] * d.z,
            a.m[1][0] * d.x + a.m[1][1] * d.y + a.m[1][2] * d.z,
            a.m[2][0] * d.x + a.m[2][1] * d.y + a.m[2][2] * d.z};
}

}  // namespace cyber::photon
