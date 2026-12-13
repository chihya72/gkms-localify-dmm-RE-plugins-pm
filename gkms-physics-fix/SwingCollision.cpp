#include "Bindings.hpp"
#include "SwingCollision.hpp"
#include "SwingMath.hpp"


#include <array>
#include <bit>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

// 插件 Release 整体按 /Os（偏向代码体积）编译；物理的热点代码改为偏向速度（离线实测 /Os 慢约 15%）。只影响本文件
#ifdef _MSC_VER
#pragma optimize("t", on)
#endif

namespace GakumasLocal::SwingPhysicsFix::Collision {
    namespace {
        constexpr std::ptrdiff_t kObjectHeaderSize = 0x10;
        // 增强模式下每根骨骼最多处理几轮（夹角处推出一个碰撞体后可能又进入另一个）
        constexpr int kMaxPasses = 3;
        // 增强模式的柔软度（0–1）、贴身力度（0–1，1 = 游戏原样）、重力（倍 g，0–3）。开发时是设置项，这里固定为调好的值
        constexpr float kSoftness = 0.5f;
        constexpr float kBodyPull = 0.5f;
        constexpr float kGravity = 0.5f;
        // 上一步“所在侧”向量短于此值时视为没有方向信息（米）
        constexpr float kMinSide = 1e-4f;
        // 一步内移动超过此距离视为瞬移（切镜、重置），不使用碰撞记忆
        constexpr float kTeleportSq = 0.5f * 0.5f;
        // 软接触：柔软度为 1 时允许陷入碰撞半径之和的这一比例，每步修正剩余穿透的比例降到 (1 - kSoftRateRange)
        constexpr float kMaxSinkRatio = 0.35f;
        constexpr float kSoftRateRange = 0.75f;
        // 重力：物理每步 1/60 秒，真实重力每步增加的下落速度 = g × dt²（米/步）
        constexpr float kGravityPerStep = 9.81f * 0.01667f * 0.01667f;
        constexpr float kMaxGravitySpeed = 0.05f;     // 米/步，约 3 m/s
        constexpr float kGravityMinHeight = 1e-4f;    // 高于静止高度这么多才下落
        // 离静止高度不到这个距离时重力逐渐减弱到 0：重力只负责“被抬起后落回来”，不额外把头发往下压
        // （身体碰撞体之外的厚衣服没有碰撞，往下压就会陷进去）
        constexpr float kGravityFadeHeight = 0.025f;  // 米

        // 静止造型下骨骼的位置和朝向（本步内按父子顺序推出）
        struct RestFrame {
            Float3 position;
            Quat rotation;
        };

        // ---------------------------------------------------------------- 布局（Init 时从 il2cpp 读取）
        struct Layout {
            std::size_t skeletonDynamicBones = 0;
            std::size_t skeletonChainBones = 0;
            std::size_t dynamicSize = 0;
            std::size_t chainSize = 0;
            std::size_t staticSize = 0;
            std::size_t dynCollider = 0;
            std::size_t dynCollision = 0;
            std::size_t dynParentIndex = 0;
            std::size_t dynChildIndex = 0;
            std::size_t dynBoneLength = 0;
            std::size_t dynSelfTx = 0;
            std::size_t dynLocalTx = 0;
            std::size_t dynParentTx = 0;
            std::size_t dynChildSpeed = 0;
            std::size_t dynRootWeight = 0;
            std::size_t dynDynamicType = 0;  // 0 表示未知（不区分 Swing / Slide）
            std::size_t chainCollider = 0;
            std::size_t chainCollision = 0;
            std::size_t manageRootWeight = 0;
        };
        Layout L{};

        template <typename T>
        T& At(std::uint8_t* base, std::size_t offset) {
            return *reinterpret_cast<T*>(base + offset);
        }

        bool initialized = false;

        // ---------------------------------------------------------------- 统计
        // 计数先累加在线程本地，Scope 结束时一次性并入全局（多个角色在不同线程并行时，逐次原子加会争用同一缓存行）
        struct Counters {
            std::uint64_t dynamic = 0, chain = 0, hits = 0, extraHits = 0, flips = 0, tunnels = 0, velocity = 0, gravity = 0;
            std::uint64_t tests = 0, narrow = 0, sweeps = 0, parallel = 0;
        };
        thread_local Counters tlsCount;

        std::atomic<std::uint64_t> statDynamic{ 0 };
        std::atomic<std::uint64_t> statChain{ 0 };
        std::atomic<std::uint64_t> statHits{ 0 };
        std::atomic<std::uint64_t> statExtraHits{ 0 };
        std::atomic<std::uint64_t> statFlips{ 0 };
        std::atomic<std::uint64_t> statTunnels{ 0 };
        std::atomic<std::uint64_t> statVelocity{ 0 };
        std::atomic<std::uint64_t> statGravity{ 0 };
        std::atomic<std::uint64_t> statTests{ 0 };
        std::atomic<std::uint64_t> statNarrow{ 0 };
        std::atomic<std::uint64_t> statSweeps{ 0 };
        std::atomic<std::uint64_t> statParallel{ 0 };

        void FlushCounters() {
            Counters& c = tlsCount;
            const auto add = [](std::atomic<std::uint64_t>& target, std::uint64_t& value) {
                if (value) target.fetch_add(value, std::memory_order_relaxed);
                value = 0;
            };
            add(statDynamic, c.dynamic);
            add(statChain, c.chain);
            add(statHits, c.hits);
            add(statExtraHits, c.extraHits);
            add(statFlips, c.flips);
            add(statTunnels, c.tunnels);
            add(statVelocity, c.velocity);
            add(statGravity, c.gravity);
            add(statTests, c.tests);
            add(statNarrow, c.narrow);
            add(statSweeps, c.sweeps);
            add(statParallel, c.parallel);
        }

        // ---------------------------------------------------------------- 线程上下文
        int IndexOf(const std::uint8_t* p, const std::uint8_t* head, std::int32_t count, std::size_t stride) {
            if (!p || !head || p < head || stride == 0) return -1;
            const auto diff = static_cast<std::size_t>(p - head);
            if (diff % stride) return -1;
            const auto index = diff / stride;
            return index < static_cast<std::size_t>(count) ? static_cast<int>(index) : -1;
        }

        // 每个身体碰撞体的筛选信息（每步算一次）：快速球、掩码，以及穿透检测（扫掠）的包围信息
        struct StaticBound {
            Float3 hit{};            // 快速球（fastHitPosition / fastHitRadius）
            float hitRadius = 0.0f;
            std::uint32_t mask = 0, seatMask = 0;
            std::uint8_t forced = 0;  // 平面：游戏不做快速球判断，每次都交给游戏函数
            std::uint8_t sweep = 0;   // 0 不会做穿透检测；1 按下面的包围信息判断；2 无法判断（每次都要测）
            Float3 center{};         // 本步快速球中心（碰撞体自己的 fastHitPosition）
            float reach = 0.0f;      // 轴线两端到 center 的最大距离 + 最大半径：半径范围内的点都在 center 的这个距离内
            Float3 prevCenter{};     // 上一步快速球中心
            float prevSpan = 0.0f;   // 上一步轴线两端到 prevCenter 的最大距离
            float move = 0.0f;       // 轴线两端这一步移动距离的较大者
            float turn = 0.0f;       // 轴线方向的变化 |â − b̂|（= 2 sin(θ/2)），球为 0
            // 逐骨骼快速排除用（不开方）：扫掠够不到的距离上限 = min((a + |r| + move·b)·c, cap + |r|)
            float a = 0.0f, b = 1.0f, c = 0.0f, cap = 0.0f;
            bool usable = false;
        };

        struct Context {
            bool active = false;
            Memory* memory = nullptr;
            Mode mode = Mode::Port;
            std::uint8_t* dynHead = nullptr;
            std::int32_t dynCount = 0;
            std::uint8_t* chainHead = nullptr;
            std::int32_t chainCount = 0;
            std::vector<Collider> stepStatics;
            bool staticsCaptured = false;
            // 本步已推出的静止造型；stamp 每次 Scope 递增，旧条目自然失效
            std::vector<RestFrame> rest;
            std::vector<std::uint32_t> restStamp;
            std::uint32_t stamp = 0;
            // 本步时长相对游戏每步（1/60 秒）的比例：自研求解器用小步长时，各项“每步比例”按它换算
            float fraction = 1.0f;
            // 不做贴身力度的骨骼（按子骨下标非 0；SetBodyPullExempt）
            const std::uint8_t* pullExempt = nullptr;
            // 身体碰撞体的筛选信息（本步第一次需要时计算）与本骨骼的候选下标。
            // 筛选用的数据另存一份结构数组（逐骨骼的筛选循环无分支，编译器可向量化）
            std::vector<StaticBound> bounds;
            // 长度补齐到 4 的倍数（补齐项永远不入选），x64 上每次处理 4 个
            struct {
                std::vector<float> hx, hy, hz, hr;             // 快速球
                std::vector<float> a, b, c, cap;               // 扫掠距离上限的各项（c = 1、a = ∞ 表示只用 cap；总要测时 cap = ∞）
                std::vector<std::uint32_t> sweepMask, sweepMaskSeated;  // 可做穿透检测时为碰撞掩码，否则为 0
                std::vector<std::uint32_t> forced;             // 平面：全 1
                // 碰撞掩码（类型 4 为 0）：与骨骼掩码不相交的组合，Collide 与 Refine 都必然判为未命中，不入选
                std::vector<std::uint32_t> mask, maskSeated;
            } soa;
            const std::uint8_t* boundsSource = nullptr;
            int boundsCount = -1;
            bool boundsReady = false;
            bool sweepReady = false;
            std::vector<int> candidates;
            std::vector<std::uint64_t> selected;  // 入选位图

            [[nodiscard]] int DynamicIndex(const std::uint8_t* p) const { return IndexOf(p, dynHead, dynCount, L.dynamicSize); }
            [[nodiscard]] int ChainIndex(const std::uint8_t* p) const { return IndexOf(p, chainHead, chainCount, L.chainSize); }
        };
        thread_local Context tls;

