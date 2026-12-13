#include "Bindings.hpp"
#include "SwingSolver.hpp"
#include "SwingMath.hpp"
#include "SwingWind.hpp"


#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef GKMS_WINDOWS
#include <windows.h>
#endif
#ifndef _MSC_VER
#include <cxxabi.h>
#endif

// 插件 Release 整体按 /Os（偏向代码体积）编译；物理的热点代码改为偏向速度（离线实测 /Os 慢约 15%）。只影响本文件
#ifdef _MSC_VER
#pragma optimize("t", on)
#endif

namespace GakumasLocal::SwingPhysicsFix::Solver {
    namespace {
        constexpr std::ptrdiff_t kObjectHeaderSize = 0x10;
        // 游戏的每步时长和位移系数（ActorAnimationSwingJobSkeleton.FixedDt / DampFactor）
        constexpr float kStep = 0.01667f;
        constexpr float kDampFactor = 40.0f;
        constexpr float kEpsilon = 1e-5f;
        // 环链一圈最多的点数（ActorSwingDefine.MaxChainBone = 64，再加一个末端）
        constexpr int kMaxChainPoints = 80;
        // 连续模式：子步长上限 1/120 秒；一帧最多 8 个子步，超出的时间视为瞬移（卡顿、暂停后）
        constexpr float kMaxSubstep = 1.0f / 120.0f;
        constexpr int kMaxSubsteps = 8;
        // 相邻两帧链根或 hips 移动超过这个距离（米）视为切镜 / 瞬移，不在两帧之间插值
        constexpr float kTeleportDistance = 0.5f;
        // 角色状态这么久没有更新就视为失效（切换模式、场景切换后）
        constexpr auto kStateTimeout = std::chrono::milliseconds(200);

        // ---------------------------------------------------------------- 布局
        struct Layout {
            std::size_t dynamicBones = 0;
            std::size_t staticBones = 0;
            std::size_t breastBones = 0;
            std::size_t chainBones = 0;
            std::size_t seatedEnable = 0;
            std::size_t isCmmn = 0;
            std::size_t time = 0;
            std::size_t rootHandle = 0;
            std::size_t hipsHandle = 0;
            std::size_t heightHandle = 0;
            std::size_t manageProperty = 0;
            std::size_t staticSize = 0;
            std::size_t breastSize = 0;
        };
        Layout L{};

        // ---------------------------------------------------------------- 游戏函数（IL2CPP）
        // 只有 out / ref 参数写成指针，值类型参数和返回值一律按值声明（与 IL2CPP 生成代码的签名一致），由编译器套用各平台的调用约定。
        // AnimationStream（0x38）、AffineTx（0x1C）在 Win64 与 ARM64 上都是“指针传副本”，写成指针也成立（IsValid / GetGlobalTR 保留旧写法）；
        // Quat、Float3 在 ARM64 上是 HFA，按值传在 s0–s3、返回也在 s0–s3，写成指针会把值放错位置
        // （2026-11-21 手机实测：SetRotation 写出的旋转是垃圾值，头发抽搐，随后求解出错退回原版）。见 docs/entry-layer.md 第 2 节。
        using IsValidFn = bool (*)(ReadOnlyHandle* self, AnimationStream* stream, void* method);
        using ReadOnlyGlobalFn = void (*)(ReadOnlyHandle* self, AnimationStream* stream, Float3* position, Quat* rotation, void* method);
        using ReadWriteGlobalFn = void (*)(StreamHandle* self, AnimationStream* stream, Float3* position, Quat* rotation, void* method);
        using SetQuatFn = void (*)(StreamHandle* self, AnimationStream stream, Quat value, const void* method);
        using GetQuatFn = Quat (*)(StreamHandle* self, AnimationStream stream, const void* method);
        using SetFloat3Fn = void (*)(StreamHandle* self, AnimationStream stream, Float3 value, const void* method);
        using GetFloat3Fn = Float3 (*)(StreamHandle* self, AnimationStream stream, const void* method);
        // ProcessChainBoneSeatedDynamicCorrection 是实例方法：skeleton 为 __this
        using SeatedFn = Float3 (*)(void* skeleton, AnimationStream stream, AffineTx selfTx, AffineTx childDefaultTx, AffineTx childTx,
                                    AffineTx invRootTx, Float3 cancelRootPosition, const void* method);
        using GetDeltaTimeFn = float (*)(AnimationStream* stream);  // icall，参数本身是指针
        using ManageGetFn = ManageData (*)(void* self, AnimationStream stream, const void* method);
        using ReadOnlyLocalTRSFn = void (*)(ReadOnlyHandle* self, AnimationStream stream, Float3* position, Quat* rotation, Float3* scale,
                                            const void* method);
        using ReadOnlyFloat3Fn = Float3 (*)(ReadOnlyHandle* self, AnimationStream stream, const void* method);
        using StaticBonesFn = void (*)(void* self, AnimationStream stream, ManageData* manage, AffineTx rootTx, AffineTx hipsTx,
                                       Float3 heightPos, float heightScale, const void* method);
        using BreastBonesFn = void (*)(void* self, AnimationStream stream, ManageData* manage, AffineTx rootTx, AffineTx hipsTx,
                                       const void* method);

        struct Game {
            IsValidFn parentIsValid = nullptr;
            ReadOnlyGlobalFn parentGlobal = nullptr;
            ReadWriteGlobalFn drivenGlobal = nullptr;
            SetQuatFn setRotation = nullptr;
            GetQuatFn getLocalRotation = nullptr;
            SetQuatFn setLocalRotation = nullptr;
            SetFloat3Fn setPosition = nullptr;
            GetFloat3Fn getLocalPosition = nullptr;
            SetFloat3Fn setLocalPosition = nullptr;
            SeatedFn seated = nullptr;
            // ProcessAnimation 层
            GetDeltaTimeFn getDeltaTime = nullptr;
            ManageGetFn manageGet = nullptr;
            ReadOnlyLocalTRSFn parentLocalTRS = nullptr;
            ReadOnlyFloat3Fn parentLocalScale = nullptr;
            ReadOnlyFloat3Fn parentPosition = nullptr;
            StaticBonesFn staticBones = nullptr;
            BreastBonesFn breastBones = nullptr;
            void* domain = nullptr;
        };
        Game G{};

        // 游戏子函数的更快实现（接入层设置，PC 上为 Burst 版）；没有或返回 false 时调用 IL2CPP 版
        std::atomic<GameStepFn> fastStatic{ nullptr };
        std::atomic<GameStepFn> fastBreast{ nullptr };

        bool initialized = false;
        std::atomic<bool> failed{ false };

        // 辫子类长链（≥ kLongChainSegments 段）的两处修正（docs/phase2-plan.md §8）：
        // - 跟随：hips 水平位移的低通部分（时间常数 kLongChainFollowTau）直接带着整条链走，持续移动时不再往后拖成一根直棍，
        //   起步、停步、每一步的颠动照样甩（原版：辫子感受 rootWeight × 跑速的相对速度，各段稳态偏移同向，排成直线）；
        // - 角度限制保方向：锁 x 的欧拉盒按 Fick 角夹紧（LimitFickLockedX），不再每步把方向拨偏、被弹簧拉回，
        //   贴着手臂、肩膀时每帧来回翻的主因（逐帧跟踪：限制每帧改方向 3–13°，碰撞推动只有几毫米）。
        constexpr int kLongChainSegments = 6;
        constexpr float kLongChainFollowTau = 0.3f;

        // 衣物链（裙、领 / 肩、腰饰、饰带、蝴蝶结、袖、斗篷）的动态：第一节子骨的碰撞掩码不含头发组、全部是 Swing 型的链（MarkClothChains）。
        // 静止造型不变，动起来更有分量：
        // - 每段连续模型的固有频率 × 频率倍数、阻尼比 × 阻尼倍数（不低于 kClothDampingMin，也不高于原值），增益 G 与刚度 K 同比，
        //   所以静止时的偏移（下垂、回正、风）与原来相同；stiffness / pendulum（沿骨方向的回正推力）× stiffness 倍数；
        // - 三个倍数在“紧档”和“软档”之间按垂挂系数 h 插值：静止造型下梢比链根低多少 / 链长 = c，h = sat((c − c0) / (c1 − c0))，
        //   垂着的布 h = 1（软），被撑开 / 支出去的（蓬裙）h → 0（紧）；被参考限制连起来的多层裙并成一组，取组内最大；
        // - 整圈裙摆（第一节子骨掩码含 Skirt0–2、同掩码 ≥ 6 条）的相对阻尼 p̈ = −K(p − D) − γ(ṗ − β·Ḋ)，β = 0.7·(1 − h)；
        //   所有衣物链 β 至少 kClothFollow（跟随身体：持续运动时不拖在后面，起步 / 停步的摆动保留）；
        // - 转身离心 a = kClothSpin·Ω_y²·r⊥（Ω_y = 身体偏航角速度，r⊥ = 梢相对 hips 的水平向量），|a| ≤ kClothSpinMax；
        // - 防上翻：竖直分量（根空间 y）的频率 / 阻尼倍数按 kClothVertical 插回游戏原样，并有竖直的相对阻尼 β_y = kClothVertical
        //   （撑开的布往上翻要走竖直位移；垂着的布摆动几乎全在水平面，不受影响）；
        // - 长链跟随（hips 低通）不作用于衣物链；参考限制按最短角度差比较（CalcSwing）；碰到身体时不做贴身力度（SwingCollision）。
        constexpr std::int32_t kHairMask = 0x8 | 0x10 | 0x20 | 0x10000 | 0x20000 | 0x40000 | 0x80000 | 0x100000;  // Hair0–7
        constexpr float kClothFrequency = 0.3f;  // 软档
        constexpr float kClothDamping = 0.5f;
        constexpr float kClothStiffness = 0.5f;
        constexpr float kClothFrequencyShort = 0.6f;  // 紧档
        constexpr float kClothDampingShort = 0.7f;
        constexpr float kClothStiffnessShort = 0.8f;
        constexpr float kClothDampingMin = 0.2f;
        constexpr float kClothHangC0 = 0.62f;
        constexpr float kClothHangC1 = 0.74f;
        constexpr float kClothDropTau = 3.0f;  // 垂挂高度的指数平均时间常数（秒）
        constexpr float kClothRelativeDamping = 0.7f;
        constexpr float kClothSpin = 4.0f;
        constexpr float kClothSpinMax = 30.0f;  // 米/秒²
        // 总体调校：节奏（两档的频率倍数 × t，乘完不超过 1）、阻尼（两档的阻尼比倍数 × d）、转身（离心 × s）、防上翻、跟随身体
        constexpr float kClothTempo = 0.85f;
        constexpr float kClothDampingScale = 0.5f;
        constexpr float kClothSpinScale = 0.15f;
        constexpr float kClothVertical = 0.7f;
        constexpr float kClothFollow = 0.7f;

        // 动作瞬移：动画约每 5–15 秒让腰一帧平移 1–4 cm；hips 加速度超过这个上限（米/秒²）的部分按刚体平移处理（ShiftPreviousState），
        // 头发和衣物不再被那一帧甩一下
        constexpr float kPopAcceleration = 60.0f;

        // 衣物标记：0 = 不是衣物；1–255 = 衣物，(v − 1) / 254 为软度 k（0 紧档、1 软档）
        float ClothMix(std::uint8_t v, float shortValue, float longValue) {
            const float k = static_cast<float>(v - 1) / 254.0f;
            return shortValue + (longValue - shortValue) * k;
        }

        // ---------------------------------------------------------------- 统计
        std::atomic<std::uint64_t> statSteps{ 0 };
        std::atomic<std::uint64_t> statNanos{ 0 };
        std::atomic<std::uint64_t> statFrames{ 0 };
        std::atomic<std::uint64_t> statSubsteps{ 0 };
        std::atomic<std::uint64_t> statResets{ 0 };
        std::atomic<std::uint64_t> statTeleports{ 0 };
        std::atomic<std::uint64_t> statPops{ 0 };
        std::atomic<std::uint64_t> statBreastSteps{ 0 };
        std::atomic<std::uint64_t> statBreastHolds{ 0 };
        // 整个 ProcessAnimation（读输入 + 身体碰撞体 + 胸部 + DynamicBone）的次数与耗时；游戏子函数走 IL2CPP 版的次数
        std::atomic<std::uint64_t> statFrameCalls{ 0 };
        std::atomic<std::uint64_t> statFrameNanos{ 0 };
        std::atomic<std::uint64_t> statSubIl2cpp{ 0 };
        std::atomic<std::uint64_t> statFallbacks{ 0 };

        std::uint64_t NanosSince(std::chrono::steady_clock::time_point begin) {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
        }

        // ---------------------------------------------------------------- 出错时记下原因（停用求解器时写进日志）
        // 当前在做哪一步（只记调用游戏函数的几处），以及最近一次异常的描述
        thread_local const char* tlsStage = "";
        thread_local char tlsException[320] = {};

#ifndef GKMS_WINDOWS
        // 在 catch (...) 里调用：异常类型名、std::exception 的 what()、IL2CPP 托管异常的文本（Il2CppExceptionWrapper 的第一个成员是 Il2CppException*）
        void RecordException() {
            const char* type = "?";
#ifndef _MSC_VER
            if (const auto t = abi::__cxa_current_exception_type()) type = t->name();
#endif
            std::string message;
            try {
                throw;
            }
            catch (const std::exception& e) {
                message = e.what();
            }
            catch (...) {
            }
#ifndef _MSC_VER
            if (std::strstr(type, "Il2CppExceptionWrapper")) {
                if (void* object = abi::__cxa_current_primary_exception()) {
                    void* exception = *static_cast<void**>(object);
                    char text[240] = {};
                    if (exception) UnityResolve::Invoke<void, void*, char*, int>("il2cpp_format_exception", exception, text, static_cast<int>(sizeof(text)));
                    message = text;
                    abi::__cxa_decrement_exception_refcount(object);
                }
            }
#endif
            std::snprintf(tlsException, sizeof(tlsException), "%s: %s (stage %s)", type, message.c_str(), tlsStage);
        }
#endif

        // ---------------------------------------------------------------- 线程状态
        void EnsureThreadAttached() {
            // 调用 IL2CPP 函数前确保工作线程已登记到 il2cpp（已登记时只是取回当前线程对象）
            thread_local bool attached = false;
            if (!attached) {
                attached = true;
                if (G.domain) UnityResolve::Invoke<void*, void*>("il2cpp_thread_attach", G.domain);
            }
        }

        // ---------------------------------------------------------------- 一次调用的输入
        struct Frame {
            std::uint8_t* skeleton = nullptr;
            AnimationStream stream{};
            ManageData* manage = nullptr;
            AffineTx root{};
            AffineTx hips{};
            AffineTx invRoot{};
            Float3 heightPos{};
            float heightScale = 1.0f;
            float invScale = 1.0f;
            DynamicBone* bones = nullptr;
            int count = 0;
            ChainBone* chains = nullptr;
            int chainCount = 0;
            UnsafeListHead* statics = nullptr;
            bool isCmmn = false;
            bool seated = false;
            float time = 0.0f;
            // 风力与骨骼位置无关时（没有随位置变化的噪声），同一步所有骨骼共用一次计算结果
            bool windUniform = false;
            bool windCached = false;
            Float3 windValue{};
            // 风力里与位置无关的部分（同一步只算一次；每个子步开始时和 windCached 一起清掉）
            bool windTermsReady = false;
            Wind::StepTerms windTerms{};

