#pragma once

#include "SwingTypes.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>

// 摆动物理用的向量 / 四元数运算。
// 与游戏代码使用的 Unity.Mathematics 和 ActorAnimation 工具函数语义一致（公式按反编译逐项对照），
// 复刻层的结果因此只和原版差浮点误差。
namespace GakumasLocal::SwingPhysicsFix {
    constexpr float kFloatMinNormal = 1.1754944e-38f;

    // ---------------------------------------------------------------- float3
    inline Float3 operator+(Float3 a, Float3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
    inline Float3 operator-(Float3 a, Float3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
    inline Float3 operator-(Float3 a) { return { -a.x, -a.y, -a.z }; }
    inline Float3 operator*(Float3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
    inline Float3 operator*(float s, Float3 a) { return { a.x * s, a.y * s, a.z * s }; }
    inline Float3& operator+=(Float3& a, Float3 b) { a = a + b; return a; }
    inline Float3& operator-=(Float3& a, Float3 b) { a = a - b; return a; }
    inline float Dot(Float3 a, Float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline Float3 Cross(Float3 a, Float3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
    inline float LengthSq(Float3 a) { return Dot(a, a); }
    inline float Length(Float3 a) { return std::sqrt(Dot(a, a)); }
    inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
    inline Float3 Lerp(Float3 a, Float3 b, float t) { return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t }; }
    inline bool IsFinite(Float3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }

    // std::pow(base, exponent) 加一个很小的结果缓存：子步里“每步比例换算”的 pow 底数和指数大多相同（柔软度、贴身力度、
    // 子步比例），pow 是确定性的，命中时返回同一个值，结果不变
    inline float PowCached(float base, float exponent) {
        struct Entry {
            float base, exponent, result;
            bool valid;
        };
        thread_local Entry cache[4] = {};
        thread_local unsigned next = 0;
        const auto same = [](float a, float b) {
            std::uint32_t x, y;
            std::memcpy(&x, &a, 4);
            std::memcpy(&y, &b, 4);
            return x == y;
        };
        for (const Entry& e : cache) {
            if (e.valid && same(e.base, base) && same(e.exponent, exponent)) return e.result;
        }
        const float result = std::pow(base, exponent);
        cache[next++ & 3u] = { base, exponent, result, true };
        return result;
    }

    // math.normalizesafe：长度平方不大于最小正规数时返回 0
    inline Float3 NormalizeSafe(Float3 v) {
        const float lenSq = Dot(v, v);
        if (!(lenSq > kFloatMinNormal)) return { 0.0f, 0.0f, 0.0f };
        const float inv = 1.0f / std::sqrt(lenSq);
        return v * inv;
    }

    // ---------------------------------------------------------------- quaternion
    inline Quat Identity() { return { 0.0f, 0.0f, 0.0f, 1.0f }; }
    inline float Dot(const Quat& a, const Quat& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

    // math.rotate(q, v)
    inline Float3 Rotate(const Quat& q, Float3 v) {
        const Float3 u{ q.x, q.y, q.z };
        const Float3 t = Cross(u, v) * 2.0f;
        return v + t * q.w + Cross(u, t);
    }

    // math.mul(a, b)：先 b 后 a
    inline Quat Mul(const Quat& a, const Quat& b) {
        return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                 a.w * b.y + a.y * b.w + a.z * b.x - a.x * b.z,
                 a.w * b.z + a.z * b.w + a.x * b.y - a.y * b.x,
                 a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
    }

    // math.inverse(q) = conjugate(q) / |q|²
    inline Quat Inverse(const Quat& q) {
        const float inv = 1.0f / Dot(q, q);
        return { -q.x * inv, -q.y * inv, -q.z * inv, q.w * inv };
    }

    inline Quat Normalize(const Quat& q) {
        const float inv = 1.0f / std::sqrt(Dot(q, q));
        return { q.x * inv, q.y * inv, q.z * inv, q.w * inv };
    }

    // math.nlerp
    inline Quat Nlerp(const Quat& a, Quat b, float t) {
        if (Dot(a, b) < 0.0f) b = { -b.x, -b.y, -b.z, -b.w };
        return Normalize({ a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z), a.w + t * (b.w - a.w) });
    }

    // math.slerp
    inline Quat Slerp(const Quat& a, Quat b, float t) {
        float d = Dot(a, b);
        if (d < 0.0f) {
            d = -d;
            b = { -b.x, -b.y, -b.z, -b.w };
        }
        if (d < 0.9995f) {
            const float angle = std::acos(d);
            const float s = 1.0f / std::sqrt(1.0f - d * d);
            const float w1 = std::sin(angle * (1.0f - t)) * s;
            const float w2 = std::sin(angle * t) * s;
            return { a.x * w1 + b.x * w2, a.y * w1 + b.y * w2, a.z * w1 + b.z * w2, a.w * w1 + b.w * w2 };
        }
        return Nlerp(a, b, t);
    }

    // quaternion.AxisAngle（不归一化轴，与 Unity.Mathematics 一致）
    inline Quat AxisAngle(Float3 axis, float angle) {
        const float s = std::sin(0.5f * angle);
        const float c = std::cos(0.5f * angle);
        return { axis.x * s, axis.y * s, axis.z * s, c };
    }

    // ActorSwingUtility.FromToRotation
    inline Quat FromToRotation(Float3 from, Float3 to) {
        const Float3 f = NormalizeSafe(from);
        const Float3 t = NormalizeSafe(to);
        const float d = t.y * f.y + t.x * f.x + t.z * f.z;
        if (d >= 1.0f) return Identity();
        Float3 axis;
        float angle;
        if (d <= -1.0f) {
            // 反向：绕任意垂直轴转 180°（轴不归一化，与原版相同）
            axis = { 0.0f, from.z, -from.y };
            if (LengthSq(axis) < 1e-10f) axis = { -from.z, 0.0f, from.x };
            angle = 3.1415927f;
        }
        else {
            axis = NormalizeSafe(Cross(from, to));
            angle = static_cast<float>(std::acos(static_cast<double>(d)));
        }
        return AxisAngle(axis, angle);
    }

    // ActorAnimationMathUtility.ToUnityEuler：四元数 → Unity 欧拉角（度，ZXY 顺序）
    // 原版 asin 的参数没有夹紧，浮点误差略超出 ±1 时得到 NaN；这里夹紧（只在原版产生 NaN 时结果不同）。
    inline Float3 ToUnityEuler(const Quat& q) {
        const float x = q.x, y = q.y, z = q.z, w = -q.w;
        const float s = x * w + z * y;
        double sinX = static_cast<double>(s + s);
        sinX = sinX > 1.0 ? 1.0 : (sinX < -1.0 ? -1.0 : sinX);
        const float ex = static_cast<float>(std::asin(sinX));
        const float ey = static_cast<float>(std::atan2(static_cast<double>((x * z - w * y) * -2.0f),
                                                       static_cast<double>(((w * w - x * x) - y * y) + z * z)));
        const float ez = static_cast<float>(std::atan2(static_cast<double>((x * y - w * z) * -2.0f),
                                                       static_cast<double>(((w * w - x * x) + y * y) - z * z)));
        return { -ex * 57.29578f, -ey * 57.29578f, -ez * 57.29578f };
    }

    // ActorAnimationMathUtility.ToUnityQuaternion：Unity 欧拉角（度）→ quaternion.EulerZXY
    inline Quat ToUnityQuaternion(Float3 eulerDegrees) {
        const Float3 r = eulerDegrees * 0.017453292f;
        const float sx = std::sin(0.5f * r.x), cx = std::cos(0.5f * r.x);
        const float sy = std::sin(0.5f * r.y), cy = std::cos(0.5f * r.y);
        const float sz = std::sin(0.5f * r.z), cz = std::cos(0.5f * r.z);
        return { sx * cy * cz + sy * sz * cx,
                 sy * cx * cz - sx * sz * cy,
                 sz * cx * cy - sx * sy * cz,
                 cx * cy * cz + sy * sz * sx };
    }

    // 角度（度）规范到 (-180, 180]
    inline float WrapDegrees(float a) {
        a = std::fmod(a, 360.0f);
        if (a > 180.0f) a -= 360.0f;
        else if (a <= -180.0f) a += 360.0f;
        return a;
    }

    // 角度 v（度，(-180, 180]）夹到 [lo, hi]，按圆周距离：在范围内（含差 360° 的等价值）不变；
    // 在范围外取圆周距离更近的边界（线性 clamp 会把刚越过 180° 的值夹到另一端，见 docs/solver-improvements.md 第 3 节）。
    // lo > hi 的数据与原版 clamp 一样返回 lo。
    inline float ClampAngleCircular(float v, float lo, float hi) {
        if (!(lo <= hi)) return lo;
        if (hi - lo >= 360.0f || std::isnan(v)) return v;
        for (const float k : { 0.0f, 360.0f, -360.0f }) {
            if (v + k >= lo && v + k <= hi) return v;
        }
        return std::fabs(WrapDegrees(v - lo)) < std::fabs(WrapDegrees(v - hi)) ? lo : hi;
    }

    // 锁 x（欧拉 x 的范围是 [0, 0]）时保方向的角度限制：把骨骼方向 local·u 分解成 Fick 角（先绕 z、再绕 y，
    // 即 Unity ZXY 欧拉 x = 0），y、z 各自按圆周距离夹进盒子。
    // 方向在盒子里时只去掉绕骨骼轴的扭转、方向不变；逐轴截断欧拉角（原版）会把方向拨偏约 |x|，
    // 弹簧下一步又拉回来，于是每帧来回翻（docs/phase2-plan.md §8.2）。
    // 同一方向有两组 Fick 角（z 与 180° − z 两支，扭转差 180°）：先取夹紧后方向离 local·u 最近的一支（两支都在盒子里时
    // 都是 0），一样近时取离 prev（上一步的结果，无效时用当前欧拉角，度）近的一支，保持扭转连续。
    // 只按 prev 选支会卡在盒子外的那一支、一直被夹（逐帧跟踪：限制每步改 179°，方向在盒子的缺口两边来回跳 45°）。
    // 返回夹紧后的 (y, z)（度）。
    inline void LimitFickLockedX(const Quat& local, Float3 u, Float3 lo, Float3 hi, float prevY, float prevZ, float& outY, float& outZ) {
        const float ul = Length(u);
        if (!(ul > 1e-6f)) {
            outY = ClampAngleCircular(prevY, lo.y, hi.y);
            outZ = ClampAngleCircular(prevZ, lo.z, hi.z);
            return;
        }
        u = u * (1.0f / ul);
        const Float3 d = Rotate(local, u);
        const float rho = std::sqrt(u.x * u.x + u.y * u.y);
        float zs[2] = { prevZ, prevZ };
        int nz = 1;
        if (rho > 1e-5f) {
            float sn = d.y / rho;
            sn = sn > 1.0f ? 1.0f : (sn < -1.0f ? -1.0f : sn);
            const float phi = std::atan2(u.y, u.x) * 57.29578f;
            const float a = std::asin(sn) * 57.29578f;
            zs[0] = WrapDegrees(a - phi);
            zs[1] = WrapDegrees(180.0f - a - phi);
            nz = 2;
        }
        float bestErr = 0.0f, bestNear = 0.0f;
        for (int k = 0; k < nz; ++k) {
            const float z = zs[k];
            const float zr = z * 0.017453292f;
            const Float3 w{ u.x * std::cos(zr) - u.y * std::sin(zr), u.x * std::sin(zr) + u.y * std::cos(zr), u.z };
            float y = prevY;
            if (w.x * w.x + w.z * w.z > 1e-10f && d.x * d.x + d.z * d.z > 1e-10f) {
                y = WrapDegrees((std::atan2(d.x, d.z) - std::atan2(w.x, w.z)) * 57.29578f);
            }
            const float yc = ClampAngleCircular(y, lo.y, hi.y), zc = ClampAngleCircular(z, lo.z, hi.z);
            const float err = 1.0f - Dot(Rotate(ToUnityQuaternion({ 0.0f, yc, zc }), u), d);
            const float near = std::fabs(WrapDegrees(yc - prevY)) + std::fabs(WrapDegrees(zc - prevZ));
            if (k == 0 || err < bestErr - 1e-5f || (err < bestErr + 1e-5f && near < bestNear)) {
                bestErr = err;
                bestNear = near;
                outY = yc;
                outZ = zc;
            }
        }
    }

    // ---------------------------------------------------------------- ActorSwingAffineTransform
    inline Float3 Transform(const AffineTx& a, Float3 p) { return a.t + Rotate(a.r, p); }

    inline AffineTx Mul(const AffineTx& a, const AffineTx& b) {
        return { Transform(a, b.t), Mul(a.r, b.r) };
    }

    inline AffineTx Inverse(const AffineTx& a) {
        const Quat r = Inverse(a.r);
        return { Rotate(r, -a.t), r };
    }

    // ActorSwingUtility.UpdateSpringPosition：把 child 拉回到距 self 为 length 的位置
    inline Float3 UpdateSpringPosition(Float3 self, Float3 child, float length) {
        const Float3 d = child - self;
        const float lenSq = Dot(d, d);
        if (!(lenSq > 9.9999994e-11f)) return self;
        const float len = std::sqrt(lenSq);
        return { (d.x / len) * length + self.x, (d.y / len) * length + self.y, (d.z / len) * length + self.z };
    }

    // ActorSwingUtility.GetRootCorrectionCancelPosition：根运动抵消量（水平 x、z 与竖直 y 分开）
    inline Float3 RootCancel(Float3 hips, const ManageData& manage, float boneRootWeight) {
        const float h = 1.0f - manage.rootWeight * manage.rootHorizontalWeight * boneRootWeight;
        const float v = 1.0f - manage.rootWeight * manage.rootVerticalWeight * boneRootWeight;
        return { h * hips.x, v * hips.y, h * hips.z };
    }

    // 以 origin 为中心缩放位置（身高修正）
    inline Float3 ScaleAround(Float3 p, Float3 origin, float scale) {
        return { origin.x + (p.x - origin.x) * scale, origin.y + (p.y - origin.y) * scale, origin.z + (p.z - origin.z) * scale };
    }
}
