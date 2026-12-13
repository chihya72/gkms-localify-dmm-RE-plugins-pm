#include "Bindings.hpp"
#include "SwingPhysicsFix.hpp"
#include "SwingCollision.hpp"
#include "SwingOutput.hpp"
#include "SwingSolver.hpp"


#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <utility>
#include <set>
#include <unordered_map>
#include <vector>

#include <thread>

#ifdef GKMS_WINDOWS
#include <windows.h>
#include <xmmintrin.h>
#endif

#ifdef __ANDROID__
#include <elf.h>
#include <link.h>
#endif

// 插件 Release 整体按 /Os 编译；每帧都跑的接入层改为偏向速度。只影响本文件
#ifdef _MSC_VER
#pragma optimize("t", on)
#endif

namespace GakumasLocal::SwingPhysicsFix {
    namespace {
        // 游戏物理按“每步 1/60 秒”调校（原代码里的常量 0.01667）
        constexpr float kStep = 0.01667f;
        // 卡顿后单帧最多补算的步数，超过的部分直接丢弃，避免越补越卡
        constexpr int kMaxStepsPerFrame = 4;
        // 连续这么多帧都推进过物理（帧率不高于 60），推进帧直接输出最新结果，不做插值，与原版 60 帧一致
        constexpr int kFramesWithoutHoldForDirect = 30;
        // 值类型字段偏移需要减去对象头
        constexpr std::int32_t kObjectHeaderSize = 0x10;

        using InvokeOriginal = void (*)(void* context);

        // Unity.Collections 的 UnsafeList<T> 头部（NativeList 字段里存的是指向它的指针）
        struct UnsafeListHead {
            std::uint8_t* ptr;
            std::int32_t length;
            std::int32_t capacity;
        };

        // ActorAnimationSwingJobSkeleton 布局，启动时从 il2cpp 读取
        struct Layout {
            std::size_t dynamicBones = 0;
            std::size_t staticBones = 0;
            std::size_t chainBones = 0;
            std::size_t breastBones = 0;
            std::size_t time = 0;  // _time：风力噪声用的累计时间，每次 ProcessAnimation 都会 += deltaTime
            std::size_t dynamicBoneSize = 0;
            std::size_t chainBoneSize = 0;
            std::size_t breastBoneSize = 0;
        };

        using GetDeltaTimeFn = float (*)(void* stream);
        using ManagedProcessAnimationFn = void (*)(void* skeleton, void* stream, void* method);

        Layout layout{};
        GetDeltaTimeFn getDeltaTime = nullptr;
        bool available = false;
        bool modulesReady = false;
        bool managedReady = false;

        void ReportReady() {
            if (modulesReady && managedReady) {
                static std::once_flag once;
                std::call_once(once, [] { Log::Info("SwingPhysicsFix: initialization successful"); });
            }
        }

        // IL2CPP 版 ProcessAnimation（安装 hook 后为跳板）
        ManagedProcessAnimationFn managedOriginal = nullptr;

        struct Region {
            UnsafeListHead* list = nullptr;
            std::size_t elementSize = 0;

            [[nodiscard]] std::size_t Bytes() const {
                if (!list || !list->ptr || list->length <= 0) return 0;
                return static_cast<std::size_t>(list->length) * elementSize;
            }
        };

        // 物理状态全部在这三个列表的缓冲区里（反汇编确认原函数不写 Job 结构体本身，_time 除外）
        struct Regions {
            std::array<Region, 3> items{};

            [[nodiscard]] std::size_t TotalBytes() const {
                std::size_t total = 0;
                for (const auto& r : items) total += r.Bytes();
                return total;
            }

            void Save(std::vector<std::uint8_t>& out) const {
                out.resize(TotalBytes());
                std::size_t offset = 0;
                for (const auto& r : items) {
                    const auto bytes = r.Bytes();
                    if (bytes) std::memcpy(out.data() + offset, r.list->ptr, bytes);
                    offset += bytes;
                }
            }

            void Load(const std::vector<std::uint8_t>& in) const {
                std::size_t offset = 0;
                for (const auto& r : items) {
                    const auto bytes = r.Bytes();
                    if (bytes) std::memcpy(r.list->ptr, in.data() + offset, bytes);
                    offset += bytes;
                }
            }

            [[nodiscard]] bool Equals(const std::vector<std::uint8_t>& in) const {
                if (in.size() != TotalBytes()) return false;
                std::size_t offset = 0;
                for (const auto& r : items) {
                    const auto bytes = r.Bytes();
                    if (bytes && std::memcmp(r.list->ptr, in.data() + offset, bytes) != 0) return false;
                    offset += bytes;
                }
                return true;
            }