            // 连续模式
            bool continuous = false;
            float fraction = 1.0f;                 // 本步时长 / 游戏每步（1/60 秒）
            const AffineTx* rootLocal = nullptr;   // 各链根在根空间中的变换（已按子步插值）；nullptr 时从动画流读取
            const AffineTx* inputRoots = nullptr;  // 本帧链根的根空间变换（离线回放时预先给出；nullptr 时从动画流读取）
            const struct Coefficients* coeffs = nullptr;  // 按子骨骼下标
            const std::uint8_t* longChain = nullptr;       // 连续模式：按骨骼下标，属于长链的子骨骼（不含链根）为 1
            Float3* fick = nullptr;                        // 连续模式：按骨骼下标，长链保方向限制上一步的 (有效, y, z)
            struct FractionalStep* slideSteps = nullptr;   // 连续模式：按子骨骼下标，Slide 型分数步的缓存（见 FractionalPower）
            const std::uint8_t* cloth = nullptr;           // 连续模式：按骨骼下标，衣物链非 0（软度码，见 ClothMix）
            struct ClothDynamics* clothDyn = nullptr;      // 连续模式：衣物的相对阻尼、转身离心的状态
            const struct Coefficients* coeffsY = nullptr;  // 连续模式：衣物链竖直分量的系数（按子骨骼下标，见 kClothVertical）
        };

        // 衣物的跨帧状态（ActorState 里一份）
        struct ClothChain {
            int root = -1;
            int first = 0, count = 0;  // 子骨在 ClothDynamics::members 里的区间
            float length = 0.0f;       // 各子骨 boneLength 之和
            Float3 rest{};             // 静止造型下梢相对链根的偏移（链根坐标系，沿链累乘 localTx）
            int group = 0;             // 参考限制并组后的代表链（UpdateClothHang 里取组内 c 的最大值）
        };
        struct ClothDynamics {
            bool built = false;                // chains / members / skirt 已按当前骨架建好
            bool active = false;               // 相对阻尼的上一子步状态有效（重置后作废）
            std::vector<ClothChain> chains;
            std::vector<int> members;          // 各链的子骨下标
            std::vector<float> drop;           // 按链：垂挂高度的指数平均（米）
            std::vector<float> hang;           // 按链：本帧的垂挂系数 c（计算用的暂存）
            std::vector<std::uint8_t> skirt;   // 按骨骼下标：所在衣物链是整圈裙摆（第一节子骨掩码含 Skirt0–2，且同掩码 ≥ 6 条）
            std::vector<Float3> prevD;         // 按子骨下标：上一子步的 childDefault.t（物理空间）
            std::vector<std::uint8_t> prevValid;
            float spinRate = 0.0f;             // 本帧身体偏航角速度 Ω_y（弧度/秒，根空间）
        };

        // ---------------------------------------------------------------- 连续模型（阶段 2）
        // 游戏每步对子骨骼末端做：v' = k·[a(D − p) + X] + k·s·v，p' = p + v'
        //   k = 40 × (1/60) × swingPowerWeight，a = (1 − damping)²，s = spring，X = 回正 − 下坠 + 风
        // 这是二阶线性递推，特征根 λ 满足 λ² − (1 + ks − ka)λ + ks = 0。
        // 连续模型 p̈ = G·[a(D − p) + X] − γ·ṗ 的极点取 ln(λ)/(1/60)：
        //   K = G·a、γ 由极点得到，60 Hz 取样时衰减速度、振荡频率与游戏一致；
        //   G = K / a 保证稳态偏移（下垂量、回正量）与游戏一致（a = 0 时取极限：终端速度一致）。
        // 每个子步在子骨骼默认位置 D 和 X 不变的假设下精确积分（阻尼振子的闭式解），任何步长都稳定。
        struct Coefficients {
            float damping = -1.0f, spring = -1.0f, power = -1.0f;  // 极点对应的参数（变化时重算）
            float styleFrequency = 1.0f, styleDamping = 1.0f;       // 衣物的频率 / 阻尼比倍数（1 = 不改；变化时重算）
            float h = -1.0f;                                         // 状态转移对应的子步长（变化时重算）
            double K = 0.0, gamma = 0.0;
            float G = 0.0f;
            // [x, v](h) = [[a11, a12], [a21, a22]]·[x, v](0) + [b1, b2]·g，x = p − D，v 单位米/秒，g = G·X（米/秒²）
            float a11 = 1.0f, a12 = 0.0f, a21 = 0.0f, a22 = 1.0f, b1 = 0.0f, b2 = 0.0f;
        };

        // 极点（K、γ）和增益 G：只取决于骨骼参数，参数不变时不重算
        // styleFrequency / styleDamping ≠ 1：衣物（见 kClothFrequency 处的说明）
        void UpdatePoles(Coefficients& c, float damping, float spring, float power, float styleFrequency = 1.0f, float styleDamping = 1.0f) {
            if (c.damping == damping && c.spring == spring && c.power == power && c.styleFrequency == styleFrequency &&
                c.styleDamping == styleDamping) {
                return;
            }
            c.damping = damping;
            c.spring = spring;
            c.power = power;
            c.styleFrequency = styleFrequency;
            c.styleDamping = styleDamping;
            c.h = -1.0f;  // 状态转移需要重算

            constexpr double step = kStep;
            constexpr double minRoot = 1e-3;  // 负实根或零根（游戏里是逐步来回振荡 / 无记忆）按很快衰减处理
            const double k = kDampFactor * step * power;
            const double keep = 1.0 - damping;
            const double a = keep * keep;
            const double ks = k * spring;
            const double ka = k * a;
            const double trace = 1.0 + ks - ka;
            const double det = ks;
            const double disc = trace * trace - 4.0 * det;
            double K, gamma;
            if (disc < 0.0) {
                const double magnitude = std::sqrt(det);
                const double theta = std::atan2(std::sqrt(-disc), trace);
                const double sigma = std::log(magnitude) / step;
                const double omega = theta / step;
                gamma = -2.0 * sigma;
                K = sigma * sigma + omega * omega;
            }
            else {
                const double root = std::sqrt(disc);
                auto pole = [&](double lambda) {
                    if (lambda >= 1.0) return 0.0;  // 不衰减（或游戏本身不稳定）：按中性处理
                    return std::log(lambda > minRoot ? lambda : minRoot) / step;
                };
                const double s1 = pole(0.5 * (trace + root));
                const double s2 = pole(0.5 * (trace - root));
                gamma = -(s1 + s2);
                K = s1 * s2;
            }
            if (!(gamma >= 0.0)) gamma = 0.0;
            if (!(K >= 0.0)) K = 0.0;
            double G;
            if (a > 1e-4) G = K / a;
            else if (ks < 0.999) G = k * gamma / ((1.0 - ks) * step);
            else G = k / (step * step);
            if ((styleFrequency != 1.0f || styleDamping != 1.0f) && K > 1e-6) {
                // 衣物：频率、阻尼比按倍数改，G 与 K 同比（静止偏移 G·X/K 不变）
                const double w0 = std::sqrt(K);
                const double zeta = gamma / (2.0 * w0);
                double zeta2 = zeta * styleDamping;
                const double floor = (std::min)(zeta, static_cast<double>(kClothDampingMin));
                if (zeta2 < floor) zeta2 = floor;
                const double w = w0 * styleFrequency;
                const double K2 = w * w;
                G *= K2 / K;
                K = K2;
                gamma = 2.0 * zeta2 * w;
            }
            c.K = K;
            c.gamma = gamma;
            c.G = static_cast<float>(G);
        }

        // 子步长 h 的状态转移：x'' = −K x − γ x' + g（g 在子步内不变）的闭式解。
        // 记 α = γ/2、Δ = α² − K：Δ < 0 为欠阻尼（cos / sin），Δ > 0 为过阻尼（cosh / sinh），接近 0 时用级数。
        void UpdateTransition(Coefficients& c, float step) {
            c.h = step;
            const double h = step, K = c.K, gamma = c.gamma;
            const double alpha = 0.5 * gamma;
            const double decay = std::exp(-alpha * h);
            const double disc = alpha * alpha - K;
            const double z = std::sqrt(std::fabs(disc)) * h;
            double C, S;  // C = cos(ωh) 或 cosh(βh)，S = sin(ωh)/ω 或 sinh(βh)/β
            if (z < 1e-4) {
                const double z2 = disc * h * h;
                C = 1.0 + 0.5 * z2;
                S = h * (1.0 + z2 / 6.0);
            }
            else if (disc > 0.0) {
                C = std::cosh(z);
                S = std::sinh(z) * h / z;
            }
            else {
                C = std::cos(z);
                S = std::sin(z) * h / z;
            }
            const double a11 = decay * (C + alpha * S);
            const double a12 = decay * S;
            const double a21 = -decay * K * S;
            const double a22 = decay * (C - alpha * S);
            // 恒定 g 的响应：b2 = ∫ a12 = a12 的积分形式化简后恰为 a12；b1 = (1 − a11)/K，K → 0 时取极限
            double b1;
            if (K * h * h > 1e-8) b1 = (1.0 - a11) / K;
            else if (gamma * h > 1e-3) b1 = (h - a12) / gamma;
            else b1 = h * h * (0.5 - gamma * h / 6.0);
            c.a11 = static_cast<float>(a11);
            c.a12 = static_cast<float>(a12);
            c.a21 = static_cast<float>(a21);
            c.a22 = static_cast<float>(a22);
            c.b1 = static_cast<float>(b1);
            c.b2 = static_cast<float>(a12);
        }

        void UpdateCoefficients(Coefficients& c, float damping, float spring, float power, float h) {
            UpdatePoles(c, damping, spring, power);
            if (c.h != h) UpdateTransition(c, h);
        }

        // ---------------------------------------------------------------- Slide 型的分数步
        // Slide 型（肌肉 / 软体：大腿、上臂等，输出位置）在连续模式下不用上面的连续模型，改用游戏每步规则的“分数步”：
        // 游戏每步 d = k·(−K·z + s·v)、z' = z + d、v' = d，其中 z = p − p*（p* 为本步的平衡位置），K = pull + stiffness − weaken，
        // v 为上一步位移（childSpeed）。状态转移 M = [[1 − kK, ks], [−kK, ks]]，子步为 fraction 步时用 M^fraction，
        // fraction = 1 就是游戏的一步。连续模型与游戏的极点相同，但对父骨骼运动（D 每步在变）的响应偏强，
        // 轻阻尼的 Slide 骨骼比原版多晃 30–90%（头发保留连续模型）。
        // 轴间耦合（axisAddXToY / Z）对速度按子步比例缩放：游戏每 1/60 秒耦合一次，不缩放时子步越多越强。
        struct FractionalStep {
            double k = -1.0, K = -1.0, s = -1.0, f = -1.0;  // 缓存键：参数不变时不重算
            bool ok = false;
            float m11 = 1.0f, m12 = 0.0f, m21 = 0.0f, m22 = 1.0f;
        };

        // M^f（2×2，M = [[1 − kK, ks], [−kK, ks]]，det = ks ≥ 0）。写成 M^f = A·I + B·M：
        //   复根 r·e^{±iθ}：A = r^f (cos fθ − sin fθ · cos θ / sin θ)，B = r^f sin fθ / (r sin θ)；
        //   实根 λ1 > λ2 ≥ 0：B = (λ1^f − λ2^f) / (λ1 − λ2)，A = (λ2^f λ1 − λ1^f λ2) / (λ1 − λ2)；重根 λ：B = f λ^(f−1)，A = λ^f − B λ。
        // 返回 false 表示不适用（K 太小没有平衡位置，或特征根为负实数：游戏里每步来回振荡，没有实的分数次幂），调用方改走连续模型。
        bool FractionalPower(FractionalStep& c, double k, double K, double s, double f) {
            if (c.k == k && c.K == K && c.s == s && c.f == f) return c.ok;
            c.k = k;
            c.K = K;
            c.s = s;
            c.f = f;
            c.ok = false;
            if (!(K > 1e-4) || !(s >= 0.0) || !(f > 0.0) || !(k > 0.0)) return false;
            const double a11 = 1.0 - k * K, a12 = k * s, a21 = -k * K, a22 = k * s;
            const double tr = a11 + a22;
            const double det = a11 * a22 - a12 * a21;
            const double disc = tr * tr - 4.0 * det;
            double A, B;
            const auto repeated = [&](double l) {
                const double lf = std::pow(l, f);
                B = f * lf / l;
                A = lf - B * l;
            };
            if (disc < 0.0) {
                const double r = std::sqrt(det);
                const double cs = std::clamp(tr / (2.0 * r), -1.0, 1.0);
                const double sn = std::sqrt(-disc) / (2.0 * r);
                if (sn < 1e-7) {
                    if (!(tr > 0.0)) return false;
                    repeated(0.5 * tr);
                }
                else {
                    const double th = std::atan2(sn, cs);
                    const double rf = std::pow(r, f);
                    A = rf * (std::cos(f * th) - std::sin(f * th) * cs / sn);
                    B = rf * std::sin(f * th) / (r * sn);
                }
            }
            else {
                if (!(tr > 0.0)) return false;
                const double sq = std::sqrt(disc);
                const double l1 = 0.5 * (tr + sq), l2 = 0.5 * (tr - sq);
                if (l1 - l2 > 1e-7 * l1) {
                    const double p1 = std::pow(l1, f), p2 = l2 > 0.0 ? std::pow(l2, f) : 0.0;
                    B = (p1 - p2) / (l1 - l2);
                    A = (p2 * l1 - p1 * l2) / (l1 - l2);
                }
                else {
                    repeated(l1);
                }
            }
            const double m11 = A + B * a11, m12 = B * a12, m21 = B * a21, m22 = A + B * a22;
            if (!std::isfinite(m11) || !std::isfinite(m12) || !std::isfinite(m21) || !std::isfinite(m22)) return false;
            c.m11 = static_cast<float>(m11);
            c.m12 = static_cast<float>(m12);
            c.m21 = static_cast<float>(m21);
            c.m22 = static_cast<float>(m22);
            c.ok = true;
            return true;
        }

        // 把“每步比例”换算到当前步长：每步保留 keep，则 fraction 步保留 keep^fraction
        float KeepPerStep(float keep, float fraction) {
            if (fraction == 1.0f) return keep;
            if (!(keep > 0.0f)) return 0.0f;
            if (keep >= 1.0f) return keep;
            return PowCached(keep, fraction);
        }

        UnsafeListHead* List(std::uint8_t* skeleton, std::size_t offset) {
            return *reinterpret_cast<UnsafeListHead**>(skeleton + offset);
        }

        // ---------------------------------------------------------------- 动画流读写（调用游戏的 Animation Rigging 包装函数）
        bool ParentValid(const Frame& f, ReadOnlyHandle* handle) {
            AnimationStream s = f.stream;
            return G.parentIsValid(handle, &s, nullptr);
        }

        AffineTx ParentGlobal(const Frame& f, ReadOnlyHandle* handle) {
            AnimationStream s = f.stream;
            AffineTx tx{ {}, Identity() };
            G.parentGlobal(handle, &s, &tx.t, &tx.r, nullptr);
            return tx;
        }

        AffineTx DrivenGlobal(const Frame& f, StreamHandle* handle) {
            AnimationStream s = f.stream;
            AffineTx tx{ {}, Identity() };
            G.drivenGlobal(handle, &s, &tx.t, &tx.r, nullptr);
            return tx;
        }

        void SetRotation(const Frame& f, StreamHandle* handle, Quat value) {
            G.setRotation(handle, f.stream, value, nullptr);
        }

        Quat GetLocalRotation(const Frame& f, StreamHandle* handle) {
            return G.getLocalRotation(handle, f.stream, nullptr);
        }

        void SetLocalRotation(const Frame& f, StreamHandle* handle, Quat value) {
            G.setLocalRotation(handle, f.stream, value, nullptr);
        }

