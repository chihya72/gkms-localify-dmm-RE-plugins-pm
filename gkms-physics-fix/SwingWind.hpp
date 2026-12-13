#pragma once

#include "SwingTypes.hpp"

#include <cmath>

// ActorAnimationWindUtility.CalcWindPower 的 C++ 移植（平台无关）。
// 游戏的 IL2CPP 版每次调用约 0.65 µs（PC 实机），风力随位置变化时每根骨骼每个子步都要调用一次，是连续模式最大的开销。
// 运算顺序逐项照反编译（analysis/decomp/typed_named/009bef00_*CalcWindPower.c）与 Unity.Mathematics noise.cnoise，
// 只用 IEEE 单精度的加减乘、floor 和双精度 sin（同 math.sin = (float)System.Math.Sin(x)），结果与游戏逐位相同
// （离线对照录制里的游戏返回值，docs/perf-speedup.md）。不能让编译器把乘加合成 FMA，否则末位会不同。
// 噪声里成组的 4 路运算用 SIMD（x64 SSE2 / ARM64 NEON）：逐通道做与标量相同的 IEEE 运算，结果不变。
#if defined(__clang__)
#pragma float_control(push)
#pragma clang fp contract(off)
#endif

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#define GKMS_WIND_SSE2 1
#if defined(_MSC_VER)
// SSE4.1 的 roundps（floor）运行时按 CPU 选用；MSVC 不需要按函数开指令集
#include <intrin.h>
#include <smmintrin.h>
#define GKMS_WIND_SSE41 1
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GKMS_WIND_NEON 1
#endif

namespace GakumasLocal::SwingPhysicsFix::Wind {
    namespace Detail {
        // math.floor(float) = (float)Math.Floor((double)x)；floor 在单精度下是精确的
        inline float Floor(float x) { return std::floor(x); }
        inline float Frac(float x) { return x - Floor(x); }
        inline float Abs(float x) { return std::fabs(x); }
        // math.step(y, x) = x >= y ? 1 : 0
        inline float Step(float y, float x) { return x >= y ? 1.0f : 0.0f; }
        // noise 的 mod289 / permute / taylorInvSqrt / fade
        inline float Mod289(float x) { return x - Floor(x * (1.0f / 289.0f)) * 289.0f; }
        inline float Permute(float x) { return Mod289((34.0f * x + 1.0f) * x); }
        inline float TaylorInvSqrt(float r) { return 1.79284291400159f - 0.85373472095314f * r; }
        inline float Fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
        inline float Lerp(float a, float b, float t) { return a + t * (b - a); }
        // math.dot(float3, float3)
        inline float Dot3(float ax, float ay, float az, float bx, float by, float bz) { return ax * bx + ay * by + az * bz; }
    }