        // 本步第一次进入碰撞函数时记下身体碰撞体（此时已按身高缩放，与碰撞测试时一致）
        void CaptureStatics(Context& ctx, const UnsafeListHead* statics) {
            if (ctx.staticsCaptured) return;
            ctx.staticsCaptured = true;
            const int n = statics && statics->ptr ? statics->length : 0;
            ctx.stepStatics.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
            for (int i = 0; i < n; ++i) {
                std::memcpy(&ctx.stepStatics[i], statics->ptr + static_cast<std::size_t>(i) * L.staticSize, sizeof(Collider));
            }
        }

        // ---------------------------------------------------------------- 几何
        Float3 ClosestOnSegment(Float3 a, Float3 b, Float3 p, float& t) {
            const Float3 d = b - a;
            const float lenSq = LengthSq(d);
            t = lenSq > 1e-12f ? Clamp01(Dot(p - a, d) / lenSq) : 0.0f;
            return a + d * t;
        }

        // 两线段最近点（Ericson, Real-Time Collision Detection 5.1.9），t 为第二条线段上的参数
        void ClosestSegmentSegment(Float3 p1, Float3 q1, Float3 p2, Float3 q2, Float3& c1, Float3& c2, float& t) {
            constexpr float eps = 1e-12f;
            const Float3 d1 = q1 - p1;
            const Float3 d2 = q2 - p2;
            const Float3 r = p1 - p2;
            const float a = Dot(d1, d1);
            const float e = Dot(d2, d2);
            const float f = Dot(d2, r);
            float s;
            if (a <= eps && e <= eps) {
                s = t = 0.0f;
            }
            else if (a <= eps) {
                s = 0.0f;
                t = Clamp01(f / e);
            }
            else {
                const float c = Dot(d1, r);
                if (e <= eps) {
                    t = 0.0f;
                    s = Clamp01(-c / a);
                }
                else {
                    const float b = Dot(d1, d2);
                    const float denom = a * e - b * b;
                    s = denom > eps ? Clamp01((b * f - c * e) / denom) : 0.0f;
                    t = (b * s + f) / e;
                    if (t < 0.0f) {
                        t = 0.0f;
                        s = Clamp01(-c / a);
                    }
                    else if (t > 1.0f) {
                        t = 1.0f;
                        s = Clamp01((b - c) / a);
                    }
                }
            }
            c1 = p1 + d1 * s;
            c2 = p2 + d2 * t;
        }

        bool IsRound(const Collider& c) { return c.type <= 2; }  // 球、胶囊、线段

        Float3 ClosestOnCollider(const Collider& to, Float3 p, float& t) {
            if (to.type == 0) {
                t = 0.0f;
                return to.position;
            }
            return ClosestOnSegment(to.position, to.subPosition, p, t);
        }

        Float3 PointOnCollider(const Collider& to, float t) {
            if (to.type == 0) return to.position;
            return to.position + (to.subPosition - to.position) * t;
        }

        float RadiusAt(const Collider& to, float t) {
            if (to.type == 0) return to.floatA;
            return (1.0f - t) * to.floatA + t * to.floatB;
        }

        // 从 to 指向 from 的分离向量，与游戏计算碰撞法线时取的点一致
        Float3 SideVector(const Collider& from, const Collider& to) {
            float t;
            if (from.type == 0) return from.position - ClosestOnCollider(to, from.position, t);
            if (to.type == 0) return ClosestOnSegment(from.position, from.subPosition, to.position, t) - to.position;
            Float3 a{}, b{};
            ClosestSegmentSegment(from.position, from.subPosition, to.position, to.subPosition, a, b, t);
            return a - b;
        }

        // 把上一步相对碰撞体的方向换到这一步：胶囊按轴线的转动旋转，球不变
        Float3 MapDirection(Float3 v, const Collider& prevTo, const Collider& to) {
            if (to.type == 0) return v;
            const Float3 dp = prevTo.subPosition - prevTo.position;
            const Float3 dc = to.subPosition - to.position;
            const float lp = LengthSq(dp), lc = LengthSq(dc);
            if (lp < 1e-12f || lc < 1e-12f) return v;
            const Float3 a = dp * (1.0f / std::sqrt(lp));
            const Float3 b = dc * (1.0f / std::sqrt(lc));
            const float c = Dot(a, b);
            if (c < -0.999f) return v;
            const Float3 k = Cross(a, b);
            // Rodrigues：把 a 转到 b 的最小旋转
            return v * c + Cross(k, v) + k * (Dot(k, v) / (1.0f + c));
        }

        bool MasksOverlap(const Collider& from, const Collider& to, bool seated) {
            if (from.type == 4 || to.type == 4) return false;
            auto a = from.collisionMask, b = to.collisionMask;
            if (seated) {
                a &= ~from.seatDisableMask;
                b &= ~to.seatDisableMask;
            }
            return (a & b) != 0;
        }

        Collider* StaticCollider(const UnsafeListHead* statics, int i) {
            return reinterpret_cast<Collider*>(statics->ptr + static_cast<std::size_t>(i) * L.staticSize);
        }

        // ---------------------------------------------------------------- 精确几何测试（ActorSwingCollisionUtility 的 Collision*2 系列）
        // 运算顺序按反编译；距离不大于 1e-5 时法线取 float3.zero（游戏读的是 float3.zero 静态字段）。
        // 只在命中时写 hit（调用方已清零）。
        Float3 NormalOrZero(float x, float y, float z, float len) {
            if (1e-05f < len) return { x / len, y / len, z / len };
            return { 0.0f, 0.0f, 0.0f };
        }

        // math.saturate：clamp(x, 0, 1) = max(0, min(1, x))，NaN 原样传出
        float Saturate(float x) {
            const float m = 1.0f < x ? 1.0f : x;
            return 0.0f > m ? 0.0f : m;
        }

        bool SphereSphere(const Collider& a, const Collider& b, HitInfo* hit) {
            const float dz = a.position.z - b.position.z;
            const float r = a.floatA + b.floatA;
            const float dx = a.position.x - b.position.x;
            const float dy = a.position.y - b.position.y;
            const float sum = dy * dy + dx * dx + dz * dz;
            if (!(sum <= r * r)) return false;
            hit->normal = NormalOrZero(dx, dy, dz, std::sqrt(sum));
            hit->position = b.position;
            hit->distance = r;
            return true;
        }

        // invert：线段型骨骼碰撞体对球形身体碰撞体时为 true（sphere 是身体碰撞体，法线从它指向线段）
        bool SphereCapsule(const Collider& sphere, const Collider& capsule, HitInfo* hit, bool invert) {
            const float dz = capsule.subPosition.z - capsule.position.z;
            const float dx = capsule.subPosition.x - capsule.position.x;
            const float dy = capsule.subPosition.y - capsule.position.y;
            float t = (sphere.position.x - capsule.position.x) * dx + (sphere.position.y - capsule.position.y) * dy +
                      (sphere.position.z - capsule.position.z) * dz;
            Float3 closest;
            float radius;
            if (t <= 0.0f) {
                closest = capsule.position;
                radius = capsule.floatA;
            }
            else {
                const float lenSq = dx * dx + dy * dy + dz * dz;
                if (lenSq <= t) {
                    closest = capsule.subPosition;
                    t = 1.0f;
                }
                else {
                    t = t / lenSq;
                    closest = { capsule.position.x + dx * t, capsule.position.y + dy * t, capsule.position.z + dz * t };
                }
                radius = (1.0f - t) * capsule.floatA + t * capsule.floatB;
            }
            radius = radius + sphere.floatA;
            Float3 d, position;
            if (!invert) {
                d = { sphere.position.x - closest.x, sphere.position.y - closest.y, sphere.position.z - closest.z };
                position = closest;
            }
            else {
                d = { closest.x - sphere.position.x, closest.y - sphere.position.y, closest.z - sphere.position.z };
                position = sphere.position;
            }
            const float sum = d.y * d.y + d.x * d.x + d.z * d.z;
            if (!(sum <= radius * radius)) return false;
            hit->normal = NormalOrZero(d.x, d.y, d.z, std::sqrt(sum));
            hit->position = position;
            hit->distance = radius;
            return true;
        }

        // 两线段最近点（Ericson 5.1.9 的写法，各处夹紧与 NaN 处理照原版）
        bool CapsuleCapsule(const Collider& a, const Collider& b, HitInfo* hit) {
            const float d1x = a.subPosition.x - a.position.x;
            const float d1z = a.subPosition.z - a.position.z;
            const float d2z = b.subPosition.z - b.position.z;
            const float rz = a.position.z - b.position.z;
            const float d1y = a.subPosition.y - a.position.y;
            const float d2x = b.subPosition.x - b.position.x;
            const float d2y = b.subPosition.y - b.position.y;
            const float rx = a.position.x - b.position.x;
            const float ry = a.position.y - b.position.y;
            const float A = d1x * d1x + d1y * d1y + d1z * d1z;
            const float E = d2y * d2y + d2x * d2x + d2z * d2z;
            float F = d2y * ry + d2x * rx + rz * d2z;
            float s = 0.0f, t = 0.0f;
            Float3 c1, c2;
            float ra, rb;
            bool interpolate = true;
            bool parallel = false;
            const auto clamp01 = [](float v) {
                if (std::isnan(v) || 1.0f < v) v = 1.0f;
                if (std::isnan(v) || v < 0.0f) v = 0.0f;
                return v;
            };
            if (1e-05f < A) {
                const float C = d1x * rx + d1y * ry + rz * d1z;
                if (E <= 1e-05f) {
                    s = clamp01(-C / A);
                    t = 0.0f;
                }
                else {
                    const float B = d2y * d1y + d2x * d1x + d1z * d2z;
                    const float denom = E * A - B * B;
                    // 原版用固定阈值判断近似平行（不按线段长度缩放）：短线段夹角较小时也按平行处理，
                    // 最近点取端点，与真实最近点不同（照原样保留，计入统计）
                    parallel = !(1e-05f < denom);
                    s = 1e-05f < denom ? clamp01((B * F - C * E) / denom) : 0.0f;
                    t = (B * s + F) / E;
                    if (t < 0.0f) {
                        s = clamp01(-C / A);
                        t = 0.0f;
                    }
                    else if (1.0f < t) {
                        s = Saturate((B - C) / A);
                        t = 1.0f;
                    }
                }
            }
            else if (E <= 1e-05f) {
                // 两条都退化成点
                c1 = a.position;
                c2 = b.position;
                rb = b.floatA;
                ra = a.floatA;
                interpolate = false;
            }
            else {
                s = 0.0f;
                t = F / E;
                if (std::isnan(t) || 1.0f < t) t = 1.0f;
                if (std::isnan(t)) t = 0.0f;
                else if (t < 0.0f) t = 0.0f;
            }
            if (interpolate) {
                c1 = { a.position.x + d1x * s, a.position.y + d1y * s, a.position.z + d1z * s };
                c2 = { b.position.x + d2x * t, b.position.y + d2y * t, b.position.z + d2z * t };
                rb = (1.0f - t) * b.floatA + t * b.floatB;
                ra = (1.0f - s) * a.floatA + s * a.floatB;
            }
            const float radius = rb + ra;
            const float dx = c1.x - c2.x, dy = c1.y - c2.y, dz = c1.z - c2.z;
            const float sum = dy * dy + dx * dx + dz * dz;
            if (!(sum <= radius * radius)) return false;
            hit->normal = NormalOrZero(dx, dy, dz, std::sqrt(sum));
            hit->position = c2;
            hit->distance = radius;
            if (parallel) ++tlsCount.parallel;
            return true;
        }