        void SetPosition(const Frame& f, StreamHandle* handle, Float3 value) {
            G.setPosition(handle, f.stream, value, nullptr);
        }

        Float3 GetLocalPosition(const Frame& f, StreamHandle* handle) {
            return G.getLocalPosition(handle, f.stream, nullptr);
        }

        void SetLocalPosition(const Frame& f, StreamHandle* handle, Float3 value) {
            G.setLocalPosition(handle, f.stream, value, nullptr);
        }

        // 风力（ActorAnimationWindUtility.CalcWindPower）：用 C++ 移植版（SwingWind.hpp，与游戏逐位相同），
        // 不再每根骨骼每个子步调用 IL2CPP 版（每次约 0.65 µs，是连续模式最大的开销）
        Float3 CalcWind(Frame& f, Float3 position) {
            if (!f.windTermsReady) {
                f.windTerms = Wind::Prepare(*f.manage, f.time);
                f.windTermsReady = true;
            }
            return Wind::At(f.windTerms, position);
        }

        // CalcWindPower 里只有两处 cnoise 依赖骨骼位置（位置 × 波动系数 × 时间），对应的波动系数或强度为 0、
        // 或风向为 0 时，结果与位置无关（cnoise(0) = 0），整步只需算一次
        bool WindIsUniform(const ManageData& m) {
            const bool noWave = m.windFluctuation == 0.0f || m.windPower == 0.0f;
            const bool noRandom = m.randomFluctuation == 0.0f || m.randomPower == 0.0f;
            const bool noDirection = m.windDirection.x == 0.0f && m.windDirection.y == 0.0f && m.windDirection.z == 0.0f;
            return (noWave && noRandom) || noDirection;
        }

        Float3 WindAt(Frame& f, Float3 position) {
            if (f.windUniform) {
                if (f.windCached) return f.windValue;
                f.windValue = CalcWind(f, position);
                f.windCached = true;
                return f.windValue;
            }
            return CalcWind(f, position);
        }

        Float3 SeatedTarget(const Frame& f, AffineTx self, AffineTx childDefault, AffineTx child, AffineTx invRoot, Float3 cancel) {
            tlsStage = "seated";
            return G.seated(f.skeleton, f.stream, self, childDefault, child, invRoot, cancel, nullptr);
        }

        // ---------------------------------------------------------------- 小工具（与游戏同名函数一致）
        // ActorAnimationSwingJobSkeleton.ScaleCollider
        void ScaleCollider(Collider& c, float scale) {
            switch (c.type) {
                case 0:
                    c.floatA = scale * c.floatA;
                    c.float3A = c.float3A * scale;
                    break;
                case 1:
                    c.floatB = scale * c.floatB;
                    c.floatA = scale * c.floatA;
                    c.float3A = c.float3A * scale;
                    c.float3B = c.float3B * scale;
                    break;
                case 2:
                    c.floatB = scale * c.floatB;
                    c.floatA = scale * c.floatA;
                    c.float3A = c.float3A * scale;
                    break;
                default:
                    break;
            }
        }

        // ActorSwingJobDynamicBone.EnqueueCachedTransform
        void EnqueueCached(BoneCache& cache, Float3 t) {
            const int slot = cache.start % 5;
            if (slot >= 0) cache.t[slot] = t;
            ++cache.start;
        }

        // ActorSwingJobDynamicBoneCash.IsAlreadyStable
        bool IsAlreadyStable(const BoneCache& cache) {
            if (cache.start <= 4) return false;
            float sum = 0.0f;
            for (int i = 0; i < 5; ++i) sum += LengthSq(cache.t[i] - cache.t[(i + 1) % 5]);
            return sum < 1e-6f;
        }

        float SignOf(float v) {
            return (v > 0.0f ? 1.0f : 0.0f) - (v < 0.0f ? 1.0f : 0.0f);
        }

        // Slide 型：在本骨骼局部空间里把 x 方向的量按比例耦合到 y、z
        Float3 Couple(Float3 v, const Quat& rotation, float addY, float addZ) {
            Float3 local = Rotate(Inverse(rotation), v);
            local.y = SignOf(local.y) * std::fabs(local.x) * addY + local.y;
            local.z = SignOf(local.z) * std::fabs(local.x) * addZ + local.z;
            return Rotate(rotation, local);
        }

        bool ValidIndex(const Frame& f, int index) {
            return index >= 0 && index < f.count;
        }

        // ---------------------------------------------------------------- 游戏规则（复刻）
        // CalcStiffnessPendulum：回正力。Swing 沿本骨骼当前朝向下的骨骼轴推，Slide 拉向默认偏移位置；
        // pendulum 在默认姿态附近削弱 stiffness，形成小范围自由摆。
        Float3 StiffnessPendulum(int dynamicType, Float3 boneAxis, float boneLength, const AffineTx& self, Float3 child,
                                 Float3 childDefault, float stiffness, float pendulum, float pendulumRange) {
            if (dynamicType == 0) {
                const Float3 direction = Rotate(self.r, boneAxis);
                float weaken = 0.0f;
                if (pendulum > kEpsilon && pendulumRange > kEpsilon) {
                    // 原版用两个点在物理空间中的绝对位置求夹角（不是相对本骨骼），照原样保留
                    float c = std::fabs(Dot(child, childDefault)) / (Length(childDefault) * Length(child)) - (1.0f - pendulumRange);
                    if (std::isnan(c) || c < 0.0f) c = 0.0f;
                    weaken = (1.0f / pendulumRange) * c * pendulum;
                }
                return direction * (stiffness - weaken);
            }
            const Float3 target = Transform(self, boneAxis * boneLength);
            float weaken = 0.0f;
            if (pendulum > kEpsilon && pendulumRange > kEpsilon) {
                float distance = Length(childDefault - child) * 10.0f;
                if (!std::isnan(pendulumRange) && pendulumRange <= distance) distance = pendulumRange;
                weaken = (1.0f - distance / pendulumRange) * pendulum;
            }
            return (target - child) * (stiffness - weaken);
        }

        // CalcDynamicSwing：按子骨骼位置算出本骨骼旋转，做角度限制、参考限制，再按 weight 从默认旋转插值
        AffineTx CalcSwing(const Frame& f, DynamicBone& b, float weight) {
            AffineTx ret = b.selfTx;
            const DynamicBone& c = f.bones[b.childIndex];
            const Float3 from = Rotate(ret.r, c.boneAxis);
            ret.r = Mul(FromToRotation(from, c.selfTx.t - ret.t), ret.r);

            if (b.limit.useLimit == 1) {
                const Quat parent = b.parentTx.r;
                Float3 e = ToUnityEuler(Mul(Inverse(parent), ret.r));
                // 坐下且有座椅修正时不夹紧（交给座椅修正）
                const bool clamp = !f.seated || b.seatDynamicCorrection < kEpsilon;
                // 连续模式的长链、锁 x 的欧拉盒：按 Fick 角保方向夹紧
                const bool fick = clamp && f.continuous && f.longChain && f.longChain[b.childIndex] &&
                                  b.limit.negative.x == 0.0f && b.limit.positive.x == 0.0f;
                if (fick) {
                    Float3* memo = f.fick ? &f.fick[b.childIndex] : nullptr;
                    const bool prevValid = memo && memo->x != 0.0f;
                    float y, z;
                    LimitFickLockedX(Mul(Inverse(parent), ret.r), c.boneAxis, b.limit.negative, b.limit.positive, prevValid ? memo->y : e.y,
                                     prevValid ? memo->z : e.z, y, z);
                    if (memo) *memo = { 1.0f, y, z };
                    ret.r = Mul(parent, ToUnityQuaternion({ 0.0f, y, z }));
                }
                else {
                    if (clamp) {
                        const Float3& lo = b.limit.negative;
                        const Float3& hi = b.limit.positive;
                        // math.clamp(x, a, b) = max(a, min(b, x))
                        e.x = (hi.x < e.x) ? hi.x : e.x;
                        e.y = (hi.y < e.y) ? hi.y : e.y;
                        e.z = (hi.z < e.z) ? hi.z : e.z;
                        e.x = (lo.x > e.x) ? lo.x : e.x;
                        e.y = (lo.y > e.y) ? lo.y : e.y;
                        e.z = (lo.z > e.z) ? lo.z : e.z;
                    }
                    ret.r = Mul(parent, ToUnityQuaternion(e));
                }

                const int refIndex = b.referenceLimit.boneIndex;
                if (refIndex >= 0 && ValidIndex(f, refIndex)) {
                    // 参考限制：本骨骼的绝对欧拉角逐轴不超过 / 不低于参考骨骼（例如外套不超过裙子）
                    Float3 mine = ToUnityEuler(ret.r);
                    const Float3 ref = ToUnityEuler(f.bones[refIndex].selfTx.r);
                    const auto& lim = b.referenceLimit;
                    if (f.clothDyn && f.cloth && f.cloth[b.childIndex] && f.continuous) {
                        // 衣物链：逐轴比较用最短角度差 WrapDegrees(mine − ref)。原版直接比 (−180°, 180°] 里的值，朝后的裙片绝对角在 ±180° 附近，
                        // 两边一跨界就误判、一步夹回 10–20°（多层裙后部、风衣荷叶边的抽搐）。夹紧照旧设成参考骨的值，只有跨界的情况与原版不同
                        float* m3[3] = { &mine.x, &mine.y, &mine.z };
                        const float r3[3] = { ref.x, ref.y, ref.z };
                        for (int k = 0; k < 3; ++k) {
                            if (std::isnan(r3[k])) continue;
                            const float dlt = WrapDegrees(*m3[k] - r3[k]);
                            if (lim.max[k] && dlt >= 0.0f) *m3[k] = r3[k];
                            if (lim.min[k] && dlt <= 0.0f) *m3[k] = r3[k];
                        }
                    }
                    else {
                        if (lim.max[0] && !std::isnan(ref.x) && ref.x <= mine.x) mine.x = ref.x;
                        if (lim.max[1] && !std::isnan(ref.y) && ref.y <= mine.y) mine.y = ref.y;
                        if (lim.max[2] && !std::isnan(ref.z) && ref.z <= mine.z) mine.z = ref.z;
                        if (lim.min[0] && !(std::isnan(ref.x) || ref.x < mine.x)) mine.x = ref.x;
                        if (lim.min[1] && !(std::isnan(ref.y) || ref.y < mine.y)) mine.y = ref.y;
                        if (lim.min[2] && !(std::isnan(ref.z) || ref.z < mine.z)) mine.z = ref.z;
                    }
                    ret.r = ToUnityQuaternion(mine);
                }
            }
            if (weight == 1.0f) {
                // weight = 1 时 slerp 的结果就是物理结果本身（取与默认旋转同半球的符号），省去 acos / sin
                if (Dot(b.defaultRotation, ret.r) < 0.0f) ret.r = { -ret.r.x, -ret.r.y, -ret.r.z, -ret.r.w };
            }
            else {
                ret.r = Slerp(b.defaultRotation, ret.r, weight);
            }
            return ret;
        }

        // CalcDynamicSlide：子骨骼相对本骨骼的位移，按子骨骼的限制（毫米）夹紧，再按 weight 从默认偏移插值
        AffineTx CalcSlide(const DynamicBone& b, const DynamicBone& c, float weight) {
            AffineTx local = Mul(Inverse(b.selfTx), c.selfTx);
            if (c.limit.useLimit == 1) {
                const Float3 base = c.localTx.t;
                Float3 d = local.t - base;
                const Float3 hi = c.limit.positive * 0.001f;
                const Float3 lo = c.limit.negative * 0.001f;
                auto clamp = [](float v, float l, float h) {
                    if (std::isnan(v) || h < v) v = h;
                    if (std::isnan(v) || v < l) v = l;
                    return v;
                };
                d = { clamp(d.x, lo.x, hi.x), clamp(d.y, lo.y, hi.y), clamp(d.z, lo.z, hi.z) };
                local.t = base + d;
            }
            const Float3 t = Lerp(c.localTx.t, local.t, weight);
            return Mul(b.selfTx, AffineTx{ t, local.r });
        }

        // ProcessChainBoneCollider：本深度每段环链连线与身体碰撞，返回下一深度的起始下标
        int ChainCollider(Frame& f, int depth, int start) {
            if (start >= f.chainCount || f.chains[start].depth != depth) return start;
            const ManageData& m = *f.manage;
            for (int i = start;; ++i) {
                if (i >= f.chainCount) return start;
                ChainBone& ch = f.chains[i];
                if (ch.depth != depth) return i;
                const int ia = ch.dynamicBoneIndex;
                const int ib = ch.dynamicBoneIndex + ch.chainOffsetIndex;
                if (!ValidIndex(f, ia) || !ValidIndex(f, ib)) continue;
                DynamicBone& a = f.bones[ia];
                if (!a.active) continue;
                DynamicBone& b = f.bones[ib];
                if (!b.active) continue;

                Float3 cancelA = RootCancel(f.hips.t, m, a.rootWeight);
                Float3 cancelB = RootCancel(f.hips.t, m, b.rootWeight);
                if (f.isCmmn) {
                    ScaleCollider(ch.collider, f.invScale);
                    cancelA = cancelA * f.invScale;
                    cancelB = cancelB * f.invScale;
                }
                AffineTx txA{ a.selfTx.t + cancelA, a.selfTx.r };
                AffineTx txB{ b.selfTx.t + cancelB, b.selfTx.r };
                Collision::UpdateCollider(&ch.collider, txA.t, txB.t, a.selfTx.r);
                AffineTx hips = f.hips;
                Collision::Chain(f.statics, &ch, &txA, &txB, f.bones, &a, &b, f.manage, &hips, f.seated, f.isCmmn, f.invScale);
                txA.t -= cancelA;
                txB.t -= cancelB;
                if (f.isCmmn) ScaleCollider(ch.collider, f.heightScale);
                a.selfTx = txA;
                b.selfTx = txB;
                if (i + 1 == f.chainCount) return f.chainCount;
            }
        }

        // GetChainLoopLength
        float LoopLength(const Float3* p, int n, bool around) {
            float length = 0.0f;
            for (int i = 0; i < n; ++i) {
                Float3 d;
                if (i + 1 < n) d = p[i] - p[i + 1];
                else if (around) d = p[i] - p[0];
                else continue;
                length += std::sqrt(d.y * d.y + d.x * d.x + d.z * d.z);
            }
            return length;
        }

