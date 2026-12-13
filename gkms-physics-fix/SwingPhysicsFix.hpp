#pragma once

#include <functional>

// 头发、裙摆、饰品、胸部的摆动物理：修复随帧率变速（物理修复），可选自研求解器（物理优化）。
//
// 游戏的 ActorAnimationSwingJobSkeleton 在每次动画求值时固定推进 1/60 秒物理
// （ProcessDynamicBones / ProcessBreastBones 里的常量 0.01667），帧率越高物理越快，
// 240 fps 时为 4 倍速，表现为僵硬、高频抖动、碰撞穿插。
// 这里接管 ActorAnimationSwingJobSkeleton.ProcessAnimation：
//   - 物理修复（swingSolverMode = 0）：物理按真实时间以 60 Hz 推进，每一帧仍让原函数按当前动画姿态输出骨骼，
//     推进之间的帧对输出插值。只在插件改过帧率（targetFrameRate 不为 0）时生效；
//   - 物理优化（swingSolverMode = 2）：整个 ProcessAnimation 交给自研求解器（SwingSolver.hpp），
//     按真实时间以不超过 1/120 秒的子步连续推进，带增强碰撞。
//
// 这个 Job 实际由 Burst 编译进 lib_burst_generated（.dll / .so）执行，IL2CPP 版只在未启用 Burst 时运行，所以两边都要接管。
// 平台相关的部分（Burst 定位、Burst 版 static / breast 的调用约定）只在 SwingPhysicsFix.cpp 的 GKMS_WINDOWS / __ANDROID__ 段：
// PC 版没有符号，按代码特征定位；安卓的 lib_burst_generated.so 按完整方法名导出符号，直接按名字找。
namespace GakumasLocal::SwingPhysicsFix {
    // 安装 hook，成功返回 true（各平台 HookInstaller::InstallHook 的返回值含义不同，由调用方换算）
    using InstallHook = std::function<bool(void* target, void* detour, void** original)>;

    // il2cpp 就绪后调用一次：解析结构布局和 deltaTime 取值函数。返回 false 表示当前游戏版本不适用。
    bool Init();

    // 接管 IL2CPP 版 ProcessAnimation。
    void InstallManagedHooks(const InstallHook& install);

    // 在 lib_burst_generated.dll / .so 中定位 Burst 版 ProcessAnimation 并安装 hook，返回安装成功的数量。
    int InstallBurstHooks(const InstallHook& install);

    // 后台等 Burst 模块加载（最多约 60 秒）后调用 InstallBurstHooks；Init 成功后调用一次
    void InstallBurstHooksWhenLoaded(InstallHook install);
}