        // 平面：subPosition 为法线，floatA 为偏移
        bool SpherePlane(const Collider& a, const Collider& plane, HitInfo* hit) {
            const Float3& n = plane.subPosition;
            const float d = (a.position.y * n.y + a.position.x * n.x + a.position.z * n.z) - plane.floatA;
            if (!(d <= a.floatA)) return false;
            hit->normal = n;
            hit->position = a.position;
            hit->distance = a.floatA - d;
            return true;
        }

        bool CapsulePlane(const Collider& a, const Collider& plane, HitInfo* hit) {
            const Float3& n = plane.subPosition;
            float d = (a.position.y * n.y + a.position.x * n.x + a.position.z * n.z) - plane.floatA;
            const float d2 = (a.subPosition.y * n.y + a.subPosition.x * n.x + a.subPosition.z * n.z) - plane.floatA;
            Float3 point = a.position;
            float radius = a.floatA;
            if (d2 < d) {
                point = a.subPosition;
                radius = a.floatB;
                d = d2;
            }
            if (!(d <= radius)) return false;
            hit->normal = n;
            hit->position = point;
            hit->distance = radius - d;
            return true;
        }

        // ProcessColliderToCollider 的精确测试部分（前置判断已通过）
        bool NarrowPhase(const Collider& from, const Collider& to, HitInfo* hit) {
            if (from.type == 0) {
                if (to.type == 0) return SphereSphere(from, to, hit);
                if (to.type == 1 || to.type == 2) return SphereCapsule(from, to, hit, false);
                if (to.type == 3) return SpherePlane(from, to, hit);
                return false;
            }
            if (from.type != 2) return false;
            if (to.type == 0) return SphereCapsule(to, from, hit, true);
            if (to.type == 1 || to.type == 2) return CapsuleCapsule(from, to, hit);
            if (to.type == 3) return CapsulePlane(from, to, hit);
            return false;
        }

        // ActorSwingCollisionUtility.ProcessColliderToCollider：先清零 hit，再依次判断类型、碰撞掩码、快速球（包围球）、
        // 组合是否支持，全部通过才做精确的几何测试。整个函数移植为 C++（运算顺序按反编译，与游戏逐位相同）。
        bool Collide(Collider* from, Collider* to, bool seated, HitInfo* hit) {
            *hit = HitInfo{};
            bool pass = from->type != 4 && to->type != 4;
            if (pass) {
                auto a = static_cast<std::uint32_t>(from->collisionMask);
                auto b = static_cast<std::uint32_t>(to->collisionMask);
                if (seated) {
                    a &= ~static_cast<std::uint32_t>(from->seatDisableMask);
                    b &= ~static_cast<std::uint32_t>(to->seatDisableMask);
                }
                pass = (a & b) != 0;
            }
            if (pass && to->type != 3) {
                // CheckFastCollision（平面不做）
                const float dx = from->fastHitPosition.x - to->fastHitPosition.x;
                const float dy = from->fastHitPosition.y - to->fastHitPosition.y;
                const float dz = from->fastHitPosition.z - to->fastHitPosition.z;
                const float r = from->fastHitRadius + to->fastHitRadius;
                pass = dx * dx + dy * dy + dz * dz <= r * r;
            }
            // 支持的组合：from 为球或线段，to 为球、胶囊、线段、平面
            if (pass) pass = (from->type == 0 || from->type == 2) && to->type <= 3;
            if (!pass) return false;
            ++tlsCount.narrow;
            return NarrowPhase(*from, *to, hit);
        }

        // ActorSwingColliderUtility.UpdateCollider：按骨骼变换更新碰撞体的位置和快速球
        //   球：position = 骨骼位置 + rotation × 偏移 A；胶囊：两端各自偏移 A、B；
        //   线段：两端取传入的两点，偏移量 A.x / A.y（按 scale 缩放）为两端向内收的距离；平面不动。
        void UpdateColliderPort(Collider& c, Float3 position, Float3 subPosition, const Quat& q) {
            const std::uint8_t type = c.type;
            if (type == 0) {
                const Float3 a = c.float3A;
                float ty = q.z * a.x - q.x * a.z;
                float tz = q.x * a.y - q.y * a.x;
                float tx = q.y * a.z - q.z * a.y;
                ty = ty + ty;
                tz = tz + tz;
                tx = tx + tx;
                c.position.x = (tz * q.y - ty * q.z) + tx * q.w + a.x + position.x;
                c.position.y = (tx * q.z - tz * q.x) + ty * q.w + a.y + position.y;
                c.position.z = (ty * q.x - tx * q.y) + tz * q.w + a.z + position.z;
            }
            else if (type == 1) {
                const Float3 a = c.float3A;
                float ty = q.z * a.x - q.x * a.z;
                float tz = q.x * a.y - q.y * a.x;
                float tx = q.y * a.z - q.z * a.y;
                ty = ty + ty;
                tz = tz + tz;
                tx = tx + tx;
                c.position.x = position.x + (q.y * tz - q.z * ty) + a.x + q.w * tx;
                c.position.y = position.y + (q.z * tx - q.x * tz) + a.y + q.w * ty;
                c.position.z = position.z + (q.x * ty - q.y * tx) + a.z + q.w * tz;
                const Float3 b = c.float3B;
                float uz = b.y * q.x - b.x * q.y;
                float ux = b.z * q.y - b.y * q.z;
                float uy = b.x * q.z - b.z * q.x;
                uz = uz + uz;
                ux = ux + ux;
                uy = uy + uy;
                c.subPosition.x = (uz * q.y - uy * q.z) + ux * q.w + b.x + position.x;
                c.subPosition.y = (ux * q.z - uz * q.x) + uy * q.w + b.y + position.y;
                c.subPosition.z = (uy * q.x - ux * q.y) + uz * q.w + b.z + position.z;
            }
            else if (type == 2) {
                if (0.0f < c.float3A.x || 0.0f < c.float3A.y) {
                    const float dx = subPosition.x - position.x;
                    const float dz = subPosition.z - position.z;
                    const float dy = subPosition.y - position.y;
                    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (0.01f < len) {
                        float ra = c.float3A.x;
                        if (std::isnan(ra) || ra < 0.0f) ra = 0.0f;
                        ra = ra * c.scale;
                        float rb = c.float3A.y;
                        if (std::isnan(rb) || rb < 0.0f) rb = 0.0f;
                        rb = rb * c.scale;
                        if (len < rb + ra) {
                            const float over = (rb + ra) - len;
                            const float ra2 = ra - (over * ra) / (rb + ra);
                            ra = 0.0f;
                            if (0.0f <= ra2) ra = ra2;
                            const float rb2 = rb - (over * rb) / (rb + ra2);  // 原版这里用的是夹紧前的 ra2
                            rb = 0.0f;
                            if (0.0f <= rb2) rb = rb2;
                        }
                        position.x = position.x + (dx / len) * ra;
                        position.y = position.y + (dy / len) * ra;
                        position.z = position.z + (dz / len) * ra;
                        subPosition.x = subPosition.x - (dx / len) * rb;
                        subPosition.y = subPosition.y - (dy / len) * rb;
                        subPosition.z = subPosition.z - (dz / len) * rb;
                    }
                }
                c.position = position;
                c.subPosition = subPosition;
            }

            if (type == 1 || type == 2) {
                const float dx = c.position.x - c.subPosition.x;
                const float dy = c.position.y - c.subPosition.y;
                const float dz = c.position.z - c.subPosition.z;
                c.fastHitPosition.x = c.subPosition.x + dx * 0.5f;
                c.fastHitPosition.y = c.subPosition.y + dy * 0.5f;
                c.fastHitPosition.z = dz * 0.5f + c.subPosition.z;
                const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
                float r = c.floatB;
                if (std::isnan(r) || r < c.floatA) r = c.floatA;
                c.fastHitRadius = (r + r + len) * 0.5f * 1.1f;
            }
            else if (type == 0 || type == 3) {
                c.fastHitPosition = c.position;
                c.fastHitRadius = c.floatA * 1.1f;
            }
        }

        // ---------------------------------------------------------------- 扫掠预判
        // 穿透检测（Refine 的未命中分支）要求：上一步相对位置 P0 到本步位置 P1 的扫掠线段进入碰撞体的半径范围。
        // 由三角不等式：|P1 − P0| ≤ |Δfrom| + max(轴端点位移) + |轴方向变化| × 上一步到轴线的距离（且不超过瞬移阈值），
        // 轴线在 mid 的半轴长范围内，所以 |P1 − mid| > 半轴长 + 半径之和 + 扫掠长度上限 时不可能穿透，直接跳过。
        // 半径取绝对值，保证任何输入下都只会多测、不会漏测。
        constexpr float kMaxSweep = 0.5f;  // sqrt(kTeleportSq)：扫掠长度超过它时 Refine 视为瞬移，不做穿透检测