        // ProcessChainBoneSmoothing：对一圈（around）环链做拉普拉斯平滑，周长变短时按质心放大回原周长，
        // 本步有碰撞的连线两端保持原位。返回是否做了平滑。
        bool ChainSmoothing(Frame& f, int depth, int start) {
            if (start >= f.chainCount) return false;
            const ChainBone& first = f.chains[start];
            if (first.depth != depth || !first.around || first.smoothing < 1e-5f) return false;

            std::array<Float3, kMaxChainPoints> original{};
            std::array<Float3, kMaxChainPoints> smooth{};
            int n = 0;
            int last = start;
            bool endedByDepth = false;
            for (int i = start; i < f.chainCount && n < kMaxChainPoints; ++i) {
                const ChainBone& ch = f.chains[i];
                if (!ValidIndex(f, ch.dynamicBoneIndex)) break;
                const DynamicBone& a = f.bones[ch.dynamicBoneIndex];
                if (!a.active) break;  // 原版遇到未启用的骨骼后不再收集，也不追加末端
                original[n++] = a.selfTx.t;
                last = i;
                if (i + 1 >= f.chainCount || f.chains[i + 1].depth != depth) {
                    endedByDepth = true;
                    break;
                }
            }
            if (endedByDepth && !f.chains[last].around && n < kMaxChainPoints) {
                const int tail = f.chains[last].dynamicBoneIndex + f.chains[last].chainOffsetIndex;
                if (ValidIndex(f, tail) && f.bones[tail].active) original[n++] = f.bones[tail].selfTx.t;
            }

            const bool around = first.around != 0;
            // 平滑是每步的松弛：每步保留 (1 − smoothing) 的偏差，小步长时按比例换算
            const float s = f.continuous ? 1.0f - KeepPerStep(1.0f - Clamp01(first.smoothing), f.fraction) : first.smoothing;
            for (int k = 1; k <= n; ++k) {
                const int cur = k - 1;
                int prev = k - 2;
                if (prev < 0) prev = around ? n - 1 : k;
                int next = k;
                if (next >= n) next = around ? 0 : prev;
                if (prev >= n) prev = cur;
                const Float3 p = original[cur];
                const Float3 a = original[prev] - p;
                const Float3 b = original[next] - p;
                smooth[cur] = { p.x + s * (a.x + b.x) * 0.5f, p.y + s * (a.y + b.y) * 0.5f, p.z + s * (b.z + a.z) * 0.5f };
            }

            const float length = LoopLength(smooth.data(), n, around);
            if (length < first.initialLoopLength && n > 0) {
                Float3 sum{ 0.0f, 0.0f, 0.0f };
                for (int k = 0; k < n; ++k) sum = sum + smooth[k];
                const float count = static_cast<float>(n);
                const Float3 center{ sum.x / count, sum.y / count, sum.z / count };
                const float scale = first.initialLoopLength / length;
                for (int k = 0; k < n; ++k) smooth[k] = (smooth[k] - center) * scale + center;
            }

            // 本步有碰撞的连线：两端保持碰撞后的位置
            for (int i = start, j = 0; i < f.chainCount; ++i, ++j) {
                const ChainBone& ch = f.chains[i];
                if (ch.collision.hitCheckCount != 0) {
                    int k = j + 1;
                    if (n <= j + 1) k = ch.around ? 0 : j;
                    if (k < n) smooth[k] = original[k];
                    if (j < n) smooth[j] = original[j];
                }
                if (i + 1 >= f.chainCount || f.chains[i + 1].depth != depth) break;
            }

            // 写回
            int i = start;
            for (int j = 0;; ++i, ++j) {
                if (i >= f.chainCount) return true;
                const ChainBone& ch = f.chains[i];
                if (ValidIndex(f, ch.dynamicBoneIndex) && j < n) f.bones[ch.dynamicBoneIndex].selfTx.t = smooth[j];
                if (i + 1 >= f.chainCount || f.chains[i + 1].depth != depth) break;
            }
            const ChainBone& tailChain = f.chains[i];
            if (!tailChain.around) {
                const int tail = tailChain.dynamicBoneIndex + tailChain.chainOffsetIndex;
                const int k = (i - start) + 1;
                if (ValidIndex(f, tail) && k < n) f.bones[tail].selfTx.t = smooth[k];
            }
            return true;
        }

        // ProcessChainBone：连线碰撞 → 平滑 → 平滑生效时再做一次连线碰撞
        void ProcessChainBone(Frame& f, int depth, int& chainIndex) {
            const int next = ChainCollider(f, depth, chainIndex);
            if (ChainSmoothing(f, depth, chainIndex)) chainIndex = ChainCollider(f, depth, chainIndex);
            else chainIndex = next;
        }

        // ProcessDynamicBoneLayer：先处理下一深度的环链，再按位置计算本层骨骼的旋转 / 位移，
        // Swing 型把子骨骼放回“旋转 × localTx”（骨长由此保证）
        void Layer(Frame& f, int start, int length, float weight, int& chainIndex) {
            if (length <= 0 || start < 0 || start >= f.count) return;
            // weight 每步把旋转从物理结果向默认姿态混合，小步长时按比例换算（weight = 1 时不变）
            if (f.continuous && weight < 1.0f) weight = KeepPerStep(weight, f.fraction);
            if (chainIndex < f.chainCount) ProcessChainBone(f, f.bones[start].depth + 1, chainIndex);
            for (int j = start; j < start + length && j < f.count; ++j) {
                DynamicBone& b = f.bones[j];
                if (b.childIndex < 0 || !b.active || !ValidIndex(f, b.childIndex)) continue;
                DynamicBone& c = f.bones[b.childIndex];
                if (c.dynamicType == 0) {
                    const AffineTx tx = CalcSwing(f, b, weight);
                    c.selfTx = Mul(tx, c.localTx);
                    b.selfTx = tx;
                }
                else {
                    c.selfTx = CalcSlide(b, c, weight);
                }
            }
        }

        // 链根在根空间中的变换：动画父骨骼 × localTx；父句柄无效时取自身当前的全局变换
        AffineTx RootLocal(const Frame& f, DynamicBone& b) {
            tlsStage = "root";
            const AffineTx global = ParentValid(f, &b.parent) ? Mul(ParentGlobal(f, &b.parent), b.localTx) : DrivenGlobal(f, &b.driven);
            return Mul(f.invRoot, global);
        }

        // 连续模式里 Slide 型子骨骼的一个子步（游戏每步规则的分数步，见 FractionalPower）。回正（拉向骨骼轴上的目标点，
        // pendulum 在默认位置附近削弱，与 StiffnessPendulum 相同）、下坠、风按本子步常数处理。
        // 返回 false 表示不适用（没有副作用），调用方改走连续模型。
        bool SlideSubstep(Frame& f, const DynamicBone& b, const DynamicBone& c, const AffineTx& self, Float3 D, Float3 p, float pull,
                          float spring, float power, float massStep, const Quat& slideRotation, float addY, float addZ, Float3& d,
                          Float3& next) {
            const Float3 target = Transform(self, c.boneAxis * c.boneLength);
            float weaken = 0.0f;
            if (c.pendulum > kEpsilon && c.pendulumRange > kEpsilon) {
                float distance = Length(D - p) * 10.0f;
                if (!std::isnan(c.pendulumRange) && c.pendulumRange <= distance) distance = c.pendulumRange;
                weaken = (1.0f - distance / c.pendulumRange) * c.pendulum;
            }
            const float stiff = c.stiffness - weaken;
            const double K = static_cast<double>(pull) + static_cast<double>(stiff);
            FractionalStep& fs = f.slideSteps[b.childIndex];
            if (!FractionalPower(fs, static_cast<double>(kDampFactor) * kStep * power, K, spring, f.fraction)) return false;
            Float3 external{ 0.0f, -massStep, 0.0f };
            if (b.useWindGlobalForce) external = external + Rotate(f.invRoot.r, WindAt(f, self.t) * c.wind);
            // 平衡位置 p*：pull·(D − p*) + stiff·(target − p*) + external = 0
            const Float3 eq = (D * pull + target * stiff + external) * static_cast<float>(1.0 / K);
            const Float3 z = p - eq;
            const Float3 v = b.childSpeed;  // 上一步位移（游戏的“速度”）
            Float3 dp = eq + z * fs.m11 + v * fs.m12 - p;
            Float3 v1 = z * fs.m21 + v * fs.m22;
            if (b.dynamicType == 1 && (addY != 0.0f || addZ != 0.0f)) {
                // 位移按子步本身的长度耦合；速度每个子步耦合 fraction 份（游戏每 1/60 秒一份）
                dp = Couple(dp, slideRotation, addY, addZ);
                v1 = Couple(v1, slideRotation, addY * f.fraction, addZ * f.fraction);
            }
            d = v1;
            next = p + dp;
            return true;
        }

        // ProcessDynamicBones 主循环里的一根骨骼：求本骨骼变换，积分子骨骼末端，座椅修正、旋转跟随、碰撞
        void ProcessBone(Frame& f, int index, float power) {
            DynamicBone& b = f.bones[index];
            if (!ValidIndex(f, b.childIndex)) return;
            const ManageData& m = *f.manage;
            // Slide 型的轴间耦合使用本骨骼更新前的旋转（原版在计算本骨骼变换之前取值）
            const Quat slideRotation = b.selfTx.r;
            const Float3 cancel = RootCancel(f.hips.t, m, b.rootWeight);

            if (b.parentIndex < 0) {
                // 链根：动画父骨骼 × localTx；父句柄无效时取自身当前的全局变换。连续模式下由调用方按子步插值给出
                AffineTx s = f.rootLocal ? f.rootLocal[index] : RootLocal(f, b);
                s.t -= cancel;
                b.selfTx = s;
                b.parentTx = s;
                if (f.isCmmn) b.selfTx.t = ScaleAround(b.selfTx.t, f.heightPos, f.invScale);
            }
            else if (ValidIndex(f, b.parentIndex)) {
                b.parentTx = Mul(f.bones[b.parentIndex].selfTx, b.localTx);
            }

            AffineTx self = b.selfTx;
            DynamicBone& c = f.bones[b.childIndex];
            if (f.isCmmn) c.selfTx.t = ScaleAround(c.selfTx.t, f.heightPos, f.invScale);
            AffineTx child = c.selfTx;
            const AffineTx childDefault = Mul(self, c.localTx);
            const float keep = 1.0f - c.damping;
            const float pull = keep * keep;
            float spring = c.spring;
            float addY = c.axisAddXToY;
            float addZ = c.axisAddXToZ;
            b.defaultRotation = self.r;

            if (!b.active) {
                b.childSpeed = { 0.0f, 0.0f, 0.0f };
                c.selfTx = { childDefault.t, child.r };
                b.selfTx = self;
                return;
            }

            const int prewarm = b.prewarmCount;
            float remaining = kStep;
            Float3 p = child.t;
            if (prewarm > 0) {
                // 预热（重置后）：从默认位置出发连续推进 prewarmCount × 0.5 步，稳定后提前结束
                b.prewarmCount = 0;
                b.childSpeed = { 0.0f, 0.0f, 0.0f };
                remaining = static_cast<float>(prewarm) * 0.5f * kStep;
                p = childDefault.t;
            }
            if (!(remaining > 0.0f)) return;
            const float massStep = c.mass * 0.01f;

            for (;;) {
                if (prewarm > 0) {
                    spring = 0.0f;
                    addY = 0.0f;
                    addZ = 0.0f;
                }
                const float dt = (std::isnan(remaining) || remaining > kStep) ? kStep : remaining;
                Float3 d, next;
                if (!f.continuous) {
                    // 力 = 拉回默认位置 + 回正 − 下坠 + 风 + 上一步位移 × spring
                    const Float3 back = (childDefault.t - p) * pull;
                    Float3 force = StiffnessPendulum(c.dynamicType, c.boneAxis, c.boneLength, self, p, childDefault.t,
                                                     c.stiffness, c.pendulum, c.pendulumRange) + back;
                    force.y = force.y - massStep;
                    if (b.useWindGlobalForce) force = force + Rotate(f.invRoot.r, WindAt(f, self.t) * c.wind);
                    force = b.childSpeed * spring + force;
                    if (b.dynamicType == 1) force = Couple(force, slideRotation, addY, addZ);
                    const float k = dt * kDampFactor;
                    d = { force.x * k * power, force.y * k * power, force.z * k * power };
                    next = d + p;
                }
                else if (c.dynamicType == 1 && f.slideSteps &&
                         SlideSubstep(f, b, c, self, childDefault.t, p, pull, spring, power, massStep, slideRotation, addY, addZ, d, next)) {
                    // Slide 型：游戏每步规则的分数步（失败时没有副作用，走下面的连续模型）
                }
                else {
                    // 连续模式：把回正、下坠、风视为本子步内不变的外力，精确积分弹簧-阻尼系统
                    const Coefficients& cf = f.coeffs[b.childIndex];
                    const bool isCloth = f.cloth && f.cloth[b.childIndex];
                    const float stiffScale = isCloth ? ClothMix(f.cloth[b.childIndex], kClothStiffnessShort, kClothStiffness) : 1.0f;
                    Float3 extra = StiffnessPendulum(c.dynamicType, c.boneAxis, c.boneLength, self, p, childDefault.t,
                                                     c.stiffness * stiffScale, c.pendulum * stiffScale, c.pendulumRange);
                    extra.y = extra.y - massStep;
                    if (b.useWindGlobalForce) extra = extra + Rotate(f.invRoot.r, WindAt(f, self.t) * c.wind);
                    Float3 g = extra * cf.G;
                    float relDy = 0.0f, relH = 0.0f;  // 防上翻的竖直跟随用：本子步 D 的竖直位移、子步长（没有上一子步的 D 时为 0）
                    if (f.clothDyn && isCloth) {
                        ClothDynamics& cd = *f.clothDyn;
                        const auto ci = static_cast<std::size_t>(b.childIndex);
                        // 相对阻尼：Ḋ ≈ (本子步 D − 上一子步 D) / h，γ·β·Ḋ 当子步内的常加速度（D 子步内不变的闭式解照旧）
                        const float h = f.fraction * kStep;
                        const bool have = cd.prevValid[ci] != 0;
                        const Float3 dD = childDefault.t - cd.prevD[ci];
                        cd.prevD[ci] = childDefault.t;
                        cd.prevValid[ci] = 1;
                        const float beta = (std::max)(cd.skirt[ci] ? kClothRelativeDamping * ClothMix(f.cloth[b.childIndex], 1.0f, 0.0f) : 0.0f, kClothFollow);
                        if (have && h > 0.0f && beta > 0.0f) g = g + dD * static_cast<float>(cf.gamma * beta / h);
                        if (have && h > 0.0f) { relDy = dD.y; relH = h; }
                        if (cd.spinRate != 0.0f) {
                            // 转身离心：根空间水平方向（物理空间与根空间只差平移 cancel）
                            Float3 r = p + cancel - f.hips.t;
                            r.y = 0.0f;
                            Float3 a = r * (kClothSpin * kClothSpinScale * cd.spinRate * cd.spinRate);
                            const float len = Length(a);
                            if (len > kClothSpinMax) a = a * (kClothSpinMax / len);
                            g = g + a;
                        }
                    }
                    const Float3 x0 = p - childDefault.t;
                    const Float3 v0 = b.childSpeed * (1.0f / kStep);  // childSpeed 存“每步位移”，换成米/秒
                    Float3 x = x0 * cf.a11 + v0 * cf.a12 + g * cf.b1;
                    Float3 v = x0 * cf.a21 + v0 * cf.a22 + g * cf.b2;
                    if (f.coeffsY && isCloth) {
                        // 防上翻：竖直分量用自己的系数和竖直的跟随（见 kClothFrequency 处的说明）
                        const Coefficients& cy = f.coeffsY[b.childIndex];
                        float gy = extra.y * cy.G;
                        if (relH > 0.0f) gy += relDy * static_cast<float>(cy.gamma * kClothVertical / relH);
                        x.y = x0.y * cy.a11 + v0.y * cy.a12 + gy * cy.b1;
                        v.y = x0.y * cy.a21 + v0.y * cy.a22 + gy * cy.b2;
                    }
                    Float3 dp = childDefault.t + x - p;
                    if (b.dynamicType == 1 && (addY != 0.0f || addZ != 0.0f)) {
                        // 位移按子步本身的长度耦合；速度每个子步耦合 fraction 份（游戏每 1/60 秒一份）
                        dp = Couple(dp, slideRotation, addY, addZ);
                        v = Couple(v, slideRotation, addY * f.fraction, addZ * f.fraction);
                    }
                    d = v * kStep;
                    next = p + dp;
                }

                if (f.seated && b.seatDynamicCorrection > kEpsilon) {
                    const Float3 target = SeatedTarget(f, self, childDefault, AffineTx{ next, child.r }, f.invRoot, cancel);
                    const float w = f.continuous ? 1.0f - KeepPerStep(1.0f - Clamp01(b.seatDynamicCorrection), f.fraction)
                                                 : b.seatDynamicCorrection;
                    next = { w * (target.x - next.x) + next.x, w * (target.y - next.y) + next.y, w * (target.z - next.z) + next.z };
                }

                if (c.dynamicType == 0) {
                    // 旋转跟随：本骨骼转向新的末端位置
                    const Float3 from = Rotate(self.r, c.boneAxis);
                    self.r = Mul(FromToRotation(from, next - self.t), b.defaultRotation);
                }
                // 速度取碰撞前的位移（游戏的调校：贴着身体时仍保留朝内的速度）
                b.childSpeed = d;
                remaining -= kStep;

                if (c.dynamicType == 0) next = UpdateSpringPosition(self.t, next, c.boneLength);

                // 碰撞在“加回根运动抵消量”的空间里进行
                Float3 offset = cancel;
                if (f.isCmmn) {
                    ScaleCollider(c.collider, f.invScale);
                    offset = cancel * f.invScale;
                }
                AffineTx selfC{ self.t + offset, self.r };
                AffineTx childC{ next + offset, child.r };
                Collision::UpdateCollider(&c.collider, childC.t, selfC.t, self.r);
                Collision::Dynamic(f.statics, &c, f.seated, &selfC, &childC);
                self.t = selfC.t - offset;
                next = childC.t - offset;
                if (f.isCmmn) ScaleCollider(c.collider, f.heightScale);

                c.selfTx = { next, childC.r };
                b.selfTx = self;

                if (prewarm > 0) {
                    EnqueueCached(b.cachedTransform, c.selfTx.t);
                    if (IsAlreadyStable(b.cachedTransform)) break;
                }
                if (remaining <= 0.0f) break;
                p = next;
                child.r = childC.r;
            }
        }