            // 缓冲区地址和长度，任何一项变化都视为游戏重建了骨骼
            [[nodiscard]] std::array<std::uintptr_t, 6> Signature() const {
                std::array<std::uintptr_t, 6> sig{};
                for (std::size_t i = 0; i < items.size(); ++i) {
                    const auto& r = items[i];
                    sig[i * 2] = reinterpret_cast<std::uintptr_t>(r.list ? r.list->ptr : nullptr);
                    sig[i * 2 + 1] = r.list ? static_cast<std::uintptr_t>(r.list->length) : 0;
                }
                return sig;
            }
        };

        // 每个角色一份
        struct State {
            float accumulator = 0.0f;
            std::vector<std::uint8_t> committed;  // 最近一次推进后的状态
            std::vector<std::uint8_t> previous;   // 最近一次推进前的状态
            std::array<std::uintptr_t, 6> signature{};
            bool valid = false;
            std::chrono::steady_clock::time_point lastUsed{};

            // 本角色当前是否走自研求解器（物理优化），以及它的碰撞记忆
            bool solver = false;
            Collision::Memory memory;

            // 平滑插值：最近两次推进后的骨骼输出
            Output::Sample samplePrevious;
            Output::Sample sampleCurrent;
            int framesWithoutHold = 0;  // 连续多少帧每帧都推进（帧率不高于 60 时不需要插值）
        };

        std::mutex statesMutex;
        std::unordered_map<const void*, State> states;
        std::chrono::steady_clock::time_point lastCleanup{};

        // Dispatch counters used by the offline physics benchmark.
        std::atomic<std::uint64_t> statCalls{ 0 };
        std::atomic<std::uint64_t> statSteps{ 0 };
        std::atomic<std::uint64_t> statHolds{ 0 };
        std::atomic<std::uint64_t> statResyncs{ 0 };
        std::atomic<std::uint64_t> statInterpolated{ 0 };

        Regions CollectRegions(void* skeleton) {
            const auto base = static_cast<std::uint8_t*>(skeleton);
            const auto list = [base](std::size_t offset) {
                return *reinterpret_cast<UnsafeListHead**>(base + offset);
            };
            Regions regions;
            regions.items[0] = { list(layout.dynamicBones), layout.dynamicBoneSize };
            regions.items[1] = { list(layout.chainBones), layout.chainBoneSize };
            regions.items[2] = { list(layout.breastBones), layout.breastBoneSize };
            return regions;
        }

        State& AcquireState(const void* key) {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard lock(statesMutex);

            // 清理长时间没有出现的角色（场景切换后残留的）
            if (now - lastCleanup > std::chrono::seconds(30)) {
                lastCleanup = now;
                for (auto it = states.begin(); it != states.end();) {
                    if (now - it->second.lastUsed > std::chrono::seconds(30)) it = states.erase(it);
                    else ++it;
                }
            }

            auto& state = states[key];
            state.lastUsed = now;
            return state;
        }

        std::size_t FieldOffset(UnityResolve::Class* klass, const char* name) {
            const auto field = klass ? klass->Get<UnityResolve::Field>(name) : nullptr;
            if (!field || field->offset < kObjectHeaderSize) return 0;
            return static_cast<std::size_t>(field->offset - kObjectHeaderSize);
        }

        std::size_t ValueSize(const char* className) {
            const auto klass = Il2cppUtils::GetClass("ActorAnimation.Runtime.dll", "ActorAnimation", className);
            if (!klass) return 0;
            const auto size = UnityResolve::Invoke<std::int32_t, void*, void*>("il2cpp_class_value_size", klass->address, nullptr);
            return size > 0 ? static_cast<std::size_t>(size) : 0;
        }

        float& TimeField(void* skeleton) {
            return *reinterpret_cast<float*>(static_cast<std::uint8_t*>(skeleton) + layout.time);
        }