        // previous 为上一步的身体碰撞体（没有时不做穿透预判）
        void ComputeBounds(Context& ctx, const UnsafeListHead* statics, const std::vector<Collider>* previous) {
            const int n = statics && statics->ptr ? statics->length : 0;
            ctx.boundsReady = true;
            ctx.boundsSource = statics ? statics->ptr : nullptr;
            ctx.boundsCount = n;
            ctx.bounds.assign(n > 0 ? static_cast<std::size_t>(n) : 0, StaticBound{});
            ctx.sweepReady = previous && static_cast<int>(previous->size()) == n;
            const auto count = static_cast<std::size_t>(n > 0 ? n : 0);
            for (int i = 0; i < n; ++i) {
                const Collider& cur = *reinterpret_cast<const Collider*>(statics->ptr + static_cast<std::size_t>(i) * L.staticSize);
                StaticBound& s = ctx.bounds[i];
                s.hit = cur.fastHitPosition;
                s.hitRadius = cur.fastHitRadius;
                s.mask = static_cast<std::uint32_t>(cur.collisionMask);
                s.seatMask = static_cast<std::uint32_t>(cur.seatDisableMask);
                s.forced = cur.type == 3;
                if (!ctx.sweepReady) continue;
                const Collider& prev = (*previous)[i];
                if (!IsRound(cur) || cur.type != prev.type) continue;
                const bool sphere = cur.type == 0;
                const Float3 a0 = cur.position, a1 = sphere ? cur.position : cur.subPosition;
                const Float3 p0 = prev.position, p1 = sphere ? prev.position : prev.subPosition;
                const float rMax = sphere ? std::fabs(cur.floatA) : (std::max)(std::fabs(cur.floatA), std::fabs(cur.floatB));
                s.center = cur.fastHitPosition;
                s.reach = (std::max)(Length(a0 - s.center), Length(a1 - s.center)) + rMax;
                s.prevCenter = prev.fastHitPosition;
                s.prevSpan = (std::max)(Length(p0 - s.prevCenter), Length(p1 - s.prevCenter));
                s.move = (std::max)(Length(a0 - p0), Length(a1 - p1));
                s.turn = 0.0f;
                if (!sphere) {
                    const Float3 dc = a1 - a0, dp = p1 - p0;
                    const float lc = LengthSq(dc), lp = LengthSq(dp);
                    if (lc >= 1e-12f && lp >= 1e-12f) s.turn = Length(dc * (1.0f / std::sqrt(lc)) - dp * (1.0f / std::sqrt(lp)));
                }
                // 上一步到轴线的距离 ≤ |prevFrom − prevCenter| + prevSpan ≤ |Δfrom| + D + |Δcenter| + prevSpan（D = 本步到 center 的距离），
                // 代入 D ≤ reach + |r| + |Δfrom| + move + turn·(上一步到轴线的距离) 解出 D 的上限
                s.a = s.reach + s.move + s.turn * (Length(s.center - s.prevCenter) + s.prevSpan);
                s.b = 1.0f + s.turn;
                s.c = s.turn < 0.999f ? 1.0f / (1.0f - s.turn) : 0.0f;  // 0 表示只用 cap
                s.cap = s.reach + kMaxSweep;
                s.usable = IsFinite(s.center) && IsFinite(s.prevCenter) && std::isfinite(s.reach) && std::isfinite(s.prevSpan) &&
                           std::isfinite(s.move) && std::isfinite(s.turn) && std::isfinite(s.a);
                s.sweep = s.usable ? 1 : 2;
            }
            constexpr float kInf = std::numeric_limits<float>::infinity();
            const float kNaN = std::numeric_limits<float>::quiet_NaN();
            const std::size_t padded = (count + 3) & ~static_cast<std::size_t>(3);
            auto& v = ctx.soa;
            // 补齐项：快速球中心为 NaN（快速球判断不成立）、掩码为 0（不做穿透检测）
            v.hx.assign(padded, kNaN); v.hy.assign(padded, kNaN); v.hz.assign(padded, kNaN); v.hr.assign(padded, 0.0f);
            v.a.assign(padded, kInf); v.b.assign(padded, 0.0f); v.c.assign(padded, 1.0f); v.cap.assign(padded, kInf);
            v.sweepMask.assign(padded, 0u); v.sweepMaskSeated.assign(padded, 0u); v.forced.assign(padded, 0u);
            v.mask.assign(padded, 0u); v.maskSeated.assign(padded, 0u);
            for (std::size_t i = 0; i < count; ++i) {
                const StaticBound& s = ctx.bounds[i];
                const bool none = reinterpret_cast<const Collider*>(statics->ptr + i * L.staticSize)->type == 4;
                v.mask[i] = none ? 0u : s.mask;
                v.maskSeated[i] = none ? 0u : (s.mask & ~s.seatMask);
                v.hx[i] = s.hit.x;
                v.hy[i] = s.hit.y;
                v.hz[i] = s.hit.z;
                v.hr[i] = s.hitRadius;
                v.sweepMask[i] = s.sweep ? s.mask : 0u;
                v.sweepMaskSeated[i] = s.sweep ? (s.mask & ~s.seatMask) : 0u;
                v.forced[i] = s.forced ? ~0u : 0u;
                const bool formula = s.sweep == 1 && s.c > 0.0f;
                v.a[i] = formula ? s.a : kInf;
                v.b[i] = formula ? s.b : 0.0f;
                v.c[i] = formula ? s.c : 1.0f;
                v.cap[i] = s.sweep == 1 ? s.cap : kInf;
            }
        }

        // 精确一些的判断（Refine 内使用，需要开方）
        bool SweepMayReach(const Collider& from, const Collider& prevFrom, const StaticBound& s) {
            if (!s.usable) return true;
            float sweep = Length(from.position - prevFrom.position) + s.move;
            if (s.turn > 0.0f) sweep += s.turn * (Length(prevFrom.position - s.prevCenter) + s.prevSpan);
            if (!(sweep < kMaxSweep)) sweep = kMaxSweep;
            const float limit = (s.reach + std::fabs(from.floatA) + sweep) * 1.001f + 1e-4f;
            return !(LengthSq(from.position - s.center) > limit * limit);
        }

        // 准备本步身体碰撞体的筛选信息（每步一次；statics 列表变了就重建）
        void PrepareStatics(Context& ctx, const UnsafeListHead* statics) {
            const int n = statics && statics->ptr ? statics->length : 0;
            if (ctx.active && ctx.boundsReady && ctx.boundsSource == (statics ? statics->ptr : nullptr) && ctx.boundsCount == n) return;
            const Memory* m = ctx.active && ctx.mode == Mode::Enhanced ? ctx.memory : nullptr;
            const bool previous = m && m->staticsValid && static_cast<int>(m->statics.size()) == n;
            ComputeBounds(ctx, statics, previous ? &m->statics : nullptr);
        }

        // from 需要逐个处理的身体碰撞体下标（从 first 开始，升序）写入 ctx.candidates：
        //   - 快速球相交：精确测试可能判为命中（与 CheckFastCollision 同一算式，再放宽一点，边界上的组合交给精确测试判断）；
        //   - 或可能需要穿透检测：本骨骼可做 Refine（球形末端且有上一步记录）、碰撞掩码相交、离碰撞体不超过扫掠距离上限。
        // 两者都不可能的组合跳过，结果与逐个测试相同。平面总是要测（游戏不对平面做快速球判断）。
        // 有上一步记录（prevFrom 不为空）时才可能做 Refine。
        void BuildCandidates(Context& ctx, const Collider& from, const Collider* prevFrom, bool seated, int first) {
            auto& out = ctx.candidates;
            out.clear();
            const int n = ctx.boundsCount;
            const bool sweepBone = prevFrom && ctx.sweepReady && from.type == 0 && prevFrom->type == 0;
            std::uint32_t fromMask = static_cast<std::uint32_t>(from.collisionMask);
            if (seated) fromMask &= ~static_cast<std::uint32_t>(from.seatDisableMask);
            const float fromMove = sweepBone ? Length(from.position - prevFrom->position) : 0.0f;
            // 写成无分支的循环（扫掠距离上限 = min((a + |r| + move·b)·c, cap + |r|)，NaN 时视为够得到）
            const auto& v = ctx.soa;
            const float fx = from.fastHitPosition.x, fy = from.fastHitPosition.y, fz = from.fastHitPosition.z, fr = from.fastHitRadius;
            const float px = from.position.x, py = from.position.y, pz = from.position.z;
            const float radius = std::fabs(from.floatA);
            const std::uint32_t boneMask = sweepBone ? fromMask : 0u;  // 不做 Refine 时按掩码不相交处理
            const std::uint32_t* toMask = seated ? v.sweepMaskSeated.data() : v.sweepMask.data();
            // 掩码不相交（或任一方类型为 4）的组合必然未命中，三类入选条件都要先满足它
            const std::uint32_t anyMask = from.type == 4 ? 0u : fromMask;
            const std::uint32_t* allMask = seated ? v.maskSeated.data() : v.mask.data();
            // 快速球：d² ≤ (fr + hr)² × 1.0001 + 1e-9（与 CheckFastCollision 同一算式，再放宽一点）
            // 扫掠：掩码相交且 !(|p − h|² > limit²)，limit = min((a + |r| + move·b)·c, cap + |r|) × 1.001 + 1e-4（NaN 时视为够得到）
            auto& selected = ctx.selected;
            selected.assign((v.hx.size() + 63) / 64, 0);
            const int begin = first & ~3;
#if defined(_M_X64) || defined(__x86_64__)
            const __m128 vfx = _mm_set1_ps(fx), vfy = _mm_set1_ps(fy), vfz = _mm_set1_ps(fz), vfr = _mm_set1_ps(fr);
            const __m128 vpx = _mm_set1_ps(px), vpy = _mm_set1_ps(py), vpz = _mm_set1_ps(pz);
            const __m128 vradius = _mm_set1_ps(radius), vmove = _mm_set1_ps(fromMove);
            const __m128 widen = _mm_set1_ps(1.0001f), tiny = _mm_set1_ps(1e-9f), grow = _mm_set1_ps(1.001f), pad = _mm_set1_ps(1e-4f);
            const __m128i vmask = _mm_set1_epi32(static_cast<int>(boneMask)), zero = _mm_setzero_si128();
            const __m128i vany = _mm_set1_epi32(static_cast<int>(anyMask));
            for (int i = begin; i < n; i += 4) {
                const __m128 hx = _mm_loadu_ps(v.hx.data() + i), hy = _mm_loadu_ps(v.hy.data() + i), hz = _mm_loadu_ps(v.hz.data() + i);
                const __m128 dx = _mm_sub_ps(vfx, hx), dy = _mm_sub_ps(vfy, hy), dz = _mm_sub_ps(vfz, hz);
                const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
                const __m128 r = _mm_add_ps(vfr, _mm_loadu_ps(v.hr.data() + i));
                const __m128 fast = _mm_cmple_ps(d2, _mm_add_ps(_mm_mul_ps(_mm_mul_ps(r, r), widen), tiny));
                const __m128 sx = _mm_sub_ps(vpx, hx), sy = _mm_sub_ps(vpy, hy), sz = _mm_sub_ps(vpz, hz);
                const __m128 s2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sx, sx), _mm_mul_ps(sy, sy)), _mm_mul_ps(sz, sz));
                const __m128 formula = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_loadu_ps(v.a.data() + i), vradius),
                                                             _mm_mul_ps(vmove, _mm_loadu_ps(v.b.data() + i))),
                                                  _mm_loadu_ps(v.c.data() + i));
                const __m128 capped = _mm_add_ps(_mm_loadu_ps(v.cap.data() + i), vradius);
                __m128 limit = _mm_min_ps(formula, capped);  // formula 为 NaN 时取 capped
                limit = _mm_add_ps(_mm_mul_ps(limit, grow), pad);
                const __m128 reach = _mm_cmpngt_ps(s2, _mm_mul_ps(limit, limit));
                const __m128i masked = _mm_and_si128(vmask, _mm_loadu_si128(reinterpret_cast<const __m128i*>(toMask + i)));
                const __m128 maskOn = _mm_castsi128_ps(_mm_xor_si128(_mm_cmpeq_epi32(masked, zero), _mm_set1_epi32(-1)));
                const __m128 forced = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v.forced.data() + i)));
                const __m128i overlap = _mm_and_si128(vany, _mm_loadu_si128(reinterpret_cast<const __m128i*>(allMask + i)));
                const __m128 overlapOn = _mm_castsi128_ps(_mm_xor_si128(_mm_cmpeq_epi32(overlap, zero), _mm_set1_epi32(-1)));
                const int bits = _mm_movemask_ps(_mm_and_ps(overlapOn, _mm_or_ps(_mm_or_ps(forced, fast), _mm_and_ps(maskOn, reach))));
                selected[static_cast<std::size_t>(i) >> 6] |= static_cast<std::uint64_t>(bits) << (i & 63);
            }