    // Unity.Mathematics noise.cnoise(float3)：经典 Perlin 噪声（Stefan Gustavson / Ashima Arts 的 classicnoise3D）
    inline float ClassicNoise(float px, float py, float pz) {
        using namespace Detail;
        const float pi0x = Floor(px), pi0y = Floor(py), pi0z = Floor(pz);
        float pi1x = pi0x + 1.0f, pi1y = pi0y + 1.0f, pi1z = pi0z + 1.0f;
        const float i0x = Mod289(pi0x), i0y = Mod289(pi0y), i0z = Mod289(pi0z);
        pi1x = Mod289(pi1x);
        pi1y = Mod289(pi1y);
        pi1z = Mod289(pi1z);
        const float f0x = Frac(px), f0y = Frac(py), f0z = Frac(pz);
        const float f1x = f0x - 1.0f, f1y = f0y - 1.0f, f1z = f0z - 1.0f;
        // ix = (i0x, i1x, i0x, i1x)，iy = (i0y, i0y, i1y, i1y)，iz0 = i0z，iz1 = i1z
        const float ix[4] = { i0x, pi1x, i0x, pi1x };
        const float iy[4] = { i0y, i0y, pi1y, pi1y };
        float gx0[4], gy0[4], gz0[4], gx1[4], gy1[4], gz1[4];
        for (int k = 0; k < 4; ++k) {
            const float ixy = Permute(Permute(ix[k]) + iy[k]);
            const float ixy0 = Permute(ixy + i0z);
            const float ixy1 = Permute(ixy + pi1z);

            float x0 = ixy0 * (1.0f / 7.0f);
            float y0 = Frac(Floor(x0) * (1.0f / 7.0f)) - 0.5f;
            x0 = Frac(x0);
            const float z0 = 0.5f - Abs(x0) - Abs(y0);
            const float s0 = Step(z0, 0.0f);
            x0 -= s0 * (Step(0.0f, x0) - 0.5f);
            y0 -= s0 * (Step(0.0f, y0) - 0.5f);
            gx0[k] = x0;
            gy0[k] = y0;
            gz0[k] = z0;

            float x1 = ixy1 * (1.0f / 7.0f);
            float y1 = Frac(Floor(x1) * (1.0f / 7.0f)) - 0.5f;
            x1 = Frac(x1);
            const float z1 = 0.5f - Abs(x1) - Abs(y1);
            const float s1 = Step(z1, 0.0f);
            x1 -= s1 * (Step(0.0f, x1) - 0.5f);
            y1 -= s1 * (Step(0.0f, y1) - 0.5f);
            gx1[k] = x1;
            gy1[k] = y1;
            gz1[k] = z1;
        }
        // g000 = k0, g100 = k1, g010 = k2, g110 = k3（第二组同理）
        // norm0 = taylorInvSqrt((g000·g000, g010·g010, g100·g100, g110·g110))
        const float n0_000 = TaylorInvSqrt(Dot3(gx0[0], gy0[0], gz0[0], gx0[0], gy0[0], gz0[0]));
        const float n0_010 = TaylorInvSqrt(Dot3(gx0[2], gy0[2], gz0[2], gx0[2], gy0[2], gz0[2]));
        const float n0_100 = TaylorInvSqrt(Dot3(gx0[1], gy0[1], gz0[1], gx0[1], gy0[1], gz0[1]));
        const float n0_110 = TaylorInvSqrt(Dot3(gx0[3], gy0[3], gz0[3], gx0[3], gy0[3], gz0[3]));
        const float n1_001 = TaylorInvSqrt(Dot3(gx1[0], gy1[0], gz1[0], gx1[0], gy1[0], gz1[0]));
        const float n1_011 = TaylorInvSqrt(Dot3(gx1[2], gy1[2], gz1[2], gx1[2], gy1[2], gz1[2]));
        const float n1_101 = TaylorInvSqrt(Dot3(gx1[1], gy1[1], gz1[1], gx1[1], gy1[1], gz1[1]));
        const float n1_111 = TaylorInvSqrt(Dot3(gx1[3], gy1[3], gz1[3], gx1[3], gy1[3], gz1[3]));

        const float n000 = Dot3(gx0[0] * n0_000, gy0[0] * n0_000, gz0[0] * n0_000, f0x, f0y, f0z);
        const float n100 = Dot3(gx0[1] * n0_100, gy0[1] * n0_100, gz0[1] * n0_100, f1x, f0y, f0z);
        const float n010 = Dot3(gx0[2] * n0_010, gy0[2] * n0_010, gz0[2] * n0_010, f0x, f1y, f0z);
        const float n110 = Dot3(gx0[3] * n0_110, gy0[3] * n0_110, gz0[3] * n0_110, f1x, f1y, f0z);
        const float n001 = Dot3(gx1[0] * n1_001, gy1[0] * n1_001, gz1[0] * n1_001, f0x, f0y, f1z);
        const float n101 = Dot3(gx1[1] * n1_101, gy1[1] * n1_101, gz1[1] * n1_101, f1x, f0y, f1z);
        const float n011 = Dot3(gx1[2] * n1_011, gy1[2] * n1_011, gz1[2] * n1_011, f0x, f1y, f1z);
        const float n111 = Dot3(gx1[3] * n1_111, gy1[3] * n1_111, gz1[3] * n1_111, f1x, f1y, f1z);

        const float fx = Fade(f0x), fy = Fade(f0y), fz = Fade(f0z);
        const float nz0 = Lerp(n000, n001, fz);
        const float nz1 = Lerp(n100, n101, fz);
        const float nz2 = Lerp(n010, n011, fz);
        const float nz3 = Lerp(n110, n111, fz);
        const float nyz0 = Lerp(nz0, nz2, fy);
        const float nyz1 = Lerp(nz1, nz3, fy);
        const float nxyz = Lerp(nyz0, nyz1, fx);
        return 2.2f * nxyz;
    }