        void Run(void* skeleton, void* stream, InvokeOriginal invoke, void* context) {
            if (!available || !skeleton || !stream) return invoke(context);

            const auto regions = CollectRegions(skeleton);
            if (regions.TotalBytes() == 0) return invoke(context);

            ++statCalls;
            const void* key = regions.items[0].list ? static_cast<const void*>(regions.items[0].list)
                                                    : static_cast<const void*>(regions.items[2].list);
            auto& state = AcquireState(key);
            const float deltaTime = getDeltaTime(stream);
            const auto signature = regions.Signature();

            // 在物理修复 / 物理优化之间切换时重新同步
            const bool solver = Solver::Active();
            if (solver != state.solver) {
                state.solver = solver;
                state.valid = false;
                state.memory.Clear();
            }

            // 物理优化：每帧执行一次，DynamicBone 由自研求解器按真实时间推进（不需要插值），胸部由求解器按 60 Hz 推进。
            // 求解器出现异常时会自动停用，之后这里走下面的物理修复
            if (solver) {
                const float dt = std::isfinite(deltaTime) && deltaTime > 0.0f && deltaTime < 1.0f ? deltaTime : 0.0f;
                Solver::ProcessAnimation({ skeleton, stream, &state.memory, dt, invoke, context });
                ++statSteps;
                return;
            }
            const bool smooth = Output::Ready();

            // 物理修复：缓冲区和上次离开时不一致：游戏在外部重置 / 预热 / 重建过骨骼。
            // 这一帧完全按原逻辑执行，然后以结果重新建立状态。
            const bool deltaUsable = std::isfinite(deltaTime) && deltaTime >= 0.0f && deltaTime < 1.0f;
            if (!state.valid || !deltaUsable || state.signature != signature || !regions.Equals(state.committed)) {
                invoke(context);
                regions.Save(state.committed);
                state.previous = state.committed;
                state.signature = regions.Signature();
                state.accumulator = 0.0f;
                state.valid = true;
                if (smooth) {
                    Output::Capture(skeleton, stream, state.sampleCurrent);
                    state.samplePrevious = state.sampleCurrent;
                }
                else {
                    state.sampleCurrent.valid = false;
                }
                ++statResyncs;
                return;
            }

            // 四舍五入决定步数：60 fps 下帧间隔略有抖动也能稳定每帧一步
            state.accumulator += deltaTime;
            int steps = static_cast<int>(std::floor(state.accumulator / kStep + 0.5f));
            if (steps > kMaxStepsPerFrame) {
                steps = kMaxStepsPerFrame;
                state.accumulator = 0.0f;
            }
            else {
                state.accumulator -= static_cast<float>(steps) * kStep;
            }

            // 两次采样之间的位置：推进后余量在 [-0.5, 0.5) 步之间，对应 alpha 0..1
            const auto alphaNow = [&state] {
                const float a = state.accumulator / kStep + 0.5f;
                return a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
            };

            if (steps == 0) {
                // 本帧物理不推进
                if (smooth && state.sampleCurrent.valid && Output::CanWrite(state.sampleCurrent, stream)) {
                    // 不运行物理，在最近两次推进的输出之间插值。_time 仍按原函数的方式累加（风力噪声用）
                    TimeField(skeleton) += deltaTime;
                    Output::WriteBlend(state.samplePrevious, state.sampleCurrent, alphaNow(), stream);
                    state.framesWithoutHold = 0;
                    ++statHolds;
                    ++statInterpolated;
                    return;
                }
                // 退回：从上一步之前的状态出发，用当前动画姿态重算最近一步并输出，然后还原
                regions.Load(state.previous);
                invoke(context);
                regions.Load(state.committed);
                state.framesWithoutHold = 0;
                ++statHolds;
                return;
            }

            // 缓冲区此时就是 committed。多步时原函数会多次给 _time 加 deltaTime，结束后按一次的量修正
            const float timeBefore = TimeField(skeleton);
            for (int i = 0; i < steps; ++i) {
                state.previous.swap(state.committed);
                invoke(context);
                regions.Save(state.committed);
            }
            if (steps > 1) TimeField(skeleton) = timeBefore + deltaTime;
            statSteps += static_cast<std::uint64_t>(steps);

            // 记下这一步的输出，并按余量写回插值后的姿态（推进后 alpha 很小，接近上一次采样）
            if (smooth) {
                std::swap(state.samplePrevious, state.sampleCurrent);
                Output::Capture(skeleton, stream, state.sampleCurrent);
                if (!state.samplePrevious.valid) state.samplePrevious = state.sampleCurrent;
                if (state.framesWithoutHold < kFramesWithoutHoldForDirect) {
                    ++state.framesWithoutHold;
                    Output::WriteBlend(state.samplePrevious, state.sampleCurrent, alphaNow(), stream);
                }
            }
        }

        // 入口：开关打开时，物理优化（选了就生效）或物理修复（只在插件改过帧率时生效）走 Run，否则原样调用
        void Enter(void* skeleton, void* stream, InvokeOriginal invoke, void* context) {
            if (Config::enabled.load(std::memory_order_relaxed)) {
                return Run(skeleton, stream, invoke, context);
            }
            invoke(context);
        }

        void ManagedDetour(void* self, void* stream, void* method) {
            struct Args {
                void* self;
                void* stream;
                void* method;
            } args{ self, stream, method };
            Enter(self, stream, [](void* context) {
                const auto a = static_cast<Args*>(context);
                managedOriginal(a->self, a->stream, a->method);
            }, &args);
        }
    }