        // 身高修正：本步开始时各骨骼位置按 1/heightScale 缩放进修正空间，这里放大回去（与原版输出阶段相同）
        void ScaleBackBones(Frame& f) {
            if (!f.isCmmn) return;
            for (int i = 0; i < f.count; ++i) {
                DynamicBone& b = f.bones[i];
                if (!b.active || b.childIndex < 0 || !ValidIndex(f, b.childIndex)) continue;
                if (b.parentIndex < 0) b.selfTx.t = ScaleAround(b.selfTx.t, f.heightPos, f.heightScale);
                DynamicBone& c = f.bones[b.childIndex];
                c.selfTx.t = ScaleAround(c.selfTx.t, f.heightPos, f.heightScale);
            }
        }

        // ProcessStaticBones 把身体碰撞体缩放到了身高修正空间，每帧结束时放大回去（与原版相同）
        void ScaleBackStatics(Frame& f) {
            if (!f.isCmmn || !f.statics || !f.statics->ptr) return;
            for (int i = 0; i < f.statics->length; ++i) {
                auto& collider = *reinterpret_cast<Collider*>(f.statics->ptr + static_cast<std::size_t>(i) * L.staticSize);
                ScaleCollider(collider, f.heightScale);
            }
        }

        // 输出：Swing 写本骨骼旋转，Slide 写子骨骼位置；modelingPoseWeight 向建模姿态混合
        void WriteOutputs(Frame& f, float modelingWeight) {
            tlsStage = "output";
            const ManageData& m = *f.manage;
            for (int i = 0; i < f.count; ++i) {
                DynamicBone& b = f.bones[i];
                if (!b.active || b.childIndex < 0 || !ValidIndex(f, b.childIndex)) continue;
                DynamicBone& c = f.bones[b.childIndex];
                if (c.dynamicType == 0) {
                    const AffineTx global = Mul(f.root, b.selfTx);
                    SetRotation(f, &b.driven, global.r);
                    if (modelingWeight > kEpsilon) {
                        const Quat local = GetLocalRotation(f, &b.driven);
                        SetLocalRotation(f, &b.driven, Slerp(local, b.modelingLocalTx.r, modelingWeight));
                    }
                }
                else {
                    const Float3 cancel = RootCancel(f.hips.t, m, b.rootWeight);
                    const AffineTx global = Mul(f.root, AffineTx{ c.selfTx.t + cancel, c.selfTx.r });
                    SetPosition(f, &c.driven, global.t);
                    if (modelingWeight > kEpsilon) {
                        const Float3 local = GetLocalPosition(f, &c.driven);
                        SetLocalPosition(f, &c.driven, Lerp(local, c.modelingLocalTx.t, modelingWeight));
                    }
                }
            }
        }

        // 一步物理（不含输出）：主循环 + 分层处理，结束时骨骼位置已回到未缩放空间
        void Step(Frame& f) {
            if (!f.bones || f.count <= 0) return;
            const ManageData& m = *f.manage;
            const float weight = m.weight;
            const float power = m.swingPowerWeight;

            if (f.isCmmn) {
                for (int i = 0; i < f.chainCount; ++i) f.chains[i].initialLoopLength = f.invScale * f.chains[i].initialLoopLength;
            }

            int layerStart = 0;
            int chainIndex = 0;
            int depth = f.bones[0].depth;
            for (int i = 0; i < f.count; ++i) {
                DynamicBone& b = f.bones[i];
                if (b.depth != depth) {
                    Layer(f, layerStart, i - layerStart, weight, chainIndex);
                    layerStart = i;
                }
                depth = b.depth;
                if (b.childIndex < 0) continue;
                ProcessBone(f, i, power);
            }
            Layer(f, layerStart, f.count - layerStart, weight, chainIndex);

            if (f.isCmmn) {
                for (int i = 0; i < f.chainCount; ++i) f.chains[i].initialLoopLength = f.heightScale * f.chains[i].initialLoopLength;
            }
            ScaleBackBones(f);
        }

        // ActorAnimationSwingJobSkeleton.ProcessDynamicBones 的复刻：推进一步（1/60 秒）并输出（连续模式重置时的起点）
        void StepPort(Frame& f) {
            if (!f.bones || f.count <= 0) return;
            Step(f);
            ScaleBackStatics(f);
            WriteOutputs(f, f.manage->modelingPoseWeight);
        }

        // ---------------------------------------------------------------- 连续模式：每帧按真实时间推进
        struct ActorState {
            int count = 0;
            bool valid = false;
            std::chrono::steady_clock::time_point lastUsed{};
            std::vector<AffineTx> rootLocal;    // 上一帧各链根（根空间）
            Float3 hips{};                      // 上一帧 hips 位置（根运动抵消用）
            std::vector<std::uint8_t> statics;  // 上一帧身体碰撞体（身高修正空间）
            int staticCount = 0;
            std::vector<Coefficients> coeffs;   // 按子骨骼下标
            std::vector<Coefficients> coeffsY;  // 衣物链竖直分量（按子骨骼下标，见 kClothVertical）
            std::vector<FractionalStep> slideSteps;  // 按子骨骼下标：Slide 型分数步的缓存
            Float3 bodyVelocity{};              // hips 的速度（米/秒，加速度上限以内的部分），见 LimitBodyAcceleration
            Float3 hipsLow{};                   // 长链跟随：hips 位置的低通（只用水平分量）
            std::vector<std::uint8_t> longChain;  // 按骨骼下标，见 MarkLongChains
            std::vector<Float3> fick;             // 按骨骼下标：长链保方向限制上一步的结果 (有效, y, z)，见 CalcSwing
            std::vector<std::uint8_t> cloth;      // 按骨骼下标：衣物链（含链根）非 0，值见 ClothMix，见 MarkClothChains
            ClothDynamics clothDyn;
        };

        // 衣物链：第一节子骨的碰撞掩码不含头发组（−1 = 全部，也算头发）、全部是 Swing 型；整条链（含链根）标 255，
        // UpdateClothHang 再按垂挂系数改写
        void MarkClothChains(const Frame& f, std::vector<std::uint8_t>& out) {
            out.assign(static_cast<std::size_t>(f.count), 0);
            std::array<int, 64> seq{};
            for (int r = 0; r < f.count; ++r) {
                const DynamicBone& rb = f.bones[r];
                if (rb.parentIndex >= 0 || !ValidIndex(f, rb.childIndex)) continue;
                const std::int32_t mask = f.bones[rb.childIndex].collider.collisionMask;
                if (mask & kHairMask) continue;
                int n = 0;
                bool swing = true;
                for (int k = rb.childIndex; ValidIndex(f, k) && n < static_cast<int>(seq.size()); k = f.bones[k].childIndex) {
                    seq[n++] = k;
                    swing = swing && f.bones[k].dynamicType == 0;
                }
                if (!swing) continue;
                out[static_cast<std::size_t>(r)] = 255;
                for (int i = 0; i < n; ++i) out[static_cast<std::size_t>(seq[i])] = 255;
            }
        }

        // 按骨架建衣物链表（骨数变化时）：每条链的子骨、链长、静止梢偏移；被参考限制（referenceLimit 任一轴开、
        // boneIndex 有效）连起来的衣物链并成一组（多层裙：有一层垂着，整组按垂着算）
        void BuildClothChains(const Frame& f, const std::vector<std::uint8_t>& marks, ClothDynamics& cd) {
            const auto n = static_cast<std::size_t>(f.count);
            cd.chains.clear();
            cd.members.clear();
            cd.skirt.assign(n, 0);
            cd.prevD.assign(n, Float3{});
            cd.prevValid.assign(n, 0);
            std::vector<int> chainOf(n, -1);
            // 同掩码的衣物链条数：腰侧小件、垂带这类零散的短 Skirt 件不算整圈裙摆
            std::unordered_map<std::int32_t, int> maskCount;
            for (int r = 0; r < f.count; ++r) {
                const DynamicBone& rb = f.bones[r];
                if (rb.parentIndex >= 0 || !ValidIndex(f, rb.childIndex) || !marks[static_cast<std::size_t>(r)]) continue;
                ++maskCount[f.bones[rb.childIndex].collider.collisionMask];
            }
            for (int r = 0; r < f.count; ++r) {
                const DynamicBone& rb = f.bones[r];
                if (rb.parentIndex >= 0 || !ValidIndex(f, rb.childIndex) || !marks[static_cast<std::size_t>(r)]) continue;
                ClothChain ch;
                ch.root = r;
                ch.first = static_cast<int>(cd.members.size());
                const auto id = static_cast<int>(cd.chains.size());
                const std::int32_t mask = f.bones[rb.childIndex].collider.collisionMask;
                const std::uint8_t skirt = (mask & 0x7) && maskCount[mask] >= 6 ? 1 : 0;
                Quat q = Identity();
                chainOf[static_cast<std::size_t>(r)] = id;
                for (int k = rb.childIndex; ValidIndex(f, k) && ch.count < 64; k = f.bones[k].childIndex) {
                    cd.members.push_back(k);
                    ++ch.count;
                    ch.length += f.bones[k].boneLength;
                    ch.rest = ch.rest + Rotate(q, f.bones[k].localTx.t);
                    q = Mul(q, f.bones[k].localTx.r);
                    chainOf[static_cast<std::size_t>(k)] = id;
                    cd.skirt[static_cast<std::size_t>(k)] = skirt;
                }
                ch.group = id;
                cd.chains.push_back(ch);
            }
            // 并查集（链下标）
            const auto find = [&](int x) {
                while (cd.chains[static_cast<std::size_t>(x)].group != x) {
                    auto& g = cd.chains[static_cast<std::size_t>(x)].group;
                    g = cd.chains[static_cast<std::size_t>(g)].group;
                    x = g;
                }
                return x;
            };
            for (int i = 0; i < f.count; ++i) {
                const ReferenceLimitInfo& lim = f.bones[i].referenceLimit;
                const int j = lim.boneIndex;
                if (!(lim.min[0] || lim.min[1] || lim.min[2] || lim.max[0] || lim.max[1] || lim.max[2])) continue;
                if (j < 0 || !ValidIndex(f, j)) continue;
                const int a = chainOf[static_cast<std::size_t>(i)], b = chainOf[static_cast<std::size_t>(j)];
                if (a < 0 || b < 0) continue;
                const int ra = find(a), rb = find(b);
                if (ra != rb) cd.chains[static_cast<std::size_t>(rb)].group = ra;
            }
            for (int i = 0; i < static_cast<int>(cd.chains.size()); ++i) cd.chains[static_cast<std::size_t>(i)].group = find(i);
            cd.drop.assign(cd.chains.size(), 0.0f);
            cd.hang.assign(cd.chains.size(), 0.0f);
            cd.built = true;
        }

        // 垂挂系数 → 软度码：drop = 静止梢偏移经链根当前旋转后的 −y（< 0 记 0），按 alpha 做指数平均（first = 直接取瞬时值）；
        // c = drop / 链长，组内取最大；k = sat((c − c0) / (c1 − c0))，码 = 1 + round(254·k)。码不变时 UpdatePoles 不重算（倍数没变）
        void UpdateClothHang(ClothDynamics& cd, const AffineTx* roots, float alpha, bool first, std::vector<std::uint8_t>& marks) {
            const std::size_t n = cd.chains.size();
            for (std::size_t i = 0; i < n; ++i) {
                const ClothChain& ch = cd.chains[i];
                float d = -Rotate(roots[ch.root].r, ch.rest).y;
                d = d > 0.0f ? d : 0.0f;
                if (first) cd.drop[i] = d;
                else cd.drop[i] += (d - cd.drop[i]) * alpha;
                const float c = ch.length > 1e-6f ? cd.drop[i] / ch.length : 0.0f;
                cd.hang[i] = c > 1.0f ? 1.0f : c;
            }
            for (std::size_t i = 0; i < n; ++i) cd.hang[static_cast<std::size_t>(cd.chains[i].group)] =
                (std::max)(cd.hang[static_cast<std::size_t>(cd.chains[i].group)], cd.hang[i]);
            for (std::size_t i = 0; i < n; ++i) {
                const ClothChain& ch = cd.chains[i];
                float k = (cd.hang[static_cast<std::size_t>(ch.group)] - kClothHangC0) / (kClothHangC1 - kClothHangC0);
                k = k < 0.0f || std::isnan(k) ? 0.0f : (k > 1.0f ? 1.0f : k);
                const auto code = static_cast<std::uint8_t>(1 + std::lround(k * 254.0f));
                marks[static_cast<std::size_t>(ch.root)] = code;
                for (int m = ch.first; m < ch.first + ch.count; ++m) marks[static_cast<std::size_t>(cd.members[static_cast<std::size_t>(m)])] = code;
            }
        }

        // 长链（≥ kLongChainSegments 段、全部是 Swing 型）的子骨骼标 1
        void MarkLongChains(const Frame& f, std::vector<std::uint8_t>& out) {
            out.assign(static_cast<std::size_t>(f.count), 0);
            std::array<int, 64> seq{};
            for (int r = 0; r < f.count; ++r) {
                const DynamicBone& rb = f.bones[r];
                if (rb.parentIndex >= 0 || !ValidIndex(f, rb.childIndex)) continue;
                int n = 0;
                bool swing = true;
                for (int k = rb.childIndex; ValidIndex(f, k) && n < static_cast<int>(seq.size()); k = f.bones[k].childIndex) {
                    seq[n++] = k;
                    swing = swing && f.bones[k].dynamicType == 0;
                }
                if (!swing || n < kLongChainSegments) continue;
                for (int i = 0; i < n; ++i) out[static_cast<std::size_t>(seq[i])] = 1;
            }
        }