    // ---------------------------------------------------------------- 4 路版本（与 ClassicNoise 逐位相同）
    namespace Simd {
#if defined(GKMS_WIND_SSE2)
        using V = __m128;
        inline V Set(float a) { return _mm_set1_ps(a); }
        inline V Set(float a, float b, float c, float d) { return _mm_setr_ps(a, b, c, d); }
        inline V Add(V a, V b) { return _mm_add_ps(a, b); }
        inline V Sub(V a, V b) { return _mm_sub_ps(a, b); }
        inline V Mul(V a, V b) { return _mm_mul_ps(a, b); }
        inline V Abs(V a) { return _mm_and_ps(a, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))); }
        // x >= y ? 1 : 0（NaN 为 0）
        inline V StepGe(V x, V y) { return _mm_and_ps(_mm_cmpge_ps(x, y), _mm_set1_ps(1.0f)); }
        // 与 std::floor 逐位相同。S41 = CPU 支持 SSE4.1 时用 roundps；否则只用 SSE2：|x| < 2^23 时截断后按需减 1，
        // 结果为 0 时带上 x 的符号（floor(−0) = −0）；其余（大数、无穷、NaN）原样返回
        template <bool S41>
        inline V Floor(V x) {
#if defined(GKMS_WIND_SSE41)
            if constexpr (S41) return _mm_floor_ps(x);
#endif
            const V sign = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)));
            const V small = _mm_cmplt_ps(Abs(x), _mm_set1_ps(8388608.0f));
            V t = _mm_cvtepi32_ps(_mm_cvttps_epi32(x));
            t = _mm_sub_ps(t, _mm_and_ps(_mm_cmpgt_ps(t, x), _mm_set1_ps(1.0f)));
            t = _mm_or_ps(t, _mm_and_ps(_mm_cmpeq_ps(t, _mm_setzero_ps()), _mm_and_ps(x, sign)));
            return _mm_or_ps(_mm_and_ps(small, t), _mm_andnot_ps(small, x));
        }
        template <bool S41>
        inline float FloorScalar(float x) {
#if defined(GKMS_WIND_SSE41)
            if constexpr (S41) return _mm_cvtss_f32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(x)));
#endif
            return std::floor(x);
        }
        inline bool HasSse41() {
#if defined(GKMS_WIND_SSE41)
            int r[4] = {};
            __cpuid(r, 1);
            return (r[2] & (1 << 19)) != 0;
#else
            return false;
#endif
        }
        inline void Store(V a, float* out) { _mm_storeu_ps(out, a); }
#elif defined(GKMS_WIND_NEON)
        using V = float32x4_t;
        inline V Set(float a) { return vdupq_n_f32(a); }
        inline V Set(float a, float b, float c, float d) {
            const float v[4] = { a, b, c, d };
            return vld1q_f32(v);
        }
        inline V Add(V a, V b) { return vaddq_f32(a, b); }
        inline V Sub(V a, V b) { return vsubq_f32(a, b); }
        inline V Mul(V a, V b) { return vmulq_f32(a, b); }
        inline V Abs(V a) { return vabsq_f32(a); }
        inline V StepGe(V x, V y) { return vreinterpretq_f32_u32(vandq_u32(vcgeq_f32(x, y), vreinterpretq_u32_f32(vdupq_n_f32(1.0f)))); }
        template <bool>
        inline V Floor(V x) { return vrndmq_f32(x); }
        template <bool>
        inline float FloorScalar(float x) { return std::floor(x); }
        inline bool HasSse41() { return false; }
        inline void Store(V a, float* out) { vst1q_f32(out, a); }
#else
        struct V {
            float v[4];
        };
        inline V Set(float a) { return { { a, a, a, a } }; }
        inline V Set(float a, float b, float c, float d) { return { { a, b, c, d } }; }
        template <typename F>
        inline V Map(V a, V b, F f) { return { { f(a.v[0], b.v[0]), f(a.v[1], b.v[1]), f(a.v[2], b.v[2]), f(a.v[3], b.v[3]) } }; }
        inline V Add(V a, V b) { return Map(a, b, [](float x, float y) { return x + y; }); }
        inline V Sub(V a, V b) { return Map(a, b, [](float x, float y) { return x - y; }); }
        inline V Mul(V a, V b) { return Map(a, b, [](float x, float y) { return x * y; }); }
        inline V Abs(V a) { return Map(a, a, [](float x, float) { return std::fabs(x); }); }
        inline V StepGe(V x, V y) { return Map(x, y, [](float a, float b) { return a >= b ? 1.0f : 0.0f; }); }
        template <bool>
        inline V Floor(V a) { return Map(a, a, [](float x, float) { return std::floor(x); }); }
        template <bool>
        inline float FloorScalar(float x) { return std::floor(x); }
        inline bool HasSse41() { return false; }
        inline void Store(V a, float* out) {
            for (int i = 0; i < 4; ++i) out[i] = a.v[i];
        }