    bool Init() {
        getDeltaTime = reinterpret_cast<GetDeltaTimeFn>(
            Il2cppUtils::il2cpp_resolve_icall("UnityEngine.Animations.AnimationStream::GetDeltaTime()"));

        const auto skeleton = Il2cppUtils::GetClass("ActorAnimation.Runtime.dll", "ActorAnimation",
                                                    "ActorAnimationSwingJobSkeleton");
        layout.dynamicBones = FieldOffset(skeleton, "dynamicBones");
        layout.staticBones = FieldOffset(skeleton, "staticBones");
        layout.chainBones = FieldOffset(skeleton, "chainBones");
        layout.breastBones = FieldOffset(skeleton, "breastBones");
        layout.time = FieldOffset(skeleton, "_time");
        layout.dynamicBoneSize = ValueSize("ActorSwingJobDynamicBone");
        layout.chainBoneSize = ValueSize("ActorSwingJobChainBone");
        layout.breastBoneSize = ValueSize("ActorSwingJobBreastBone");

        available = getDeltaTime &&
                    layout.dynamicBones && layout.chainBones && layout.breastBones && layout.time &&
                    layout.dynamicBoneSize && layout.chainBoneSize && layout.breastBoneSize;

        if (!available) Log::Error("SwingPhysicsFix: unavailable, keep original behavior");
        const bool outputReady = Output::Init();
        const bool solverReady = available && Solver::Init();
        modulesReady = outputReady && solverReady;
        return available;
    }

    void InstallManagedHooks(const InstallHook& install) {
        if (!available) return;

        const auto method = Il2cppUtils::GetMethodPointer("ActorAnimation.Runtime.dll", "ActorAnimation",
                                                   "ActorAnimationSwingJobSkeleton", "ProcessAnimation");
        if (!method) {
            Log::Error("SwingPhysicsFix: IL2CPP ProcessAnimation not found");
            return;
        }
        managedReady = install(method, reinterpret_cast<void*>(&ManagedDetour), reinterpret_cast<void**>(&managedOriginal)) &&
                       managedOriginal;
        if (!managedReady) Log::Error("SwingPhysicsFix: IL2CPP ProcessAnimation hook failed");
    }

    // ---------------------------------------------------------------------
    // Burst 版定位（PC 专用接入层，见 docs/entry-layer.md）
    //
    // lib_burst_generated.dll 没有可读的函数名，用代码特征定位：
    //   1. 在只读数据里找到常量 0.01667f，在代码里找所有 RIP 相对引用它的函数
    //      （DynamicBone / BreastBone 处理函数以及风力、碰撞体等辅助函数）
    //   2. 找直接调用这些函数的上层函数，同时调用了其中两个以上的，就是 ProcessAnimation。SSE2 / AVX2 各编译了一份。
    //   3. ProcessAnimation 函数体内的直接调用里，按函数开头以 rcx 为基址访问哪个列表字段区分
    //      ProcessStaticBones（staticBones）、ProcessBreastBones（breastBones）、ProcessDynamicBones（dynamicBones），三者互斥。
    // Burst 版 ProcessAnimation(ref skeleton, ref stream) 与 IL2CPP 版参数一致；接管点就在这一层，
    // static / breast 只作为自研求解器调用的更快实现（Solver::SetGameFunctions），dynamic 只记日志。
    // ---------------------------------------------------------------------
#ifdef GKMS_WINDOWS
    namespace {
        using BurstProcessAnimationFn = void (*)(void* skeleton, void* stream);
        // 调用点（SSE2 0x28CD2 / 0x28D54）：rcx skeleton、rdx stream 副本、r8 manage、r9 rootTx 副本、[rsp+20h] hipsTx 副本；
        // static 另有 xmm5 heightPos（第 4 分量无意义）、[rsp+30h] heightScale
        using BurstStaticBonesFn = void(__vectorcall*)(void* skeleton, void* stream, void* manage, void* rootTx, void* hipsTx,
                                                       __m128 heightPos, float heightScale);
        using BurstBreastBonesFn = void (*)(void* skeleton, void* stream, void* manage, void* rootTx, void* hipsTx);

        constexpr int kMaxBurstHooks = 4;

        // 按 ProcessAnimation 的序号（SSE2 / AVX2）存放它调用的 static / breast；当前线程正在执行哪一份
        std::array<BurstStaticBonesFn, kMaxBurstHooks> burstStatic{};
        std::array<BurstBreastBonesFn, kMaxBurstHooks> burstBreast{};
        thread_local int tlsBurstVariant = -1;

        bool BurstStaticBones(const Solver::FrameInputs& in) {
            const int v = tlsBurstVariant;
            if (v < 0 || v >= kMaxBurstHooks || !burstStatic[v]) return false;
            AnimationStream stream = *in.stream;
            AffineTx root = *in.root;
            AffineTx hips = *in.hips;
            burstStatic[v](in.skeleton, &stream, in.manage, &root, &hips, _mm_setr_ps(in.heightPos.x, in.heightPos.y, in.heightPos.z, 0.0f),
                           in.heightScale);
            return true;
        }

        bool BurstBreastBones(const Solver::FrameInputs& in) {
            const int v = tlsBurstVariant;
            if (v < 0 || v >= kMaxBurstHooks || !burstBreast[v]) return false;
            AnimationStream stream = *in.stream;
            AffineTx root = *in.root;
            AffineTx hips = *in.hips;
            burstBreast[v](in.skeleton, &stream, in.manage, &root, &hips);
            return true;
        }