#else
            for (int i = begin; i < n; ++i) {
                const float dx = fx - v.hx[i], dy = fy - v.hy[i], dz = fz - v.hz[i];
                const float r = fr + v.hr[i];
                const bool fast = dx * dx + dy * dy + dz * dz <= r * r * 1.0001f + 1e-9f;
                const float sx = px - v.hx[i], sy = py - v.hy[i], sz = pz - v.hz[i];
                const float formula = (v.a[i] + radius + fromMove * v.b[i]) * v.c[i];
                const float capped = v.cap[i] + radius;
                const float limit = (formula < capped ? formula : capped) * 1.001f + 1e-4f;
                const bool reach = !(sx * sx + sy * sy + sz * sz > limit * limit);
                if ((anyMask & allMask[i]) != 0 && (v.forced[i] != 0 || fast || ((boneMask & toMask[i]) != 0 && reach))) {
                    selected[static_cast<std::size_t>(i) >> 6] |= std::uint64_t{ 1 } << (i & 63);
                }
            }
#endif
            for (std::size_t w = 0; w < selected.size(); ++w) {
                std::uint64_t word = selected[w];
                const int base = static_cast<int>(w * 64);
                if (first > base) word = first - base >= 64 ? 0 : word & (~std::uint64_t{ 0 } << (first - base));
                while (word) {
                    const int i = base + std::countr_zero(word);
                    if (i >= n) break;
                    out.push_back(i);
                    word &= word - 1;
                }
            }
            tlsCount.tests += static_cast<std::uint64_t>(n > first ? n - first : 0);
        }


        // 用上一步的相对位置修正命中结果：
        //   - 命中但法线与上一步所在侧相反：说明这一步越过了碰撞体中线，按原逻辑会被推到另一侧（翻面），改为推回原侧
        //   - 没命中但已在另一侧，且这一步的相对运动轨迹扫过碰撞体：一步穿透了，同样推回原侧
        bool Refine(const Collider& from, const Collider& prevFrom, const Collider& to, const Collider& prevTo,
                    const StaticBound* bound, bool seated, bool hit, HitInfo& info) {
            if (from.type != prevFrom.type || to.type != prevTo.type) return hit;
            if (!IsRound(to) || (from.type != 0 && from.type != 2)) return hit;
            if (!hit) {
                // 扫掠检测只做球形末端；先做这些廉价判断，免得白算上一步的方向
                if (from.type != 0 || !MasksOverlap(from, to, seated)) return false;
                if (bound && !SweepMayReach(from, prevFrom, *bound)) return false;
                ++tlsCount.sweeps;
            }

            const Float3 sidePrev = SideVector(prevFrom, prevTo);
            const float sideLenSq = LengthSq(sidePrev);
            if (!(sideLenSq > kMinSide * kMinSide)) return hit;
            const Float3 normalPrev = MapDirection(sidePrev * (1.0f / std::sqrt(sideLenSq)), prevTo, to);

            if (hit) {
                if (Dot(info.normal, normalPrev) < 0.0f) {
                    info.normal = normalPrev;
                    ++tlsCount.flips;
                }
                return true;
            }

            float tCur;
            const Float3 closestCur = ClosestOnCollider(to, from.position, tCur);
            if (Dot(from.position - closestCur, normalPrev) >= 0.0f) return false;

            float tPrev;
            const Float3 closestPrev = ClosestOnCollider(prevTo, prevFrom.position, tPrev);
            const Float3 prevRelative = PointOnCollider(to, tPrev) + MapDirection(prevFrom.position - closestPrev, prevTo, to);
            if (LengthSq(from.position - prevRelative) > kTeleportSq) return false;

            Float3 onSweep{}, onAxis{};
            float tAxis = 0.0f;
            if (to.type == 0) {
                onAxis = to.position;
                onSweep = ClosestOnSegment(prevRelative, from.position, to.position, tAxis);
                tAxis = 0.0f;
            }
            else {
                ClosestSegmentSegment(prevRelative, from.position, to.position, to.subPosition, onSweep, onAxis, tAxis);
            }
            const float radius = RadiusAt(to, tAxis) + from.floatA;
            if (LengthSq(onSweep - onAxis) > radius * radius) return false;

            info.normal = normalPrev;
            info.position = closestCur;
            info.distance = RadiusAt(to, tCur) + from.floatA;
            ++tlsCount.tunnels;
            return true;
        }

        // 软接触：给碰撞判定留出余量。penetration 为按原版推出时沿法线要移动的距离，返回实际移动的距离。
        //   - 余量 = softness * kMaxSinkRatio * 半径之和，余量内的穿透保留一部分，每步只修正一部分（像压在有弹性的表面上）
        //   - 超出余量的部分一次推回
        //   - 同一步的后续轮次只处理超出余量的部分，避免多轮叠加把软接触又变成硬接触
        float SoftCorrection(float penetration, float radiusSum, float softness, bool firstPass) {
            const float margin = softness * kMaxSinkRatio * radiusSum;
            const float beyond = penetration - margin;
            if (!firstPass) return beyond > 0.0f ? beyond : 0.0f;
            const float rate = 1.0f - kSoftRateRange * softness;  // 每步（1/60 秒）修正的比例
            const float fraction = tls.fraction;
            const float perStep = fraction == 1.0f ? rate : 1.0f - PowCached(1.0f - rate, fraction);
            const float gradual = perStep * penetration;
            return gradual > beyond ? gradual : beyond;
        }

        // ---------------------------------------------------------------- 碰撞处理（复刻 + 改进）
        struct Previous {
            const Collider* from = nullptr;
            const std::vector<Collider>* statics = nullptr;
        };

        void WriteCollision(std::uint8_t* collision, Float3 normal, Float3 position, std::uint8_t count) {
            std::memcpy(collision, &normal, sizeof(Float3));
            std::memcpy(collision + 0x0C, &position, sizeof(Float3));
            const std::uint32_t countWord = count;  // 原版按 4 字节写，高 3 字节为 0
            std::memcpy(collision + 0x18, &countWord, 4);
        }

        // ActorSwingCollisionUtility.CheckDynamicCollision
        int ResolveDynamic(UnsafeListHead* statics, std::uint8_t* child, bool seated, AffineTx* selfTx, AffineTx* childTx,
                           bool enhanced, float softness, const Previous& prev, Float3* normalSum) {
            Collider col = At<Collider>(child, L.dynCollider);
            const float length = At<float>(child, L.dynBoneLength);
            Context& ctx = tls;
            PrepareStatics(ctx, statics);
            const bool refine = enhanced && prev.from && prev.statics && ctx.sweepReady;
            const Collider* prevFrom = refine ? prev.from : nullptr;
            Float3 lastNormal{}, lastPosition{};
            std::uint8_t count = 0;
            int total = 0;

            for (int pass = 0; pass < (enhanced ? kMaxPasses : 1); ++pass) {
                bool any = false;
                // 只逐个处理可能命中或可能穿透的身体碰撞体（按原顺序）；碰撞体移动后剩下的重新筛选
                BuildCandidates(ctx, col, prevFrom, seated, 0);
                std::size_t k = 0;
                while (k < ctx.candidates.size()) {
                    const int i = ctx.candidates[k++];
                    Collider* to = StaticCollider(statics, i);
                    HitInfo hit{};
                    bool isHit = Collide(&col, to, seated, &hit);
                    if (refine) isHit = Refine(col, *prev.from, *to, (*prev.statics)[i], &ctx.bounds[i], seated, isHit, hit);
                    if (!isHit) continue;

                    const Float3 full = hit.position + hit.normal * hit.distance;
                    if (enhanced && softness > 0.0f) {
                        const Float3 now = childTx->t;
                        const float penetration = Dot(full - now, hit.normal);
                        if (penetration > 0.0f) {
                            const float moved = SoftCorrection(penetration, hit.distance, softness, pass == 0);
                            if (moved <= 1e-6f) {
                                // 余量内的接触：不移动，但仍算作接触（去除朝内速度、重力判断支撑用）
                                if (normalSum && pass == 0) *normalSum = *normalSum + hit.normal;
                                if (pass == 0) {
                                    lastNormal = hit.normal;
                                    lastPosition = childTx->t;
                                    ++count;
                                }
                                continue;
                            }
                            childTx->t = moved < penetration ? now + hit.normal * moved : full;
                        }
                        else {
                            childTx->t = full;
                        }
                    }
                    else {
                        childTx->t = full;
                    }
                    childTx->t = UpdateSpringPosition(selfTx->t, childTx->t, length);
                    UpdateColliderPort(col, childTx->t, selfTx->t, selfTx->r);
                    BuildCandidates(ctx, col, prevFrom, seated, i + 1);
                    k = 0;

                    lastNormal = hit.normal;
                    lastPosition = childTx->t;
                    ++count;
                    ++total;
                    any = true;
                    if (normalSum) *normalSum = *normalSum + hit.normal;
                    if (pass > 0) ++tlsCount.extraHits;
                }
                if (!any) break;
            }

            WriteCollision(child + L.dynCollision, lastNormal, lastPosition, count);
            At<Collider>(child, L.dynCollider) = col;
            return total;
        }

        // ActorSwingCollisionUtility.CheckChainCollision：裙摆横向连线碰到后，把两端沿垂直于连线的方向平移，
        // 再各自按骨骼长度拉回父骨骼
        int ResolveChain(UnsafeListHead* statics, std::uint8_t* chain, AffineTx* selfTx, AffineTx* subTx,
                         std::uint8_t* head, std::uint8_t* bone, std::uint8_t* subBone, std::uint8_t* manage,
                         const AffineTx* hips, bool seated, bool isCmmn, float invScale,
                         bool enhanced, float softness, const Previous& prev, Float3* normalSum) {
            Collider col = At<Collider>(chain, L.chainCollider);
            Context& ctx = tls;
            PrepareStatics(ctx, statics);
            const bool refine = enhanced && prev.from && prev.statics && ctx.sweepReady;
            const Collider* prevFrom = refine ? prev.from : nullptr;
            Float3 lastNormal{}, lastPosition{};
            std::uint8_t count = 0;
            int total = 0;

            for (int pass = 0; pass < (enhanced ? kMaxPasses : 1); ++pass) {
                bool any = false;
                // 只逐个处理可能命中或可能穿透的身体碰撞体（按原顺序）；碰撞体移动后剩下的重新筛选
                BuildCandidates(ctx, col, prevFrom, seated, 0);
                std::size_t k = 0;
                while (k < ctx.candidates.size()) {
                    const int i = ctx.candidates[k++];
                    Collider* to = StaticCollider(statics, i);
                    HitInfo hit{};
                    bool isHit = Collide(&col, to, seated, &hit);
                    if (refine) isHit = Refine(col, *prev.from, *to, (*prev.statics)[i], &ctx.bounds[i], seated, isHit, hit);
                    if (!isHit || !head || !bone || !subBone) continue;
                    const int parentIndexA = At<std::int32_t>(bone, L.dynParentIndex);
                    const int parentIndexB = At<std::int32_t>(subBone, L.dynParentIndex);
                    if (parentIndexA < 0 || parentIndexB < 0) continue;
                    std::uint8_t* parentA = head + static_cast<std::size_t>(parentIndexA) * L.dynamicSize;
                    std::uint8_t* parentB = head + static_cast<std::size_t>(parentIndexB) * L.dynamicSize;

                    // 以下运算顺序与原版一致
                    const Float3 self = selfTx->t;
                    const Float3 sub = subTx->t;
                    const float vx = sub.x - self.x;
                    const float vy = sub.y - self.y;
                    const float vz = sub.z - self.z;
                    const float inv = 1.0f / std::sqrt(vx * vx + vy * vy + vz * vz);
                    const float dirX = inv * vx;
                    const float dirY = inv * vy;
                    const float dirZ = inv * vz;
                    const float tx = hit.normal.x * hit.distance + hit.position.x;
                    const float ty = hit.normal.y * hit.distance + hit.position.y;
                    const float tz = hit.normal.z * hit.distance + hit.position.z;
                    const float along = (ty - self.y) * dirY + (tx - self.x) * dirX + (tz - self.z) * dirZ;
                    float dx = tx - (dirX * along + self.x);
                    float dy = ty - (dirY * along + self.y);
                    float dz = tz - (self.z + dirZ * along);
                    if (enhanced && softness > 0.0f) {
                        // 软接触：按沿法线的推出量缩放整段平移
                        const float penetration = dx * hit.normal.x + dy * hit.normal.y + dz * hit.normal.z;
                        if (penetration > 0.0f) {
                            const float moved = SoftCorrection(penetration, hit.distance, softness, pass == 0);
                            if (moved <= 1e-6f) {
                                if (normalSum && pass == 0) *normalSum = *normalSum + hit.normal;
                                continue;
                            }
                            if (moved < penetration) {
                                const float scale = moved / penetration;
                                dx *= scale;
                                dy *= scale;
                                dz *= scale;
                            }
                        }
                    }
                    Float3 newSelf{ dx + self.x, dy + self.y, dz + self.z };
                    Float3 newSub{ sub.x + dx, sub.y + dy, sub.z + dz };

                    const float manageRootWeight = At<float>(manage, L.manageRootWeight);
                    const float ka = 1.0f - At<float>(parentA, L.dynRootWeight) * manageRootWeight;
                    const float kb = 1.0f - At<float>(parentB, L.dynRootWeight) * manageRootWeight;
                    Float3 offsetA{ ka * hips->t.x, ka * hips->t.y, ka * hips->t.z };
                    Float3 offsetB{ kb * hips->t.x, kb * hips->t.y, kb * hips->t.z };
                    if (isCmmn) {
                        offsetA = offsetA * invScale;
                        offsetB = offsetB * invScale;
                    }
                    Float3 originA = At<AffineTx>(parentA, L.dynSelfTx).t + offsetA;
                    Float3 originB = At<AffineTx>(parentB, L.dynSelfTx).t + offsetB;
                    const Float3 springA = UpdateSpringPosition(originA, newSelf, At<float>(bone, L.dynBoneLength));
                    const Float3 springB = UpdateSpringPosition(originB, newSub, At<float>(subBone, L.dynBoneLength));
                    UpdateColliderPort(col, springA, springB, selfTx->r);
                    BuildCandidates(ctx, col, prevFrom, seated, i + 1);
                    k = 0;

                    lastNormal = hit.normal;
                    lastPosition = col.fastHitPosition;
                    ++count;
                    ++total;
                    selfTx->t = springA;
                    subTx->t = springB;
                    any = true;
                    if (normalSum) *normalSum = *normalSum + hit.normal;
                    if (pass > 0) ++tlsCount.extraHits;
                }
                if (!any) break;
            }

            WriteCollision(chain + L.chainCollision, lastNormal, lastPosition, count);
            At<Collider>(chain, L.chainCollider) = col;
            return total;
        }

        float Softness() {
            return kSoftness;
        }

        Previous PreviousFor(const Context& ctx, const std::vector<Collider>& list, const std::vector<std::uint8_t>& valid,
                             int index, const Collider& current, const UnsafeListHead* statics) {
            Previous prev;
            const Memory* m = ctx.memory;
            if (!m || index < 0 || index >= static_cast<int>(list.size()) || !valid[index]) return prev;
            const int n = statics && statics->ptr ? statics->length : 0;
            if (!m->staticsValid || static_cast<int>(m->statics.size()) != n) return prev;
            if (LengthSq(list[index].position - current.position) > kTeleportSq) return prev;
            prev.from = &list[index];
            prev.statics = &m->statics;
            return prev;
        }

        // 贴身力度：接触后保留多少朝向碰撞体（身体）的速度。
        // 1 = 游戏原样：速度不变，头发贴着身体、移动时不容易飘（游戏刻意的调校，完全去掉后移动时会飘得过强）；
        // 0 = 完全去掉（非弹性接触）。末端骨骼的速度存在父骨骼的 childSpeed 里（每步位移量）。
        float BodyPull() {
            return kBodyPull;
        }

        void ProjectVelocity(const Context& ctx, int boneIndex, Float3 normalSum) {
            float keep = BodyPull();
            if (keep >= 1.0f) return;
            if (ctx.fraction != 1.0f && keep > 0.0f) keep = PowCached(keep, ctx.fraction);
            const float lenSq = LengthSq(normalSum);
            if (boneIndex < 0 || !(lenSq > 1e-12f)) return;
            // 衣物链：不做。它的速度是游戏模型那种“积存”：骨长、碰撞、角度限制都不改速度，站着不动时沿骨方向攒到 力 / 阻尼
            // （衣物的阻尼小，攒得很大），从没实现成位移。这里砍掉其中朝法线的一截，接触一换（相邻裙片的连线时碰时不碰）
            // 就是一次速度突变，形成 11–40 Hz 的小抖动（多层裙里层、荷叶层）
            if (ctx.pullExempt && boneIndex < ctx.dynCount && ctx.pullExempt[boneIndex]) return;
            const Float3 n = normalSum * (1.0f / std::sqrt(lenSq));
            std::uint8_t* bone = ctx.dynHead + static_cast<std::size_t>(boneIndex) * L.dynamicSize;
            const int parentIndex = At<std::int32_t>(bone, L.dynParentIndex);
            if (parentIndex < 0 || parentIndex >= ctx.dynCount) return;
            std::uint8_t* parent = ctx.dynHead + static_cast<std::size_t>(parentIndex) * L.dynamicSize;
            if (At<std::int32_t>(parent, L.dynChildIndex) != boneIndex) return;
            Float3& velocity = At<Float3>(parent, L.dynChildSpeed);
            const float inward = Dot(velocity, n);
            if (inward < 0.0f) {
                velocity = velocity - n * (inward * (1.0f - keep));
                ++tlsCount.velocity;
            }
        }

        float GravityStep() {
            return kGravity * kGravityPerStep;
        }

        // 骨骼在静止造型下的位置和朝向：链根取本帧动画给出的朝向（parentTx 在根骨骼上存的是物理计算前的动画变换），
        // 其余骨骼由父骨骼的静止造型乘以自身 localTx 推出（在父骨骼作为子骨骼处理时已算好）。
        bool RestOf(Context& ctx, int index, std::uint8_t* bone, RestFrame& out) {
            if (ctx.restStamp[index] == ctx.stamp) {
                out = ctx.rest[index];
                return true;
            }
            if (At<std::int32_t>(bone, L.dynParentIndex) >= 0) return false;
            out.position = At<AffineTx>(bone, L.dynSelfTx).t;  // 根关节位置（已做身高修正）
            out.rotation = At<AffineTx>(bone, L.dynParentTx).r;
            ctx.rest[index] = out;
            ctx.restStamp[index] = ctx.stamp;
            return true;
        }

        // 重力：游戏自带的 mass 只是每步一个固定位移，头发被抬高后主要靠“回到默认姿态”的弹簧慢慢回落，显得飘。
        // 这里在末端高于静止造型时，按真实重力加速度累积下落速度并让它落下（最多落回静止高度，不改变静止造型），
        // 然后恢复骨长、更新末端碰撞体。返回该骨骼的下落速度，碰撞后被托起时清零；不适用时返回 nullptr。
        float* ApplyGravity(Context& ctx, int index, std::uint8_t* child, const AffineTx* selfTx, AffineTx* childTx) {
            const float g = GravityStep();
            if (g <= 0.0f || !ctx.memory || index < 0 || index >= static_cast<int>(ctx.memory->gravity.size()) ||
                index >= static_cast<int>(ctx.rest.size())) {
                return nullptr;
            }
            const int parentIndex = At<std::int32_t>(child, L.dynParentIndex);
            if (parentIndex < 0 || parentIndex >= ctx.dynCount) return nullptr;
            std::uint8_t* parent = ctx.dynHead + static_cast<std::size_t>(parentIndex) * L.dynamicSize;
            if (At<std::int32_t>(parent, L.dynChildIndex) != index) return nullptr;
            RestFrame restParent{};
            if (!RestOf(ctx, parentIndex, parent, restParent)) return nullptr;

            const AffineTx& local = At<AffineTx>(child, L.dynLocalTx);
            const RestFrame rest{ restParent.position + Rotate(restParent.rotation, local.t), Mul(restParent.rotation, local.r) };
            ctx.rest[index] = rest;
            ctx.restStamp[index] = ctx.stamp;

            // Slide 型（肌肉 / 软体，输出位置）不受增强重力：重力的含义是被抬起的头发、布料落回，对肌肉位移没有意义；
            // 而且下面按骨长投影会把 Slide 末端拉到球面上，漂到静止位置上方后被一次性拉回（上臂、大腿周期性抖动，jump-analysis.md A）。
            // 静止造型照常记下，挂在它下面的骨骼仍能推出自己的静止造型。
            if (L.dynDynamicType && At<std::int32_t>(child, L.dynDynamicType) == 1) return nullptr;

            // 碰撞空间 = 物理空间 + 根运动抵消量，两者只差平移；用父关节位置求出这一平移
            const float offsetY = selfTx->t.y - At<AffineTx>(parent, L.dynSelfTx).t.y;
            float& velocity = ctx.memory->gravity[index];
            const float height = childTx->t.y - (rest.position.y + offsetY);  // 物理空间 y 轴朝上
            if (!(height > kGravityMinHeight)) {
                velocity = 0.0f;
                return &velocity;
            }

            // 支撑：上一步的碰撞结果存在骨骼的 collision 字段里（法线、命中次数）。
            // 搭在朝上的面上时，只保留沿着这个面向下的重力分量：平面上停住，斜面上顺坡滑，越陡越接近自由下落。
            Float3 direction{ 0.0f, -1.0f, 0.0f };
            float slope = 1.0f;
            const std::uint8_t* collision = child + L.dynCollision;
            if (collision[0x18] != 0) {
                Float3 normal;
                std::memcpy(&normal, collision, sizeof(normal));
                if (normal.y > 0.0f) {
                    // 重力 (0,-1,0) 去掉法线分量：down - n·dot(down, n) = down + n·n.y，长度 = sqrt(1 - n.y²)
                    const Float3 along{ normal.x * normal.y, normal.y * normal.y - 1.0f, normal.z * normal.y };
                    slope = std::sqrt(LengthSq(along));
                    if (slope < 1e-3f) {
                        velocity = 0.0f;
                        return &velocity;
                    }
                    direction = along * (1.0f / slope);
                }
            }

            // 接近静止高度时减弱（加速度和已有速度一起按比例衰减）
            const float fade = height < kGravityFadeHeight ? height / kGravityFadeHeight : 1.0f;
            // 速度单位是“米/每步（1/60 秒）”；小步长时按比例 fraction 累加和移动
            const float fraction = ctx.fraction;
            // pow(1, y) 恒为 1（C 标准），fade = 1（离静止高度较远）时不用算
            velocity = (velocity + g * slope * fraction) * (fraction == 1.0f || fade == 1.0f ? fade : PowCached(fade, fraction));
            if (velocity > kMaxGravitySpeed) velocity = kMaxGravitySpeed;
            // 沿 direction 移动，竖直方向最多落回静止高度
            float distance = velocity * fraction;
            const float drop = -direction.y * distance;
            if (drop > height) distance = height / -direction.y;
            const Float3 tip = childTx->t + direction * distance;
            childTx->t = UpdateSpringPosition(selfTx->t, tip, At<float>(child, L.dynBoneLength));
            UpdateColliderPort(At<Collider>(child, L.dynCollider), childTx->t, selfTx->t, selfTx->r);
            ++tlsCount.gravity;
            return &velocity;
        }

        // ---------------------------------------------------------------- 一次碰撞调用
        // 一根骨骼末端的碰撞：复刻或增强，并记下碰撞记忆
        void HandleDynamic(Context& ctx, UnsafeListHead* statics, std::uint8_t* child, bool seated, AffineTx* selfTx, AffineTx* childTx) {
            const int index = ctx.DynamicIndex(child);
            const bool enhanced = ctx.mode == Mode::Enhanced && index >= 0 && ctx.memory;
            const Previous prev = enhanced
                ? PreviousFor(ctx, ctx.memory->bones, ctx.memory->boneValid, index, At<Collider>(child, L.dynCollider), statics)
                : Previous{};
            float* gravity = enhanced ? ApplyGravity(ctx, index, child, selfTx, childTx) : nullptr;
            const Float3 beforeCollision = childTx->t;
            Float3 normalSum{};
            const int hits = ResolveDynamic(statics, child, seated, selfTx, childTx, enhanced, Softness(), prev, &normalSum);
            tlsCount.hits += static_cast<std::uint64_t>(hits);
            if (enhanced && hits) ProjectVelocity(ctx, index, normalSum);
            // 被碰撞体托起（碰撞把末端往上推）时，下落速度清零
            if (gravity && childTx->t.y - beforeCollision.y > 1e-5f) *gravity = 0.0f;
            if (index >= 0 && ctx.memory && index < static_cast<int>(ctx.memory->bones.size())) {
                ctx.memory->bones[index] = At<Collider>(child, L.dynCollider);
                ctx.memory->boneValid[index] = 1;
            }
        }

        // 一段环链连线的碰撞
        void HandleChain(Context& ctx, UnsafeListHead* statics, std::uint8_t* chain, AffineTx* selfTx, AffineTx* subTx,
                         std::uint8_t* head, std::uint8_t* bone, std::uint8_t* subBone, std::uint8_t* manage,
                         AffineTx* hips, bool seated, bool isCmmn, float invScale) {
            const int index = ctx.ChainIndex(chain);
            const bool enhanced = ctx.mode == Mode::Enhanced && index >= 0 && ctx.memory && head == ctx.dynHead;
            const Previous prev = enhanced
                ? PreviousFor(ctx, ctx.memory->chains, ctx.memory->chainValid, index, At<Collider>(chain, L.chainCollider), statics)
                : Previous{};
            Float3 normalSum{};
            const int hits = ResolveChain(statics, chain, selfTx, subTx, head, bone, subBone, manage, hips,
                                          seated, isCmmn, invScale, enhanced, Softness(), prev, &normalSum);
            tlsCount.hits += static_cast<std::uint64_t>(hits);
            if (enhanced && hits) {
                ProjectVelocity(ctx, ctx.DynamicIndex(bone), normalSum);
                ProjectVelocity(ctx, ctx.DynamicIndex(subBone), normalSum);
            }
            if (index >= 0 && ctx.memory && index < static_cast<int>(ctx.memory->chains.size())) {
                ctx.memory->chains[index] = At<Collider>(chain, L.chainCollider);
                ctx.memory->chainValid[index] = 1;
            }
        }

        // ---------------------------------------------------------------- 初始化辅助
        UnityResolve::Class* ActorClass(const char* name) {
            return Il2cppUtils::GetClass("ActorAnimation.Runtime.dll", "ActorAnimation", name);
        }

        // 值类型字段偏移（不含对象头），找不到返回 -1
        std::ptrdiff_t FieldOffset(UnityResolve::Class* klass, const char* name) {
            const auto field = klass ? klass->Get<UnityResolve::Field>(name) : nullptr;
            if (!field || field->offset < kObjectHeaderSize) return -1;
            return field->offset - kObjectHeaderSize;
        }

        std::size_t ValueSize(UnityResolve::Class* klass) {
            if (!klass) return 0;
            const auto size = UnityResolve::Invoke<std::int32_t, void*, void*>("il2cpp_class_value_size", klass->address, nullptr);
            return size > 0 ? static_cast<std::size_t>(size) : 0;
        }

        struct FieldCheck {
            const char* name;
            std::ptrdiff_t expected;
        };

        bool CheckFields(const char* className, std::initializer_list<FieldCheck> fields, std::size_t expectedSize) {
            const auto klass = ActorClass(className);
            bool ok = klass != nullptr;
            for (const auto& f : fields) {
                const auto actual = FieldOffset(klass, f.name);
                if (actual != f.expected) {
                    Log::InfoFmt("SwingCollision: %s.%s offset %td, expected %td", className, f.name, actual, f.expected);
                    ok = false;
                }
            }
            if (expectedSize && ValueSize(klass) != expectedSize) {
                Log::InfoFmt("SwingCollision: %s size 0x%zx, expected 0x%zx", className, ValueSize(klass), expectedSize);
                ok = false;
            }
            return ok;
        }

        bool Assign(std::size_t& out, std::ptrdiff_t value) {
            if (value < 0) return false;
            out = static_cast<std::size_t>(value);
            return true;
        }
    }

    void Memory::Clear() {
        bones.clear();
        boneValid.clear();
        gravity.clear();
        chains.clear();
        chainValid.clear();
        statics.clear();
        staticsValid = false;
    }

    bool Init() {
        if (initialized) return true;
        bool ok = true;

        const auto skeleton = ActorClass("ActorAnimationSwingJobSkeleton");
        const auto dynamic = ActorClass("ActorSwingJobDynamicBone");
        const auto chain = ActorClass("ActorSwingJobChainBone");
        const auto manage = ActorClass("ActorAnimationManagePropertyData");
        ok &= Assign(L.skeletonDynamicBones, FieldOffset(skeleton, "dynamicBones"));
        ok &= Assign(L.skeletonChainBones, FieldOffset(skeleton, "chainBones"));
        ok &= Assign(L.dynCollider, FieldOffset(dynamic, "collider"));
        ok &= Assign(L.dynCollision, FieldOffset(dynamic, "collision"));
        ok &= Assign(L.dynParentIndex, FieldOffset(dynamic, "parentIndex"));
        ok &= Assign(L.dynChildIndex, FieldOffset(dynamic, "childIndex"));
        ok &= Assign(L.dynBoneLength, FieldOffset(dynamic, "boneLength"));
        ok &= Assign(L.dynSelfTx, FieldOffset(dynamic, "selfTx"));
        ok &= Assign(L.dynLocalTx, FieldOffset(dynamic, "localTx"));
        ok &= Assign(L.dynParentTx, FieldOffset(dynamic, "parentTx"));
        ok &= Assign(L.dynChildSpeed, FieldOffset(dynamic, "childSpeed"));
        ok &= Assign(L.dynRootWeight, FieldOffset(dynamic, "rootWeight"));
        ok &= Assign(L.dynDynamicType, FieldOffset(dynamic, "dynamicType"));
        ok &= Assign(L.chainCollider, FieldOffset(chain, "collider"));
        ok &= Assign(L.chainCollision, FieldOffset(chain, "collision"));
        ok &= Assign(L.manageRootWeight, FieldOffset(manage, "rootWeight"));
        L.dynamicSize = ValueSize(dynamic);
        L.chainSize = ValueSize(chain);
        L.staticSize = ValueSize(ActorClass("ActorSwingJobStaticBone"));
        ok &= L.dynamicSize && L.chainSize && L.staticSize;

        // 直接按结构体访问的类型，布局必须与本文件一致
        ok &= CheckFields("ActorSwingJobCollider",
                          { { "type", 1 }, { "collisionMask", 4 }, { "seatDynamicCorrectionDisableCollisionMask", 8 },
                            { "fastHitPosition", 0x0C }, { "fastHitRadius", 0x18 }, { "float_A", 0x34 }, { "float_B", 0x38 },
                            { "position", 0x3C }, { "subPosition", 0x48 }, { "scale", 0x54 } },
                          sizeof(Collider));
        ok &= CheckFields("HitInfo", { { "normal", 0 }, { "position", 0x0C }, { "distance", 0x18 } }, sizeof(HitInfo));
        ok &= CheckFields("CollisionInfo", { { "normal", 0 }, { "position", 0x0C }, { "hitCheckCount", 0x18 } }, 0);
        ok &= CheckFields("ActorSwingAffineTransform", { { "translation", 0 }, { "rotation", 0x0C } }, sizeof(AffineTx));
        ok &= CheckFields("ActorSwingJobStaticBone", { { "collider", 0 } }, 0);

        initialized = ok;
        if (!ok) Log::Error("SwingCollision: layout mismatch, physics optimization disabled");
        return ok;
    }

    Scope::Scope(void* skeleton, Memory* memory, Mode mode, float stepFraction) {
        Context& ctx = tls;
        if (ctx.active || !skeleton) return;
        owner_ = true;
        const auto base = static_cast<std::uint8_t*>(skeleton);
        const auto dyn = *reinterpret_cast<UnsafeListHead**>(base + L.skeletonDynamicBones);
        const auto chain = *reinterpret_cast<UnsafeListHead**>(base + L.skeletonChainBones);
        ctx.active = true;
        ctx.memory = memory;
        ctx.mode = mode;
        ctx.fraction = stepFraction > 0.0f ? stepFraction : 1.0f;
        ctx.dynHead = dyn ? dyn->ptr : nullptr;
        ctx.dynCount = dyn && dyn->ptr ? dyn->length : 0;
        ctx.chainHead = chain ? chain->ptr : nullptr;
        ctx.chainCount = chain && chain->ptr ? chain->length : 0;
        ctx.staticsCaptured = false;
        ctx.boundsReady = false;
        ++ctx.stamp;
        if (ctx.rest.size() < static_cast<std::size_t>(ctx.dynCount > 0 ? ctx.dynCount : 0)) {
            ctx.rest.resize(static_cast<std::size_t>(ctx.dynCount));
            ctx.restStamp.resize(static_cast<std::size_t>(ctx.dynCount), 0);
        }

        if (memory) {
            const auto dynCount = static_cast<std::size_t>(ctx.dynCount > 0 ? ctx.dynCount : 0);
            const auto chainCount = static_cast<std::size_t>(ctx.chainCount > 0 ? ctx.chainCount : 0);
            if (memory->bones.size() != dynCount) {
                memory->bones.assign(dynCount, Collider{});
                memory->boneValid.assign(dynCount, 0);
            }
            if (memory->gravity.size() != dynCount) memory->gravity.assign(dynCount, 0.0f);
            if (memory->chains.size() != chainCount) {
                memory->chains.assign(chainCount, Collider{});
                memory->chainValid.assign(chainCount, 0);
            }
        }
    }

    Scope::~Scope() {
        if (!owner_) return;
        Context& ctx = tls;
        if (ctx.memory && ctx.staticsCaptured) {
            ctx.memory->statics = ctx.stepStatics;
            ctx.memory->staticsValid = true;
        }
        ctx.active = false;
        ctx.memory = nullptr;
        ctx.fraction = 1.0f;
        ctx.pullExempt = nullptr;
        FlushCounters();
    }

    void SetBodyPullExempt(const std::uint8_t* flags) {
        Context& ctx = tls;
        if (!ctx.active) return;
        ctx.pullExempt = flags;
    }

    void Dynamic(UnsafeListHead* statics, DynamicBone* child, bool seated, AffineTx* selfTx, AffineTx* childTx) {
        if (!initialized || !child) return;
        Context& ctx = tls;
        const auto bytes = reinterpret_cast<std::uint8_t*>(child);
        ++tlsCount.dynamic;
        if (!ctx.active) {
            ResolveDynamic(statics, bytes, seated, selfTx, childTx, false, 0.0f, {}, nullptr);
            FlushCounters();
        }
        else {
            CaptureStatics(ctx, statics);
            HandleDynamic(ctx, statics, bytes, seated, selfTx, childTx);
        }
    }

    void Chain(UnsafeListHead* statics, ChainBone* chain, AffineTx* selfTx, AffineTx* subTx, DynamicBone* head,
               DynamicBone* bone, DynamicBone* subBone, ManageData* manage, AffineTx* hips, bool seated, bool isCmmn,
               float invScale) {
        if (!initialized || !chain || !manage || !hips) return;
        Context& ctx = tls;
        const auto chainBytes = reinterpret_cast<std::uint8_t*>(chain);
        const auto headBytes = reinterpret_cast<std::uint8_t*>(head);
        const auto boneBytes = reinterpret_cast<std::uint8_t*>(bone);
        const auto subBytes = reinterpret_cast<std::uint8_t*>(subBone);
        const auto manageBytes = reinterpret_cast<std::uint8_t*>(manage);
        ++tlsCount.chain;
        if (!ctx.active) {
            ResolveChain(statics, chainBytes, selfTx, subTx, headBytes, boneBytes, subBytes, manageBytes, hips, seated, isCmmn,
                         invScale, false, 0.0f, {}, nullptr);
            FlushCounters();
        }
        else {
            CaptureStatics(ctx, statics);
            HandleChain(ctx, statics, chainBytes, selfTx, subTx, headBytes, boneBytes, subBytes, manageBytes, hips, seated, isCmmn,
                        invScale);
        }
    }

    void UpdateCollider(Collider* collider, Float3 position, Float3 subPosition, Quat rotation) {
        if (!initialized || !collider) return;
        UpdateColliderPort(*collider, position, subPosition, rotation);
    }

    std::string TakeStats() {
        const auto u = [](std::atomic<std::uint64_t>& v) { return static_cast<unsigned long long>(v.exchange(0)); };
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "dyn=%llu chain=%llu tests=%llu narrow=%llu sweeps=%llu hits=%llu (parallel %llu) extra=%llu flips=%llu tunnels=%llu "
                      "vel=%llu gravity=%llu",
                      u(statDynamic), u(statChain), u(statTests), u(statNarrow), u(statSweeps), u(statHits), u(statParallel),
                      u(statExtraHits), u(statFlips), u(statTunnels), u(statVelocity), u(statGravity));
        return buf;
    }
}