        // 长链跟随：本子步 hips 低通的水平位移带着长链的质点走（物理空间：质点移动 W ⊙ e，
        // RootCancel 会再带上 (1 − W) ⊙ e，合计在根空间平移 e）
        void FollowLongChains(Frame& f, ActorState& st, Float3 hips, float h) {
            const float a = 1.0f - std::exp(-h / kLongChainFollowTau);
            const Float3 low{ st.hipsLow.x + (hips.x - st.hipsLow.x) * a, hips.y, st.hipsLow.z + (hips.z - st.hipsLow.z) * a };
            const Float3 e{ low.x - st.hipsLow.x, 0.0f, low.z - st.hipsLow.z };
            st.hipsLow = low;
            if (st.longChain.size() != static_cast<std::size_t>(f.count)) return;
            const ManageData& m = *f.manage;
            const bool skipCloth = st.cloth.size() == st.longChain.size();  // 衣物链不做（压掉持续运动里的摆动）
            for (int i = 0; i < f.count; ++i) {
                if (!st.longChain[static_cast<std::size_t>(i)]) continue;
                if (skipCloth && st.cloth[static_cast<std::size_t>(i)]) continue;
                DynamicBone& b = f.bones[i];
                if (b.parentIndex < 0 || !ValidIndex(f, b.parentIndex)) continue;
                const float w = m.rootWeight * m.rootHorizontalWeight * f.bones[b.parentIndex].rootWeight;
                b.selfTx.t += Float3{ e.x * w, 0.0f, e.z * w };
            }
        }

        std::mutex actorMutex;
        std::unordered_map<const void*, ActorState> actors;
        std::chrono::steady_clock::time_point lastActorCleanup{};

        ActorState& AcquireActor(const void* key) {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard lock(actorMutex);
            if (now - lastActorCleanup > std::chrono::seconds(30)) {
                lastActorCleanup = now;
                for (auto it = actors.begin(); it != actors.end();) {
                    if (now - it->second.lastUsed > std::chrono::seconds(30)) it = actors.erase(it);
                    else ++it;
                }
            }
            return actors[key];
        }

        struct Scratch {
            std::vector<AffineTx> current;
            std::vector<AffineTx> interpolated;
            std::vector<std::uint8_t> staticsNow;
            std::vector<std::uint8_t> staticsStep;
        };
        thread_local Scratch scratch;

        // 两帧之间的身体碰撞体：位置线性插值，平面法线插值后归一化；类型不同时取本帧
        void LerpStatics(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& from, const std::vector<std::uint8_t>& to,
                         int count, float t) {
            for (int i = 0; i < count; ++i) {
                const std::size_t offset = static_cast<std::size_t>(i) * L.staticSize;
                auto& c = *reinterpret_cast<Collider*>(out.data() + offset);
                const auto& a = *reinterpret_cast<const Collider*>(from.data() + offset);
                const auto& b = *reinterpret_cast<const Collider*>(to.data() + offset);
                std::memcpy(&c, &b, sizeof(Collider));
                if (a.type != b.type) continue;
                c.position = Lerp(a.position, b.position, t);
                c.fastHitPosition = Lerp(a.fastHitPosition, b.fastHitPosition, t);
                if (b.type == 3) {
                    const Float3 n = Lerp(a.subPosition, b.subPosition, t);
                    const float len = Length(n);
                    c.subPosition = len > 1e-6f ? n * (1.0f / len) : b.subPosition;
                }
                else {
                    c.subPosition = Lerp(a.subPosition, b.subPosition, t);
                }
            }
        }

        // ---------------------------------------------------------------- 动作瞬移（见 kPopAcceleration）
        // 碰撞体整体平移（平面：subPosition 是法线，偏移 floatA 随平移改变）
        void ShiftCollider(Collider& c, Float3 e) {
            c.fastHitPosition += e;
            c.position += e;
            if (c.type == 3) c.floatA += Dot(c.subPosition, e);
            else c.subPosition += e;
        }

        // 本帧 hips 位移 delta 中超出加速度上限 aMax、要按刚体平移处理的部分；同时更新 hips 的速度（只记上限以内的部分）
        Float3 LimitBodyAcceleration(ActorState& st, Float3 delta, float dt, float aMax) {
            const Float3 v = delta * (1.0f / dt);
            if (!(aMax > 0.0f)) {
                st.bodyVelocity = v;
                return {};
            }
            Float3 dv = v - st.bodyVelocity;
            const float limit = aMax * dt;
            const float len = Length(dv);
            if (len > limit) dv = dv * (limit / len);
            st.bodyVelocity += dv;
            return delta - st.bodyVelocity * dt;
        }

        // 把上一帧的状态在根空间里平移 e：头发质点、子步插值的起点（hips、链根、身体碰撞体）、碰撞记忆。
        // 质点在物理空间只需移动 W ⊙ e（RootCancel 会再带上 (1 − W) ⊙ e），合计在根空间刚体平移 e。
        void ShiftPreviousState(Frame& f, ActorState& st, Collision::Memory* memory, Float3 e) {
            const ManageData& m = *f.manage;
            for (int i = 0; i < f.count; ++i) {
                DynamicBone& b = f.bones[i];
                if (b.parentIndex < 0 || !ValidIndex(f, b.parentIndex)) continue;
                const float w = m.rootWeight * f.bones[b.parentIndex].rootWeight;
                b.selfTx.t += Float3{ e.x * w * m.rootHorizontalWeight, e.y * w * m.rootVerticalWeight, e.z * w * m.rootHorizontalWeight };
            }
            st.hips += e;
            for (int i = 0; i < f.count && i < static_cast<int>(st.rootLocal.size()); ++i) {
                const DynamicBone& b = f.bones[i];
                if (b.parentIndex < 0 && ValidIndex(f, b.childIndex)) st.rootLocal[i].t += e;
            }
            // 身体碰撞体与碰撞记忆在身高修正空间
            const Float3 es = f.isCmmn ? e * f.invScale : e;
            for (int i = 0; i < st.staticCount; ++i) {
                ShiftCollider(*reinterpret_cast<Collider*>(st.statics.data() + static_cast<std::size_t>(i) * L.staticSize), es);
            }
            if (memory) {
                for (std::size_t i = 0; i < memory->bones.size(); ++i) {
                    if (i < memory->boneValid.size() && memory->boneValid[i]) ShiftCollider(memory->bones[i], es);
                }
                for (std::size_t i = 0; i < memory->chains.size(); ++i) {
                    if (i < memory->chainValid.size() && memory->chainValid[i]) ShiftCollider(memory->chains[i], es);
                }
                if (memory->staticsValid) {
                    for (auto& c : memory->statics) ShiftCollider(c, es);
                }
            }
            ++statPops;
        }

        // 连续模式的一帧：把本帧时长分成 n 个子步（每步不超过 1/120 秒），链根、hips、身体碰撞体在上一帧与本帧之间插值，
        // 每个子步按连续模型推进，帧末输出最新结果（不需要插值，也没有延迟）。
        // 重置 / 预热 / 首帧按游戏规则走一步，作为起点。
        void SolveContinuous(Frame& f, float dt, Collision::Memory* memory, Collision::Mode mode) {
            ActorState& st = AcquireActor(f.bones);
            const auto now = std::chrono::steady_clock::now();
            bool reset = !st.valid || st.count != f.count || now - st.lastUsed > kStateTimeout;
            st.lastUsed = now;
            // 预热：游戏重置时给所有骨骼设 prewarmCount，但只有启用且有子骨骼的骨骼会消耗它（末端骨骼的值一直保留），
            // 所以只看这些骨骼
            for (int i = 0; i < f.count && !reset; ++i) {
                const DynamicBone& b = f.bones[i];
                if (b.prewarmCount > 0 && b.active && ValidIndex(f, b.childIndex)) reset = true;
            }

            // 本帧各链根（根空间）与身体碰撞体（每帧只读一次动画流）
            auto& current = scratch.current;
            current.assign(static_cast<std::size_t>(f.count), AffineTx{ {}, Identity() });
            for (int i = 0; i < f.count; ++i) {
                DynamicBone& b = f.bones[i];
                if (b.parentIndex < 0 && ValidIndex(f, b.childIndex)) current[i] = f.inputRoots ? f.inputRoots[i] : RootLocal(f, b);
            }
            const int staticCount = f.statics && f.statics->ptr && f.statics->length > 0 ? f.statics->length : 0;
            auto& staticsNow = scratch.staticsNow;
            if (staticCount) staticsNow.assign(f.statics->ptr, f.statics->ptr + static_cast<std::size_t>(staticCount) * L.staticSize);
            else staticsNow.clear();

            const auto remember = [&] {
                st.rootLocal = current;
                st.hips = f.hips.t;
                st.statics = staticsNow;
                st.staticCount = staticCount;
                st.count = f.count;
                st.valid = true;
            };

            if (reset || st.longChain.size() != static_cast<std::size_t>(f.count)) MarkLongChains(f, st.longChain);
            // 衣物：垂挂系数每帧按指数平均更新（重置时平均保留，骨架变化时从瞬时值开始）
            const float dropAlpha = (dt > 0.0f && dt < 1.0f) ? 1.0f - std::exp(-dt / kClothDropTau) : 0.0f;
            if (reset || st.cloth.size() != static_cast<std::size_t>(f.count)) {
                const bool rebuild = st.cloth.size() != static_cast<std::size_t>(f.count) || !st.clothDyn.built;
                MarkClothChains(f, st.cloth);
                if (rebuild) BuildClothChains(f, st.cloth, st.clothDyn);
                UpdateClothHang(st.clothDyn, current.data(), dropAlpha, rebuild, st.cloth);
            }
            else if (dt > 0.0f) {
                UpdateClothHang(st.clothDyn, current.data(), dropAlpha, false, st.cloth);
            }
            if (reset || st.fick.size() != static_cast<std::size_t>(f.count)) st.fick.assign(static_cast<std::size_t>(f.count), Float3{});
            if (reset) {
                ++statResets;
                st.bodyVelocity = {};
                st.hipsLow = f.hips.t;
                st.clothDyn.active = false;
                Frame g = f;
                g.rootLocal = current.data();
                Collision::Scope scope(f.skeleton, memory, mode, 1.0f);
                StepPort(g);
                remember();
                return;
            }
            if (!(dt > 0.0f)) {
                // 时间不走（暂停等）：不推进，按当前状态输出
                ScaleBackStatics(f);
                WriteOutputs(f, f.manage->modelingPoseWeight);
                remember();
                return;
            }

            bool teleport = Length(f.hips.t - st.hips) > kTeleportDistance;
            for (int i = 0; i < f.count && !teleport; ++i) {
                const DynamicBone& b = f.bones[i];
                if (b.parentIndex < 0 && ValidIndex(f, b.childIndex) && Length(current[i].t - st.rootLocal[i].t) > kTeleportDistance) {
                    teleport = true;
                }
            }
            if (teleport) {
                ++statTeleports;
                st.bodyVelocity = {};
                st.hipsLow = f.hips.t;
                std::fill(st.fick.begin(), st.fick.end(), Float3{});
            }
            else {
                // 动作瞬移：hips 位移超出加速度上限的部分按刚体平移处理，动力学只看到上限以内的部分
                const Float3 excess = LimitBodyAcceleration(st, f.hips.t - st.hips, dt, kPopAcceleration);
                if (LengthSq(excess) > 1e-12f) ShiftPreviousState(f, st, memory, excess);
            }
            const bool lerpStatics = !teleport && staticCount == st.staticCount && st.statics.size() == staticsNow.size();

            const float simulated = (std::min)(dt, kMaxSubsteps * kMaxSubstep);
            int n = static_cast<int>(std::ceil(simulated / kMaxSubstep - 1e-3f));
            n = n < 1 ? 1 : (n > kMaxSubsteps ? kMaxSubsteps : n);
            const float h = simulated / static_cast<float>(n);
            const float fraction = h / kStep;

            // 子步长每帧都在变，状态转移每帧都要重算；同一套参数的骨骼（同一束头发通常相同）直接复用本帧已算好的结果
            st.coeffs.resize(static_cast<std::size_t>(f.count));
            st.slideSteps.resize(static_cast<std::size_t>(f.count));
            const float power = f.manage->swingPowerWeight;
            const bool cloth = st.cloth.size() == static_cast<std::size_t>(f.count);
            // 衣物：相对阻尼的上一子步状态（重置、瞬移时作废）与身体偏航角速度
            ClothDynamics& cdyn = st.clothDyn;
            const bool clothDynamics = cloth && cdyn.built && cdyn.prevValid.size() == static_cast<std::size_t>(f.count);
            if (clothDynamics) {
                if (!cdyn.active || teleport) std::fill(cdyn.prevValid.begin(), cdyn.prevValid.end(), std::uint8_t{ 0 });
                cdyn.active = true;
                // Ω_y：各衣物链根（根空间）本帧相对上一帧的旋转，旋转向量的竖直分量 / dt，求平均；瞬移帧为 0
                double sum = 0.0;
                int roots = 0;
                if (!teleport && st.rootLocal.size() == current.size()) {
                    for (const ClothChain& ch : cdyn.chains) {
                        Quat dq = Mul(current[ch.root].r, Inverse(st.rootLocal[ch.root].r));
                        if (dq.w < 0.0f) dq = { -dq.x, -dq.y, -dq.z, -dq.w };
                        const double s = std::sqrt(static_cast<double>(dq.x) * dq.x + static_cast<double>(dq.y) * dq.y + static_cast<double>(dq.z) * dq.z);
                        if (s > 1e-9) sum += 2.0 * std::atan2(s, static_cast<double>(dq.w)) * dq.y / s;
                        ++roots;
                    }
                }
                cdyn.spinRate = roots ? static_cast<float>(sum / roots / dt) : 0.0f;
            }
            else {
                cdyn.active = false;
            }
            if (cloth) st.coeffsY.resize(static_cast<std::size_t>(f.count));
            std::array<const Coefficients*, 8> recent{};
            std::size_t recentNext = 0;
            for (int i = 0; i < f.count; ++i) {
                const DynamicBone& b = f.bones[i];
                if (!ValidIndex(f, b.childIndex)) continue;
                const DynamicBone& c = f.bones[b.childIndex];
                Coefficients& cf = st.coeffs[b.childIndex];
                const std::uint8_t clothCode = cloth ? st.cloth[static_cast<std::size_t>(b.childIndex)] : 0;
                if (clothCode) {
                    const float styleF = (std::min)(ClothMix(clothCode, kClothFrequencyShort, kClothFrequency) * kClothTempo, 1.0f);
                    const float styleD = ClothMix(clothCode, kClothDampingShort, kClothDamping) * kClothDampingScale;
                    UpdatePoles(cf, c.damping, c.spring, power, styleF, styleD);
                    // 竖直分量：倍数按 kClothVertical 插回 1（游戏原样）
                    Coefficients& cy = st.coeffsY[b.childIndex];
                    UpdatePoles(cy, c.damping, c.spring, power, styleF + (1.0f - styleF) * kClothVertical, styleD + (1.0f - styleD) * kClothVertical);
                    if (cy.h != h) UpdateTransition(cy, h);
                }
                else {
                    UpdatePoles(cf, c.damping, c.spring, power);
                }
                if (cf.h == h) continue;
                const Coefficients* same = nullptr;
                for (const Coefficients* r : recent) {
                    if (r && r->K == cf.K && r->gamma == cf.gamma) {
                        same = r;
                        break;
                    }
                }
                if (same) {
                    cf.h = h;
                    cf.a11 = same->a11;
                    cf.a12 = same->a12;
                    cf.a21 = same->a21;
                    cf.a22 = same->a22;
                    cf.b1 = same->b1;
                    cf.b2 = same->b2;
                    continue;
                }
                UpdateTransition(cf, h);
                recent[recentNext] = &cf;
                recentNext = (recentNext + 1) % recent.size();
            }

            auto& interpolated = scratch.interpolated;
            interpolated = current;
            auto& staticsStep = scratch.staticsStep;
            staticsStep = staticsNow;
            UnsafeListHead stepList{ staticsStep.data(), staticCount, staticCount };
            const float startTime = f.time - dt;

            for (int i = 0; i < n; ++i) {
                const float tau = static_cast<float>(i + 1) / static_cast<float>(n);
                Frame g = f;
                g.continuous = true;
                g.fraction = fraction;
                g.coeffs = st.coeffs.data();
                g.slideSteps = st.slideSteps.data();
                g.time = startTime + dt * tau;
                if (!teleport) {
                    g.hips.t = Lerp(st.hips, f.hips.t, tau);
                    for (int j = 0; j < f.count; ++j) {
                        const DynamicBone& b = f.bones[j];
                        if (b.parentIndex >= 0 || !ValidIndex(f, b.childIndex)) continue;
                        interpolated[j] = { Lerp(st.rootLocal[j].t, current[j].t, tau), Nlerp(st.rootLocal[j].r, current[j].r, tau) };
                    }
                    if (lerpStatics) LerpStatics(staticsStep, st.statics, staticsNow, staticCount, tau);
                }
                g.rootLocal = teleport ? current.data() : interpolated.data();
                if (staticCount) g.statics = &stepList;
                g.windCached = false;
                g.windTermsReady = false;
                g.longChain = st.longChain.size() == static_cast<std::size_t>(f.count) ? st.longChain.data() : nullptr;
                g.fick = st.fick.size() == static_cast<std::size_t>(f.count) ? st.fick.data() : nullptr;
                g.cloth = cloth ? st.cloth.data() : nullptr;
                g.clothDyn = clothDynamics ? &cdyn : nullptr;
                g.coeffsY = cloth ? st.coeffsY.data() : nullptr;
                if (!teleport) FollowLongChains(g, st, g.hips.t, h);
                Collision::Scope scope(f.skeleton, memory, mode, fraction);
                // 衣物链碰到身体时速度按游戏原样（不做贴身力度，见 Collision::SetBodyPullExempt）
                if (g.clothDyn && g.cloth) Collision::SetBodyPullExempt(g.cloth);
                Step(g);
            }
            ScaleBackStatics(f);
            WriteOutputs(f, f.manage->modelingPoseWeight);
            remember();
            ++statFrames;
            statSubsteps += static_cast<std::uint64_t>(n);
        }