        struct BurstContext {
            BurstProcessAnimationFn original;
            void* skeleton;
            void* stream;
        };

        template <int Index>
        struct BurstHook {
            static inline BurstProcessAnimationFn original = nullptr;

            static void Detour(void* skeleton, void* stream);
        };

        struct ModuleView {
            std::uint8_t* base = nullptr;
            std::uint8_t* textBegin = nullptr;
            std::uint8_t* textEnd = nullptr;
            std::vector<std::pair<std::uint8_t*, std::uint8_t*>> dataRanges;
        };

        bool OpenModule(const wchar_t* name, ModuleView& view) {
            view.base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(name));
            if (!view.base) return false;
            const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(view.base);
            const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(view.base + dos->e_lfanew);
            auto section = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
                const auto begin = view.base + section->VirtualAddress;
                const auto end = begin + section->Misc.VirtualSize;
                if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
                    view.textBegin = begin;
                    view.textEnd = end;
                }
                else if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE)) {
                    view.dataRanges.emplace_back(begin, end);
                }
            }
            return view.textBegin != nullptr;
        }

        // 用异常展开表找地址所在函数的入口（沿 chained unwind info 找到主函数）
        std::uint8_t* FunctionStart(std::uint8_t* address) {
            DWORD64 imageBase = 0;
            auto entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(address), &imageBase, nullptr);
            for (int guard = 0; entry && guard < 32; ++guard) {
                const auto info = reinterpret_cast<const std::uint8_t*>(imageBase + entry->UnwindData);
                const std::uint8_t flags = info[0] >> 3;
                if (!(flags & UNW_FLAG_CHAININFO)) break;
                const std::uint8_t codeCount = info[2];
                const auto chained = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((codeCount + 1) & ~1) * 2);
                entry = const_cast<PRUNTIME_FUNCTION>(chained);
            }
            return entry ? reinterpret_cast<std::uint8_t*>(imageBase + entry->BeginAddress) : nullptr;
        }

        // 函数开头若干字节内是否有以 rcx 为基址、位移为 displacement 的内存访问（如 cmp qword ptr [rcx+58h], 0 /
        // mov rax, [rcx+68h]）。用来区分 ProcessDynamicBones（读 dynamicBones）和 ProcessBreastBones（读 breastBones）。
        bool AccessesRcx(const std::uint8_t* f, std::size_t displacement, std::size_t scan = 0x400) {
            for (std::size_t i = 0; i + 8 <= scan; ++i) {
                if (f[i] != 0x48 && f[i] != 0x4C) continue;  // REX.W
                for (std::size_t op = 1; op <= 2; ++op) {    // 单字节或 0F 开头的双字节操作码
                    if (op == 2 && f[i + 1] != 0x0F) break;
                    const std::uint8_t modrm = f[i + 1 + op];
                    if ((modrm & 0xC7) == 0x41 && displacement < 0x80 && f[i + 2 + op] == displacement) return true;  // [rcx+disp8]
                    if ((modrm & 0xC7) == 0x81) {  // [rcx+disp32]
                        std::uint32_t disp;
                        std::memcpy(&disp, f + i + 2 + op, 4);
                        if (disp == displacement) return true;
                    }
                }
            }
            return false;
        }

        // 函数的 RUNTIME_FUNCTION 范围 [start, end)；start 不是函数入口时返回空
        std::pair<std::uint8_t*, std::uint8_t*> FunctionRange(std::uint8_t* start) {
            DWORD64 imageBase = 0;
            const auto entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(start), &imageBase, nullptr);
            if (!entry || imageBase + entry->BeginAddress != reinterpret_cast<DWORD64>(start)) return { nullptr, nullptr };
            return { start, reinterpret_cast<std::uint8_t*>(imageBase + entry->EndAddress) };
        }

        struct BurstTargets {
            std::vector<void*> processAnimation;
            // 与 processAnimation 一一对应（识别失败为 nullptr）
            std::vector<void*> staticBones;
            std::vector<void*> breastBones;
            std::vector<void*> dynamicBones;
        };

        BurstTargets FindBurstTargets() {
            BurstTargets result;
            ModuleView view;
            if (!OpenModule(L"lib_burst_generated.dll", view)) return result;

            // 1. 常量位置
            std::uint32_t bits;
            std::memcpy(&bits, &kStep, sizeof(bits));
            std::vector<std::uint8_t*> constants;
            for (const auto& [begin, end] : view.dataRanges) {
                for (auto p = begin; p + 4 <= end; p += 4) {
                    std::uint32_t v;
                    std::memcpy(&v, p, 4);
                    if (v == bits) constants.push_back(p);
                }
            }
            if (constants.empty()) return result;

            // 2. 引用常量的函数
            std::set<std::uint8_t*> users;
            for (auto p = view.textBegin; p + 4 <= view.textEnd; ++p) {
                std::int32_t disp;
                std::memcpy(&disp, p, 4);
                for (const auto c : constants) {
                    // disp32 在指令末尾，或后面还跟一个 imm8
                    if (p + 4 + disp == c || p + 5 + disp == c) {
                        if (const auto f = FunctionStart(p)) users.insert(f);
                    }
                }
            }

            // 3. 直接调用了两个以上 users 的函数
            std::unordered_map<std::uint8_t*, std::vector<std::uint8_t*>> callees;
            for (auto p = view.textBegin; p + 5 <= view.textEnd; ++p) {
                if (*p != 0xE8) continue;
                std::int32_t rel;
                std::memcpy(&rel, p + 1, 4);
                const auto target = p + 5 + rel;
                if (!users.contains(target)) continue;
                if (const auto caller = FunctionStart(p)) {
                    auto& list = callees[caller];
                    if (std::find(list.begin(), list.end(), target) == list.end()) list.push_back(target);
                }
            }

            for (const auto& [caller, targets] : callees) {
                if (targets.size() >= 2 && !users.contains(caller)) result.processAnimation.push_back(caller);
            }
            std::sort(result.processAnimation.begin(), result.processAnimation.end());

            // 4. ProcessAnimation 函数体内的全部直接调用，按函数开头访问的列表字段区分 static / breast / dynamic（三者互斥）
            for (const auto pa : result.processAnimation) {
                std::vector<std::uint8_t*> direct;
                const auto [begin, end] = FunctionRange(static_cast<std::uint8_t*>(pa));
                for (auto p = begin; p && p + 5 <= end; ++p) {
                    if (*p != 0xE8) continue;
                    std::int32_t rel;
                    std::memcpy(&rel, p + 1, 4);
                    const auto target = p + 5 + rel;
                    if (target < view.textBegin || target + 0x408 > view.textEnd || FunctionStart(target) != target) continue;
                    if (std::find(direct.begin(), direct.end(), target) == direct.end()) direct.push_back(target);
                }
                std::array<void*, 3> found{};
                std::array<int, 3> matches{};
                for (const auto target : direct) {
                    const bool s = AccessesRcx(target, layout.staticBones);
                    const bool b = AccessesRcx(target, layout.breastBones);
                    const bool d = AccessesRcx(target, layout.dynamicBones);
                    const int kind = (s && !b && !d) ? 0 : (b && !s && !d) ? 1 : (d && !s && !b) ? 2 : -1;
                    if (kind < 0) continue;
                    found[kind] = target;
                    ++matches[kind];
                }
                result.staticBones.push_back(matches[0] == 1 ? found[0] : nullptr);
                result.breastBones.push_back(matches[1] == 1 ? found[1] : nullptr);
                result.dynamicBones.push_back(matches[2] == 1 ? found[2] : nullptr);
            }

            return result;
        }

        template <int Index>
        void BurstHook<Index>::Detour(void* skeleton, void* stream) {
            const int previous = tlsBurstVariant;
            tlsBurstVariant = Index;  // 自研求解器调用同一份（SSE2 / AVX2）的 static / breast
            BurstContext context{ original, skeleton, stream };
            Enter(skeleton, stream, [](void* p) {
                const auto c = static_cast<BurstContext*>(p);
                c->original(c->skeleton, c->stream);
            }, &context);
            tlsBurstVariant = previous;
        }

        template <int Index>
        bool InstallAt(const InstallHook& install, void* target) {
            return install(target, reinterpret_cast<void*>(&BurstHook<Index>::Detour),
                           reinterpret_cast<void**>(&BurstHook<Index>::original));
        }

        bool BurstModuleLoaded() {
            return GetModuleHandleW(L"lib_burst_generated.dll") != nullptr;
        }
    }