#endif
        template <bool S41>
        inline V Frac(V x) { return Sub(x, Floor<S41>(x)); }
        template <bool S41>
        inline V Mod289(V x) { return Sub(x, Mul(Floor<S41>(Mul(x, Set(1.0f / 289.0f))), Set(289.0f))); }
        template <bool S41>
        inline V Permute(V x) { return Mod289<S41>(Mul(Add(Mul(Set(34.0f), x), Set(1.0f)), x)); }
        inline V TaylorInvSqrt(V r) { return Sub(Set(1.79284291400159f), Mul(Set(0.85373472095314f), r)); }

        // 一组 4 个梯度：gx、gy、gz 已按 taylorInvSqrt 归一化
        template <bool S41>
        inline void Gradients(V ixy, V& gx, V& gy, V& gz) {
            const V zero = Set(0.0f), half = Set(0.5f);
            V x = Mul(ixy, Set(1.0f / 7.0f));
            V y = Sub(Frac<S41>(Mul(Floor<S41>(x), Set(1.0f / 7.0f))), half);
            x = Frac<S41>(x);
            const V z = Sub(Sub(half, Abs(x)), Abs(y));
            const V s = StepGe(zero, z);
            x = Sub(x, Mul(s, Sub(StepGe(x, zero), half)));
            y = Sub(y, Mul(s, Sub(StepGe(y, zero), half)));
            const V n = TaylorInvSqrt(Add(Add(Mul(x, x), Mul(y, y)), Mul(z, z)));
            gx = Mul(x, n);
            gy = Mul(y, n);
            gz = Mul(z, n);
        }
    }

    template <bool S41>
    inline float ClassicNoise4(float px, float py, float pz) {
        using Detail::Fade;
        using Detail::Lerp;
        const auto floor1 = [](float v) { return Simd::FloorScalar<S41>(v); };
        const auto mod289 = [&](float v) { return v - floor1(v * (1.0f / 289.0f)) * 289.0f; };
        const float pi0x = floor1(px), pi0y = floor1(py), pi0z = floor1(pz);
        const float i0x = mod289(pi0x), i0y = mod289(pi0y), i0z = mod289(pi0z);
        const float i1x = mod289(pi0x + 1.0f), i1y = mod289(pi0y + 1.0f), i1z = mod289(pi0z + 1.0f);
        const float f0x = px - floor1(px), f0y = py - floor1(py), f0z = pz - floor1(pz);
        const float f1x = f0x - 1.0f, f1y = f0y - 1.0f, f1z = f0z - 1.0f;
        using namespace Simd;
        const V ixy = Permute<S41>(Add(Permute<S41>(Set(i0x, i1x, i0x, i1x)), Set(i0y, i0y, i1y, i1y)));
        V gx0, gy0, gz0, gx1, gy1, gz1;
        Gradients<S41>(Permute<S41>(Add(ixy, Set(i0z))), gx0, gy0, gz0);
        Gradients<S41>(Permute<S41>(Add(ixy, Set(i1z))), gx1, gy1, gz1);
        // 各通道的偏移：(000, 100, 010, 110) 与 (001, 101, 011, 111)
        const V fx = Set(f0x, f1x, f0x, f1x), fy = Set(f0y, f0y, f1y, f1y);
        const V n0 = Add(Add(Mul(gx0, fx), Mul(gy0, fy)), Mul(gz0, Set(f0z)));
        const V n1 = Add(Add(Mul(gx1, fx), Mul(gy1, fy)), Mul(gz1, Set(f1z)));
        float nz[4];
        Store(Add(n0, Mul(Set(Fade(f0z)), Sub(n1, n0))), nz);
        const float fy2 = Fade(f0y);
        const float nyz0 = Lerp(nz[0], nz[2], fy2);
        const float nyz1 = Lerp(nz[1], nz[3], fy2);
        return 2.2f * Lerp(nyz0, nyz1, Fade(f0x));
    }

    // 一个子步内与骨骼位置无关的部分（同一 manage、同一时间的所有骨骼共用）
    struct StepTerms {
        float baseX = 0.0f, baseY = 0.0f, baseZ = 0.0f;  // globalForce + float3.zero + 正弦波
        float fluctuation = 0.0f, randomFluctuation = 0.0f;  // 噪声坐标 = 位置 × 波动系数 × time（照 C# 的顺序分两次乘）
        float time = 0.0f;
        float windPower = 0.0f, randomPower = 0.0f;
        float rangeMin = 0.0f;   // windRangeMin × 0.01
        float rangeMax = 0.0f;   // windRangeMax × 0.01
        float rangeGain = 0.0f;  // sin(范围波) + 1
        Float3 direction{};
    };

    inline StepTerms Prepare(const ManageData& m, float time) {
        StepTerms s;
        // float3.zero（静态字段，恒为 0）：+0 会把 −0 变成 +0，照原样加
        constexpr float zero = 0.0f;
        const float ax = m.globalForce.x + zero, ay = m.globalForce.y + zero, az = m.globalForce.z + zero;
        const float wave = static_cast<float>(std::sin(static_cast<double>((time * m.windWaveFrequency + m.windWavePhase) * 6.2831855f)));
        // 反汇编：先算 amplitude × 0.01，再乘正弦（反编译显示的顺序不对）
        const float amplitude = wave * (m.windWaveAmplitude * 0.01f);
        s.baseX = ax + amplitude;
        s.baseY = ay + amplitude;
        s.baseZ = az + amplitude;
        s.fluctuation = m.windFluctuation;
        s.randomFluctuation = m.randomFluctuation;
        s.time = time;
        s.windPower = m.windPower;
        s.randomPower = m.randomPower;
        s.rangeMin = m.windRangeMin * 0.01f;
        s.rangeMax = m.windRangeMax * 0.01f;
        const float range = static_cast<float>(std::sin(static_cast<double>((time * m.windRangeFrequency + m.windRangePhase) * 6.2831855f)));
        s.rangeGain = range + 1.0f;
        s.direction = m.windDirection;
        return s;
    }

    inline float NoiseFast(float x, float y, float z) {
        static const bool sse41 = Simd::HasSse41();
        return sse41 ? ClassicNoise4<true>(x, y, z) : ClassicNoise4<false>(x, y, z);
    }

    // CalcWindPower(position, manage, time)：s 由 Prepare(manage, time) 得到
    inline Float3 At(const StepTerms& s, Float3 p) {
        const float wave = NoiseFast(p.x * s.fluctuation * s.time, p.y * s.fluctuation * s.time, p.z * s.fluctuation * s.time);
        const float gust = (wave * 0.5f + 0.5f) * 0.01f * s.windPower;
        float x = (s.baseX + gust) - s.rangeMin;
        float y = (s.baseY + gust) - s.rangeMin;
        float z = (s.baseZ + gust) - s.rangeMin;
        if (std::isnan(x) || x < 0.0f) x = 0.0f;
        if (std::isnan(y) || y < 0.0f) y = 0.0f;
        if (std::isnan(z) || z < 0.0f) z = 0.0f;
        x = s.rangeGain * x + s.rangeMin;
        y = s.rangeGain * y + s.rangeMin;
        z = s.rangeGain * z + s.rangeMin;
        // 夹到 rangeMax（照反汇编：上限是 NaN 时不夹；值是 NaN 时取上限）
        const float hi = s.rangeMax;
        const auto limit = [hi](float v) { return std::isnan(hi) || hi > v ? v : hi; };
        x = limit(x);
        y = limit(y);
        z = limit(z);
        const float rx = p.x * s.randomFluctuation * s.time, ry = p.y * s.randomFluctuation * s.time, rz = p.z * s.randomFluctuation * s.time;
        // 随机噪声强度为 0（常见）时：噪声输入有限则噪声有限，jitter = ±0，x + (±0) = x（x 不是 −0 时），不用算噪声
        const auto negativeZero = [](float v) { return v == 0.0f && std::signbit(v); };
        if (s.randomPower == 0.0f && std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz) && !negativeZero(x) && !negativeZero(y) &&
            !negativeZero(z)) {
            return { s.direction.x * x, s.direction.y * y, s.direction.z * z };
        }
        const float r = NoiseFast(rx, ry, rz);
        const float jitter = r * 0.01f * s.randomPower;
        return { s.direction.x * (x + jitter), s.direction.y * (y + jitter), s.direction.z * (z + jitter) };
    }

    inline Float3 Calc(Float3 position, const ManageData& m, float time) {
        return At(Prepare(m, time), position);
    }
}

#if defined(__clang__)
#pragma float_control(pop)
#endif