        struct ContinuousArgs {
            Frame* frame;
            float dt;
            Collision::Memory* memory;
            Collision::Mode mode;
        };

        void RunContinuous(ContinuousArgs* a) {
            SolveContinuous(*a->frame, a->dt, a->memory, a->mode);
        }

#ifdef GKMS_WINDOWS
        bool ContinuousGuarded(ContinuousArgs* a) {
            __try {
                RunContinuous(a);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
#else
        bool ContinuousGuarded(ContinuousArgs* a) {
            try {
                RunContinuous(a);
                return true;
            }
            catch (...) {
                RecordException();
                return false;
            }
        }
#endif

        // ---------------------------------------------------------------- 通用异常保护
        // IL2CPP 函数抛出的托管异常在 Windows 上是 C++ 异常，不能让它穿过 Burst 代码继续展开
#ifdef GKMS_WINDOWS
        bool Guarded(void (*fn)(void*), void* arg) {
            __try {
                fn(arg);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
#else
        bool Guarded(void (*fn)(void*), void* arg) {
            try {
                fn(arg);
                return true;
            }
            catch (...) {
                RecordException();
                return false;
            }
        }
#endif

        // ---------------------------------------------------------------- ProcessAnimation 层（docs/entry-layer.md）
        // 一次调用的输入：按游戏 ProcessAnimation 的方式准备
        struct Inputs {
            AnimationStream stream{};
            ManageData manage{};
            AffineTx root{ {}, { 0.0f, 0.0f, 0.0f, 1.0f } };
            AffineTx hips{ {}, { 0.0f, 0.0f, 0.0f, 1.0f } };
            Float3 heightPos{};
            float heightScale = 1.0f;

            FrameInputs View(void* skeleton) {
                return { skeleton, &stream, &manage, &root, &hips, heightPos, heightScale };
            }
        };

        ReadOnlyHandle* HandleAt(std::uint8_t* skeleton, std::size_t offset) {
            return reinterpret_cast<ReadOnlyHandle*>(skeleton + offset);
        }

        bool HandleValid(ReadOnlyHandle* handle, const AnimationStream& stream) {
            AnimationStream s = stream;
            return G.parentIsValid(handle, &s, nullptr);
        }

        // ProcessAnimation 第 2～5 步：manage、rootTx（全局）、hipsTx（局部）、身高修正（局部缩放 x、全局位置）
        void ReadInputs(std::uint8_t* skeleton, const AnimationStream& stream, Inputs& in) {
            tlsStage = "inputs";
            in.stream = stream;
            in.manage = G.manageGet(skeleton + L.manageProperty, stream, nullptr);

            in.root = { {}, Identity() };
            if (const auto h = HandleAt(skeleton, L.rootHandle); HandleValid(h, stream)) {
                AnimationStream s = stream;
                G.parentGlobal(h, &s, &in.root.t, &in.root.r, nullptr);
            }
            in.hips = { {}, Identity() };
            if (const auto h = HandleAt(skeleton, L.hipsHandle); HandleValid(h, stream)) {
                Float3 scale{};
                G.parentLocalTRS(h, stream, &in.hips.t, &in.hips.r, &scale, nullptr);
            }
            in.heightPos = {};
            in.heightScale = 1.0f;
            if (skeleton[L.isCmmn]) {
                if (const auto h = HandleAt(skeleton, L.heightHandle); HandleValid(h, stream)) {
                    in.heightScale = G.parentLocalScale(h, stream, nullptr).x;
                    in.heightPos = G.parentPosition(h, stream, nullptr);
                }
            }
        }

        void CallStatic(const FrameInputs& in) {
            tlsStage = "static";
            if (const auto fast = fastStatic.load(std::memory_order_relaxed); fast && fast(in)) return;
            ++statSubIl2cpp;
            G.staticBones(in.skeleton, *in.stream, in.manage, *in.root, *in.hips, in.heightPos, in.heightScale, nullptr);
        }

        void CallBreast(const FrameInputs& in) {
            tlsStage = "breast";
            if (const auto fast = fastBreast.load(std::memory_order_relaxed); fast && fast(in)) return;
            ++statSubIl2cpp;
            G.breastBones(in.skeleton, *in.stream, in.manage, *in.root, *in.hips, nullptr);
        }

        float& TimeOf(std::uint8_t* skeleton) {
            return *reinterpret_cast<float*>(skeleton + L.time);
        }

        bool MakeFrame(const FrameInputs& in, Frame& f) {
            f.skeleton = static_cast<std::uint8_t*>(in.skeleton);
            f.stream = *in.stream;
            f.manage = in.manage;
            f.root = *in.root;
            f.hips = *in.hips;
            f.invRoot = Inverse(f.root);
            f.heightPos = in.heightPos;
            f.heightScale = in.heightScale;
            f.invScale = 1.0f / in.heightScale;

            const auto dyn = List(f.skeleton, L.dynamicBones);
            if (!dyn || !dyn->ptr || dyn->length <= 0) return false;
            f.bones = reinterpret_cast<DynamicBone*>(dyn->ptr);
            f.count = dyn->length;
            const auto chain = List(f.skeleton, L.chainBones);
            f.chains = chain && chain->ptr ? reinterpret_cast<ChainBone*>(chain->ptr) : nullptr;
            f.chainCount = f.chains ? chain->length : 0;
            f.statics = List(f.skeleton, L.staticBones);
            f.isCmmn = f.skeleton[L.isCmmn] != 0;
            f.seated = f.skeleton[L.seatedEnable] != 0;
            std::memcpy(&f.time, f.skeleton + L.time, sizeof(float));
            f.windUniform = WindIsUniform(*f.manage);
            return true;
        }

        // ---------------------------------------------------------------- 胸部：连续模式下仍按 60 Hz 推进
        // 连续模式里 ProcessAnimation 每帧只调用一次，胸部物理（不在接管范围）需要自己按真实时间以 60 Hz 推进：
        // 该推进时调用游戏函数若干次；不推进的帧从上一步之前的状态出发，用当前动画姿态重算最近一步并输出，然后还原。
        struct BreastState {
            float accumulator = 0.0f;
            std::vector<std::uint8_t> committed;
            std::vector<std::uint8_t> previous;
            bool valid = false;
            std::chrono::steady_clock::time_point lastUsed{};
        };
        std::mutex breastMutex;
        std::unordered_map<const void*, BreastState> breastStates;
        std::chrono::steady_clock::time_point lastBreastCleanup{};

        BreastState& AcquireBreast(const void* key) {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard lock(breastMutex);
            if (now - lastBreastCleanup > std::chrono::seconds(30)) {
                lastBreastCleanup = now;
                for (auto it = breastStates.begin(); it != breastStates.end();) {
                    if (now - it->second.lastUsed > std::chrono::seconds(30)) it = breastStates.erase(it);
                    else ++it;
                }
            }
            auto& st = breastStates[key];
            if (now - st.lastUsed > kStateTimeout) st.valid = false;
            st.lastUsed = now;
            return st;
        }

        void BreastStep(const FrameInputs& in, float dt) {
            const auto list = List(static_cast<std::uint8_t*>(in.skeleton), L.breastBones);
            if (!list || !list->ptr || list->length <= 0 || !L.breastSize) return CallBreast(in);
            const std::size_t bytes = static_cast<std::size_t>(list->length) * L.breastSize;
            BreastState& st = AcquireBreast(list);
            const auto save = [&](std::vector<std::uint8_t>& out) { out.assign(list->ptr, list->ptr + bytes); };
            const auto load = [&](const std::vector<std::uint8_t>& src) { std::memcpy(list->ptr, src.data(), bytes); };

            // 缓冲区与上次离开时不一致：游戏在外部重置过，按原逻辑执行一次并重新建立状态
            if (!st.valid || st.committed.size() != bytes || std::memcmp(list->ptr, st.committed.data(), bytes) != 0) {
                CallBreast(in);
                save(st.committed);
                st.previous = st.committed;
                st.accumulator = 0.0f;
                st.valid = true;
                return;
            }
            st.accumulator += (std::isfinite(dt) && dt > 0.0f && dt < 1.0f) ? dt : 0.0f;
            int steps = static_cast<int>(std::floor(st.accumulator / kStep + 0.5f));
            if (steps > 4) {
                steps = 4;
                st.accumulator = 0.0f;
            }
            else {
                st.accumulator -= static_cast<float>(steps) * kStep;
            }
            if (steps == 0) {
                load(st.previous);
                CallBreast(in);
                load(st.committed);
                ++statBreastHolds;
                return;
            }
            for (int i = 0; i < steps; ++i) {
                st.previous.swap(st.committed);
                CallBreast(in);
                save(st.committed);
            }
            statBreastSteps += static_cast<std::uint64_t>(steps);
        }

        // ---------------------------------------------------------------- 一帧
        // DynamicBone 部分：连续模式（原来 Burst ProcessDynamicBones 里的逻辑）
        bool SolveDynamic(Frame& f, const Call& call) {
            Collision::Memory* memory = call.memory;
            const auto mode = memory ? Collision::Mode::Enhanced : Collision::Mode::Port;
            const auto begin = std::chrono::steady_clock::now();
            ContinuousArgs args{ &f, call.deltaTime, memory, mode };
            const bool ok = ContinuousGuarded(&args);
            if (!ok) return false;
            ++statSteps;
            statNanos += NanosSince(begin);
            return true;
        }

        // 游戏 ProcessAnimation 的第 1、6、7、8 步（输入已读好）
        struct FrameArgs {
            const Call* call;
            Inputs* in;
            bool ok;
        };

        void RunFrameBody(void* p) {
            auto& a = *static_cast<FrameArgs*>(p);
            auto* skeleton = static_cast<std::uint8_t*>(a.call->skeleton);
            AnimationStream s = a.in->stream;
            TimeOf(skeleton) += G.getDeltaTime(&s);
            const FrameInputs view = a.in->View(skeleton);
            CallStatic(view);
            BreastStep(view, a.call->deltaTime);
            Frame f;
            if (!MakeFrame(view, f)) return;  // 没有 DynamicBone：游戏的 ProcessDynamicBones 也什么都不做
            a.ok = SolveDynamic(f, *a.call);
        }

        bool RunFrame(const Call& call, Inputs& in) {
            FrameArgs args{ &call, &in, true };
            return Guarded(&RunFrameBody, &args) && args.ok;
        }

        struct ReadArgs {
            std::uint8_t* skeleton;
            const AnimationStream* stream;
            Inputs* in;
        };

        void ReadInputsBody(void* p) {
            auto& a = *static_cast<ReadArgs*>(p);
            ReadInputs(a.skeleton, *a.stream, *a.in);
        }

        // ---------------------------------------------------------------- 初始化辅助
        UnityResolve::Class* ActorClass(const char* name) {
            return Il2cppUtils::GetClass("ActorAnimation.Runtime.dll", "ActorAnimation", name);
        }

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

        bool CheckFields(UnityResolve::Class* klass, const char* className, std::initializer_list<FieldCheck> fields, std::size_t expectedSize) {
            bool ok = klass != nullptr;
            for (const auto& fld : fields) {
                const auto actual = FieldOffset(klass, fld.name);
                if (actual != fld.expected) {
                    Log::InfoFmt("SwingSolver: %s.%s offset %td, expected %td", className, fld.name, actual, fld.expected);
                    ok = false;
                }
            }
            if (expectedSize && ValueSize(klass) != expectedSize) {
                Log::InfoFmt("SwingSolver: %s size 0x%zx, expected 0x%zx", className, ValueSize(klass), expectedSize);
                ok = false;
            }
            return ok;
        }

        bool Assign(std::size_t& out, std::ptrdiff_t value) {
            if (value < 0) return false;
            out = static_cast<std::size_t>(value);
            return true;
        }

        template <typename T>
        bool Resolve(T& out, const char* assembly, const char* nameSpace, const char* className, const char* method) {
            out = reinterpret_cast<T>(Il2cppUtils::GetMethodPointer(assembly, nameSpace, className, method));
            if (!out) Log::InfoFmt("SwingSolver: %s.%s not found", className, method);
            return out != nullptr;
        }

        // IL2CPP 函数在工作线程上首次运行时可能触发静态构造，提前在当前线程完成
        void WarmUp() {
            const std::pair<const char*, const char*> classes[] = {
                { "Unity.Animation.Rigging.dll", "ReadWriteTransformHandle" },
                { "Unity.Animation.Rigging.dll", "ReadOnlyTransformHandle" },
                { "UnityEngine.AnimationModule.dll", "TransformStreamHandle" },
                { "UnityEngine.AnimationModule.dll", "TransformSceneHandle" },
                { "UnityEngine.AnimationModule.dll", "AnimationStream" },
            };
            for (const auto& [assembly, name] : classes) {
                const char* nameSpace = std::strcmp(assembly, "Unity.Animation.Rigging.dll") == 0 ? "UnityEngine.Animations.Rigging"
                                                                                                    : "UnityEngine.Animations";
                if (const auto klass = Il2cppUtils::GetClass(assembly, nameSpace, name)) {
                    UnityResolve::Invoke<void, void*>("il2cpp_runtime_class_init", klass->address);
                }
            }
            for (const auto name : { "ActorAnimationSwingJobSkeleton", "ActorAnimationWindUtility", "ActorSwingAffineTransform",
                                     "ActorSwingUtility", "ActorSwingColliderUtility", "ActorSwingCollisionUtility",
                                     "ActorAnimationManageProperty", "ActorAnimationSwingSkeletonCalcUtility", "ActorAnimationMathUtility" }) {
                if (const auto klass = ActorClass(name)) UnityResolve::Invoke<void, void*>("il2cpp_runtime_class_init", klass->address);
            }
        }
    }

    bool Init() {
        if (initialized) return true;
        bool ok = true;

        const auto skeleton = ActorClass("ActorAnimationSwingJobSkeleton");
        const auto seatedClass = ActorClass("ActorSwingJobSeatDynamicCorrection");
        ok &= Assign(L.dynamicBones, FieldOffset(skeleton, "dynamicBones"));
        ok &= Assign(L.staticBones, FieldOffset(skeleton, "staticBones"));
        ok &= Assign(L.breastBones, FieldOffset(skeleton, "breastBones"));
        ok &= Assign(L.chainBones, FieldOffset(skeleton, "chainBones"));
        ok &= Assign(L.isCmmn, FieldOffset(skeleton, "isCmmnHeightCorrectionNeeded"));
        ok &= Assign(L.time, FieldOffset(skeleton, "_time"));
        std::size_t seatedField = 0, seatedEnable = 0;
        ok &= Assign(seatedField, FieldOffset(skeleton, "<seatedDynamicCorrection>k__BackingField"));
        ok &= Assign(seatedEnable, FieldOffset(seatedClass, "enableSeatedDynamicCorrection"));
        L.seatedEnable = seatedField + seatedEnable;
        L.staticSize = ValueSize(ActorClass("ActorSwingJobStaticBone"));
        L.breastSize = ValueSize(ActorClass("ActorSwingJobBreastBone"));
        ok &= L.staticSize >= sizeof(Collider) && FieldOffset(ActorClass("ActorSwingJobStaticBone"), "collider") == 0;

        // 按结构体直接读写的类型，逐字段核对
        ok &= CheckFields(ActorClass("ActorSwingJobDynamicBone"), "ActorSwingJobDynamicBone",
                          { { "active", offsetof(DynamicBone, active) }, { "resetType", offsetof(DynamicBone, resetType) },
                            { "dynamicType", offsetof(DynamicBone, dynamicType) }, { "collider", offsetof(DynamicBone, collider) },
                            { "collision", offsetof(DynamicBone, collision) }, { "depth", offsetof(DynamicBone, depth) },
                            { "parentIndex", offsetof(DynamicBone, parentIndex) }, { "childIndex", offsetof(DynamicBone, childIndex) },
                            { "boneAxis", offsetof(DynamicBone, boneAxis) }, { "boneLength", offsetof(DynamicBone, boneLength) },
                            { "modelingLocalTx", offsetof(DynamicBone, modelingLocalTx) }, { "localTx", offsetof(DynamicBone, localTx) },
                            { "defaultRotation", offsetof(DynamicBone, defaultRotation) }, { "selfTx", offsetof(DynamicBone, selfTx) },
                            { "parentTx", offsetof(DynamicBone, parentTx) }, { "childSpeed", offsetof(DynamicBone, childSpeed) },
                            { "driven", offsetof(DynamicBone, driven) }, { "parent", offsetof(DynamicBone, parent) },
                            { "damping", offsetof(DynamicBone, damping) }, { "stiffness", offsetof(DynamicBone, stiffness) },
                            { "spring", offsetof(DynamicBone, spring) }, { "pendulum", offsetof(DynamicBone, pendulum) },
                            { "pendulumRange", offsetof(DynamicBone, pendulumRange) }, { "mass", offsetof(DynamicBone, mass) },
                            { "axisAddXToY", offsetof(DynamicBone, axisAddXToY) }, { "axisAddXToZ", offsetof(DynamicBone, axisAddXToZ) },
                            { "wind", offsetof(DynamicBone, wind) }, { "useWindGlobalForce", offsetof(DynamicBone, useWindGlobalForce) },
                            { "limit", offsetof(DynamicBone, limit) }, { "rootWeight", offsetof(DynamicBone, rootWeight) },
                            { "seatDynamicCorrection", offsetof(DynamicBone, seatDynamicCorrection) },
                            { "prewarmCount", offsetof(DynamicBone, prewarmCount) },
                            { "referenceLimit", offsetof(DynamicBone, referenceLimit) },
                            { "cachedTransform", offsetof(DynamicBone, cachedTransform) } },
                          sizeof(DynamicBone));
        ok &= CheckFields(ActorClass("ActorSwingJobChainBone"), "ActorSwingJobChainBone",
                          { { "collider", offsetof(ChainBone, collider) }, { "collision", offsetof(ChainBone, collision) },
                            { "dynamicBoneIndex", offsetof(ChainBone, dynamicBoneIndex) },
                            { "chainOffsetIndex", offsetof(ChainBone, chainOffsetIndex) }, { "depth", offsetof(ChainBone, depth) },
                            { "smoothing", offsetof(ChainBone, smoothing) }, { "around", offsetof(ChainBone, around) },
                            { "initialLoopLength", offsetof(ChainBone, initialLoopLength) } },
                          sizeof(ChainBone));
        ok &= CheckFields(ActorClass("ActorAnimationManagePropertyData"), "ActorAnimationManagePropertyData",
                          { { "weight", offsetof(ManageData, weight) }, { "modelingPoseWeight", offsetof(ManageData, modelingPoseWeight) },
                            { "swingPowerWeight", offsetof(ManageData, swingPowerWeight) },
                            { "swingBreastPowerWeight", offsetof(ManageData, swingBreastPowerWeight) },
                            { "swingBreastCorrectionPowerWeight", offsetof(ManageData, swingBreastCorrectionPowerWeight) },
                            { "rootWeight", offsetof(ManageData, rootWeight) },
                            { "rootHorizontalWeight", offsetof(ManageData, rootHorizontalWeight) },
                            { "rootVerticalWeight", offsetof(ManageData, rootVerticalWeight) },
                            { "prewarmCount", offsetof(ManageData, prewarmCount) } },
                          sizeof(ManageData));
        ok &= CheckFields(ActorClass("ActorSwingJobLimitInfo"), "ActorSwingJobLimitInfo",
                          { { "useLimit", 0 }, { "positive", 4 }, { "negative", 0x10 } }, sizeof(LimitInfo));
        ok &= CheckFields(ActorClass("ActorSwingJobReferenceLimitInfo"), "ActorSwingJobReferenceLimitInfo",
                          { { "min", 0 }, { "max", 3 }, { "boneIndex", 8 } }, sizeof(ReferenceLimitInfo));
        ok &= CheckFields(ActorClass("ActorSwingJobDynamicBoneCash"), "ActorSwingJobDynamicBoneCash",
                          { { "cachedTranslation0", 0 }, { "cachedTranslation4", 0x30 }, { "cachedTranslationStart", 0x3C } },
                          sizeof(BoneCache));
        ok &= CheckFields(Il2cppUtils::GetClass("Unity.Animation.Rigging.dll", "UnityEngine.Animations.Rigging", "ReadOnlyTransformHandle"),
                          "ReadOnlyTransformHandle", { { "m_StreamHandle", 0 }, { "m_SceneHandle", 0x0C }, { "m_InStream", 0x14 } },
                          sizeof(ReadOnlyHandle));
        ok &= CheckFields(Il2cppUtils::GetClass("Unity.Animation.Rigging.dll", "UnityEngine.Animations.Rigging", "ReadWriteTransformHandle"),
                          "ReadWriteTransformHandle", { { "m_Handle", 0 } }, sizeof(StreamHandle));
        ok &= ValueSize(Il2cppUtils::GetClass("UnityEngine.AnimationModule.dll", "UnityEngine.Animations", "AnimationStream")) ==
              sizeof(AnimationStream);

        constexpr auto rigging = "Unity.Animation.Rigging.dll";
        constexpr auto riggingNs = "UnityEngine.Animations.Rigging";
        ok &= Resolve(G.parentIsValid, rigging, riggingNs, "ReadOnlyTransformHandle", "IsValid");
        ok &= Resolve(G.parentGlobal, rigging, riggingNs, "ReadOnlyTransformHandle", "GetGlobalTR");
        ok &= Resolve(G.drivenGlobal, rigging, riggingNs, "ReadWriteTransformHandle", "GetGlobalTR");
        ok &= Resolve(G.setRotation, rigging, riggingNs, "ReadWriteTransformHandle", "SetRotation");
        ok &= Resolve(G.getLocalRotation, rigging, riggingNs, "ReadWriteTransformHandle", "GetLocalRotation");
        ok &= Resolve(G.setLocalRotation, rigging, riggingNs, "ReadWriteTransformHandle", "SetLocalRotation");
        ok &= Resolve(G.setPosition, rigging, riggingNs, "ReadWriteTransformHandle", "SetPosition");
        ok &= Resolve(G.getLocalPosition, rigging, riggingNs, "ReadWriteTransformHandle", "GetLocalPosition");
        ok &= Resolve(G.setLocalPosition, rigging, riggingNs, "ReadWriteTransformHandle", "SetLocalPosition");
        ok &= Resolve(G.seated, "ActorAnimation.Runtime.dll", "ActorAnimation", "ActorAnimationSwingJobSkeleton",
                      "ProcessChainBoneSeatedDynamicCorrection");

        // ProcessAnimation 层：输入（manage、三个句柄）与游戏子函数（IL2CPP 版，接入层可另设更快的实现）
        ok &= Assign(L.rootHandle, FieldOffset(skeleton, "<rootHandle>k__BackingField"));
        ok &= Assign(L.hipsHandle, FieldOffset(skeleton, "<hipsHandle>k__BackingField"));
        ok &= Assign(L.heightHandle, FieldOffset(skeleton, "<heightCorrectionBoneHandle>k__BackingField"));
        ok &= Assign(L.manageProperty, FieldOffset(skeleton, "<manageProperty>k__BackingField"));
        ok &= Resolve(G.manageGet, "ActorAnimation.Runtime.dll", "ActorAnimation", "ActorAnimationManageProperty", "Get");
        ok &= Resolve(G.parentLocalTRS, rigging, riggingNs, "ReadOnlyTransformHandle", "GetLocalTRS");
        ok &= Resolve(G.parentLocalScale, rigging, riggingNs, "ReadOnlyTransformHandle", "GetLocalScale");
        ok &= Resolve(G.parentPosition, rigging, riggingNs, "ReadOnlyTransformHandle", "GetPosition");
        ok &= Resolve(G.staticBones, "ActorAnimation.Runtime.dll", "ActorAnimation", "ActorAnimationSwingJobSkeleton", "ProcessStaticBones");
        ok &= Resolve(G.breastBones, "ActorAnimation.Runtime.dll", "ActorAnimation", "ActorAnimationSwingJobSkeleton", "ProcessBreastBones");
        G.getDeltaTime = reinterpret_cast<GetDeltaTimeFn>(
            Il2cppUtils::il2cpp_resolve_icall("UnityEngine.Animations.AnimationStream::GetDeltaTime()"));
        if (!G.getDeltaTime) Log::Info("SwingSolver: AnimationStream::GetDeltaTime not found");
        ok &= G.getDeltaTime != nullptr;
        G.domain = UnityResolve::Invoke<void*>("il2cpp_domain_get");
        ok &= G.domain != nullptr;
        ok &= Collision::Init();

        if (ok) WarmUp();
        initialized = ok;
        if (!ok) Log::Error("SwingSolver: unavailable, keep original solver");
        return ok;
    }

    void SetGameFunctions(GameStepFn staticBones, GameStepFn breastBones, const char*) {
        fastStatic.store(staticBones);
        fastBreast.store(breastBones);
    }

    bool Active() {
        // 0 = 物理修复（游戏原版求解器），其余（物理优化 = 2，以及旧设置里的其他值）都按物理优化
        return Config::swingSolverMode != 0 && initialized && !failed.load(std::memory_order_relaxed);
    }

    bool ProcessAnimation(const Call& call) {
        auto* skeleton = static_cast<std::uint8_t*>(call.skeleton);
        if (!initialized || !skeleton || !call.stream) {
            call.original(call.context);
            return true;
        }
        const auto begin = std::chrono::steady_clock::now();
        EnsureThreadAttached();

        Inputs in;
        ReadArgs read{ skeleton, static_cast<const AnimationStream*>(call.stream), &in };
        bool ok = Guarded(&ReadInputsBody, &read);
        if (ok && !(in.heightScale > 0.0f && std::isfinite(in.heightScale))) {
            // 身高修正要除以它；这种输入（实际不会出现）交给原版
            ++statFallbacks;
            call.original(call.context);
            return true;
        }
        if (ok) ok = RunFrame(call, in);
        if (!ok) {
            if (!failed.exchange(true)) {
                Log::ErrorFmt("SwingSolver: exception during solve (%s), falling back to the original solver", tlsException[0] ? tlsException : "-");
            }
            return false;
        }
        ++statFrameCalls;
        statFrameNanos += NanosSince(begin);
        return true;
    }

    std::string TakeStats() {
        const auto steps = statSteps.exchange(0);
        const auto nanos = statNanos.exchange(0);
        const auto frames = statFrames.exchange(0);
        const auto substeps = statSubsteps.exchange(0);
        const auto resets = statResets.exchange(0);
        const auto teleports = statTeleports.exchange(0);
        const auto pops = statPops.exchange(0);
        const auto breastSteps = statBreastSteps.exchange(0);
        const auto breastHolds = statBreastHolds.exchange(0);
        const auto frameCalls = statFrameCalls.exchange(0);
        const auto frameNanos = statFrameNanos.exchange(0);
        const auto subIl2cpp = statSubIl2cpp.exchange(0);
        const auto fallbacks = statFallbacks.exchange(0);
        static std::chrono::steady_clock::time_point lastTake{};
        const auto now = std::chrono::steady_clock::now();
        const double seconds = lastTake.time_since_epoch().count() ? std::chrono::duration<double>(now - lastTake).count() : 0.0;
        lastTake = now;
        if (!steps) return {};
        char buf[768];
        // load：所有角色合计每秒占用的 CPU 时间（1000 ms/s = 一个核心满载）
        int n = std::snprintf(buf, sizeof(buf), "calls=%llu cost=%.1fus/call load=%.1fms/s", static_cast<unsigned long long>(steps),
                              static_cast<double>(nanos) / static_cast<double>(steps) / 1000.0,
                              seconds > 0.0 ? static_cast<double>(nanos) / 1e6 / seconds : 0.0);
        // frame：整个 ProcessAnimation（含读输入、身体碰撞体、胸部）；il2cpp sub：游戏子函数走 IL2CPP 版的次数
        if (frameCalls) {
            n += std::snprintf(buf + n, sizeof(buf) - n, " | frame=%.1fus/call il2cpp sub=%llu fallback=%llu",
                               static_cast<double>(frameNanos) / static_cast<double>(frameCalls) / 1000.0,
                               static_cast<unsigned long long>(subIl2cpp), static_cast<unsigned long long>(fallbacks));
        }
        std::snprintf(buf + n, sizeof(buf) - n, " | frames=%llu substeps=%llu resets=%llu teleports=%llu pops=%llu breast steps=%llu holds=%llu",
                      static_cast<unsigned long long>(frames), static_cast<unsigned long long>(substeps),
                      static_cast<unsigned long long>(resets), static_cast<unsigned long long>(teleports), static_cast<unsigned long long>(pops),
                      static_cast<unsigned long long>(breastSteps), static_cast<unsigned long long>(breastHolds));
        return buf;
    }
}