#elif defined(__ANDROID__)
    // ---------------------------------------------------------------------
    // 安卓（arm64）：lib_burst_generated.so 按完整方法名导出符号（WEAK FUNC，名字形如
    // “ActorAnimation.ActorAnimationSwingJobSkeleton, ActorAnimation.Runtime, …, PublicKeyToken=null.ProcessAnimation(…) -> System.Void_<哈希> from …”），
    // 在已加载映像的动态符号表里按名字找，不需要特征码。只有一份 armv8a 代码。
    // 调用约定（3.6.0 的 ProcessAnimation 反汇编，docs/android-integration.md）：结构体一律按指针传（x1 = stream 副本，
    // x2 = manage，x3 / x4 = rootTx / hipsTx 副本，x5 = heightPos），heightScale 在 s0。
    // ---------------------------------------------------------------------
    namespace {
        using BurstProcessAnimationFn = void (*)(void* skeleton, void* stream);
        using BurstStaticBonesFn = void (*)(void* skeleton, void* stream, void* manage, void* rootTx, void* hipsTx, const Float3* heightPos,
                                            float heightScale);
        using BurstBreastBonesFn = void (*)(void* skeleton, void* stream, void* manage, void* rootTx, void* hipsTx);

        BurstStaticBonesFn burstStatic = nullptr;
        BurstBreastBonesFn burstBreast = nullptr;
        BurstProcessAnimationFn burstOriginal = nullptr;

        bool BurstStaticBones(const Solver::FrameInputs& in) {
            if (!burstStatic) return false;
            AnimationStream stream = *in.stream;
            AffineTx root = *in.root;
            AffineTx hips = *in.hips;
            const Float3 height = in.heightPos;
            burstStatic(in.skeleton, &stream, in.manage, &root, &hips, &height, in.heightScale);
            return true;
        }

        bool BurstBreastBones(const Solver::FrameInputs& in) {
            if (!burstBreast) return false;
            AnimationStream stream = *in.stream;
            AffineTx root = *in.root;
            AffineTx hips = *in.hips;
            burstBreast(in.skeleton, &stream, in.manage, &root, &hips);
            return true;
        }

        struct BurstContext {
            void* skeleton;
            void* stream;
        };

        void BurstDetour(void* skeleton, void* stream) {
            BurstContext context{ skeleton, stream };
            Enter(skeleton, stream, [](void* p) {
                const auto c = static_cast<BurstContext*>(p);
                burstOriginal(c->skeleton, c->stream);
            }, &context);
        }

        constexpr const char* kBurstModule = "lib_burst_generated.so";

        struct BurstSymbols {
            void* processAnimation = nullptr;
            void* staticBones = nullptr;
            void* breastBones = nullptr;
            void* dynamicBones = nullptr;
            int duplicates = 0;
            bool moduleFound = false;
        };

        bool EndsWith(const char* s, const char* suffix) {
            const std::size_t n = std::strlen(s), m = std::strlen(suffix);
            return n >= m && std::strcmp(s + n - m, suffix) == 0;
        }

        // 动态段里的地址：bionic 不改写内存里的动态段（值是相对加载基址的），保险起见按大小判断
        std::uintptr_t DynamicAddress(std::uintptr_t value, std::uintptr_t bias) {
            return value < bias ? value + bias : value;
        }

        int VisitBurstModule(dl_phdr_info* info, std::size_t, void* data) {
            auto& out = *static_cast<BurstSymbols*>(data);
            if (!info->dlpi_name || !EndsWith(info->dlpi_name, kBurstModule)) return 0;
            out.moduleFound = true;
            const std::uintptr_t bias = info->dlpi_addr;
            const ElfW(Dyn)* dynamic = nullptr;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dynamic = reinterpret_cast<const ElfW(Dyn)*>(bias + info->dlpi_phdr[i].p_vaddr);
            }
            if (!dynamic) return 1;
            const ElfW(Sym)* symtab = nullptr;
            const char* strtab = nullptr;
            const std::uint32_t* gnuHash = nullptr;
            const std::uint32_t* sysvHash = nullptr;
            for (auto d = dynamic; d->d_tag != DT_NULL; ++d) {
                const auto p = DynamicAddress(static_cast<std::uintptr_t>(d->d_un.d_ptr), bias);
                if (d->d_tag == DT_SYMTAB) symtab = reinterpret_cast<const ElfW(Sym)*>(p);
                else if (d->d_tag == DT_STRTAB) strtab = reinterpret_cast<const char*>(p);
                else if (d->d_tag == DT_GNU_HASH) gnuHash = reinterpret_cast<const std::uint32_t*>(p);
                else if (d->d_tag == DT_HASH) sysvHash = reinterpret_cast<const std::uint32_t*>(p);
            }
            if (!symtab || !strtab) return 1;
            // 符号个数：DT_HASH 直接给出；只有 DT_GNU_HASH 时取最大桶下标再沿链走到结尾
            std::uint32_t count = 0;
            if (sysvHash) {
                count = sysvHash[1];
            }
            else if (gnuHash) {
                const std::uint32_t buckets = gnuHash[0], offset = gnuHash[1], bloomWords = gnuHash[2];
                const auto bucket = reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::uint8_t*>(gnuHash + 4) +
                                                                           static_cast<std::size_t>(bloomWords) * sizeof(ElfW(Addr)));
                const auto chain = bucket + buckets;
                std::uint32_t last = 0;
                for (std::uint32_t i = 0; i < buckets; ++i) last = (std::max)(last, bucket[i]);
                if (last >= offset) {
                    while (!(chain[last - offset] & 1u)) ++last;
                    count = last + 1;
                }
            }
            constexpr const char* kType = "ActorAnimation.ActorAnimationSwingJobSkeleton,";
            const std::size_t typeLength = std::strlen(kType);
            const std::pair<const char*, void* BurstSymbols::*> wanted[] = {
                { "PublicKeyToken=null.ProcessAnimation(", &BurstSymbols::processAnimation },
                { "PublicKeyToken=null.ProcessStaticBones(", &BurstSymbols::staticBones },
                { "PublicKeyToken=null.ProcessBreastBones(", &BurstSymbols::breastBones },
                { "PublicKeyToken=null.ProcessDynamicBones(", &BurstSymbols::dynamicBones },
            };
            for (std::uint32_t i = 0; i < count; ++i) {
                const ElfW(Sym)& s = symtab[i];
                if (ELF64_ST_TYPE(s.st_info) != STT_FUNC || s.st_shndx == SHN_UNDEF || !s.st_value) continue;
                const char* name = strtab + s.st_name;
                if (std::strncmp(name, kType, typeLength) != 0) continue;
                for (const auto& [marker, field] : wanted) {
                    if (!std::strstr(name, marker)) continue;
                    if (out.*field) ++out.duplicates;
                    out.*field = reinterpret_cast<void*>(bias + s.st_value);
                }
            }
            return 1;
        }

        BurstSymbols FindBurstSymbols() {
            BurstSymbols result;
            dl_iterate_phdr(&VisitBurstModule, &result);
            return result;
        }

        bool BurstModuleLoaded() {
            return FindBurstSymbols().moduleFound;
        }
    }
#endif
}

namespace GakumasLocal::SwingPhysicsFix {
    int InstallBurstHooks(const InstallHook& install) {
#ifdef GKMS_WINDOWS
        if (!available) return 0;
        const auto targets = FindBurstTargets();
        if (targets.processAnimation.empty() || static_cast<int>(targets.processAnimation.size()) > kMaxBurstHooks) {
            Log::InfoFmt("SwingPhysicsFix: burst ProcessAnimation not identified (%zu candidates), skip", targets.processAnimation.size());
            return 0;
        }
        // 先登记 static / breast，再安装入口 hook（hook 生效后工作线程就会用到它们）
        bool anyStatic = false, anyBreast = false;
        for (std::size_t i = 0; i < targets.processAnimation.size(); ++i) {
            burstStatic[i] = reinterpret_cast<BurstStaticBonesFn>(targets.staticBones[i]);
            burstBreast[i] = reinterpret_cast<BurstBreastBonesFn>(targets.breastBones[i]);
            anyStatic |= burstStatic[i] != nullptr;
            anyBreast |= burstBreast[i] != nullptr;
        }
        Solver::SetGameFunctions(anyStatic ? &BurstStaticBones : nullptr, anyBreast ? &BurstBreastBones : nullptr, "burst");

        int installed = 0;
        for (std::size_t i = 0; i < targets.processAnimation.size(); ++i) {
            bool ok = false;
            switch (i) {
                case 0: ok = InstallAt<0>(install, targets.processAnimation[i]); break;
                case 1: ok = InstallAt<1>(install, targets.processAnimation[i]); break;
                case 2: ok = InstallAt<2>(install, targets.processAnimation[i]); break;
                case 3: ok = InstallAt<3>(install, targets.processAnimation[i]); break;
                default: break;
            }
            if (ok) ++installed;
            else Log::ErrorFmt("SwingPhysicsFix: burst ProcessAnimation #%zu hook failed", i);
        }
        if (installed == static_cast<int>(targets.processAnimation.size())) ReportReady();
        return installed;
#elif defined(__ANDROID__)
        if (!available) return 0;
        const auto symbols = FindBurstSymbols();
        if (!symbols.processAnimation || symbols.duplicates) {
            Log::Info("SwingPhysicsFix: burst ProcessAnimation not identified, skip");
            return 0;
        }
        // 先登记 static / breast，再安装入口 hook
        burstStatic = reinterpret_cast<BurstStaticBonesFn>(symbols.staticBones);
        burstBreast = reinterpret_cast<BurstBreastBonesFn>(symbols.breastBones);
        Solver::SetGameFunctions(burstStatic ? &BurstStaticBones : nullptr, burstBreast ? &BurstBreastBones : nullptr, "burst");
        const bool ok = install(symbols.processAnimation, reinterpret_cast<void*>(&BurstDetour), reinterpret_cast<void**>(&burstOriginal)) &&
                        burstOriginal;
        if (ok) ReportReady();
        else Log::Error("SwingPhysicsFix: burst ProcessAnimation hook failed");
        return ok ? 1 : 0;
#else
        (void)install;
        return 0;
#endif
    }

    void InstallBurstHooksWhenLoaded(InstallHook install) {
#if defined(GKMS_WINDOWS) || defined(__ANDROID__)
        if (!available) return;
        std::thread([install = std::move(install)] {
            for (int i = 0; i < 120; ++i) {
                if (BurstModuleLoaded()) {
                    InstallBurstHooks(install);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            Log::Info("SwingPhysicsFix: burst module not loaded, burst hooks skipped");
        }).detach();
#else
        (void)install;
#endif
    }
}
