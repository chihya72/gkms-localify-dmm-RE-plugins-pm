#pragma once

#include "SwingCollision.hpp"
#include "SwingTypes.hpp"

#include <string>

// 自研摆动物理求解器（“物理优化”：DynamicBone 驱动的头发、裙子、饰品）。
//
// 在 ActorAnimationSwingJobSkeleton.ProcessAnimation 这一层接管：入口（Burst 或 IL2CPP 版 ProcessAnimation 的 hook）
// 由 SwingPhysicsFix 安装，这里按游戏的流程自己准备 manage / rootTx / hipsTx / 身高修正，调用游戏的
// ProcessStaticBones、ProcessBreastBones，DynamicBone 由求解器计算。本模块不依赖平台（平台专用的部分在接入层）。
//
// 连续模式：每帧按真实时间以不超过 1/120 秒的子步推进，把游戏的每步规则换算成连续的弹簧-阻尼模型，按子步精确积分；
// 直接读写游戏的物理缓冲区（childSpeed 保持“每 1/60 秒位移”的单位），随时可以切回原版。胸部物理仍按 60 Hz 推进。
// 碰撞走 SwingCollision 的复刻 / 增强实现。
namespace GakumasLocal::SwingPhysicsFix::Solver {
    // 游戏子函数的输入（与游戏 ProcessAnimation 传给 ProcessStaticBones / ProcessBreastBones 的参数相同）
    struct FrameInputs {
        void* skeleton;
        AnimationStream* stream;
        ManageData* manage;
        const AffineTx* root;
        const AffineTx* hips;
        Float3 heightPos;
        float heightScale;
    };
    // 返回 false 表示这一次没有可用的实现（例如入口不是 Burst 版），由求解器改用 IL2CPP 版
    using GameStepFn = bool (*)(const FrameInputs& in);

    // il2cpp 就绪后调用：核对结构布局，解析游戏函数（ProcessStaticBones / ProcessBreastBones 默认用 IL2CPP 版）。
    // 返回 false 表示不可用（保持原版）。
    bool Init();

    // 接入层找到更快的实现（Burst 版）时设置，优先调用；传 nullptr 只用 IL2CPP 版。
    void SetGameFunctions(GameStepFn staticBones, GameStepFn breastBones, const char* source);

    // 用户选了物理优化、初始化成功、且没有因异常停用
    bool Active();

    // 一次 ProcessAnimation（由 SwingPhysicsFix 调用）
    struct Call {
        void* skeleton;
        void* stream;                 // AnimationStream*
        Collision::Memory* memory;    // 本角色的碰撞记忆（增强碰撞用；nullptr 表示按原版规则）
        float deltaTime;              // 本帧时长（已校验）
        void (*original)(void* context);  // 原版 ProcessAnimation（无法求解时调用）
        void* context;
    };

    // 代替游戏的 ProcessAnimation 执行一次。返回 false 表示出现异常（已自动停用，之后走原版）。
    bool ProcessAnimation(const Call& call);

    // 统计信息（写日志用），调用后清零；没有数据时返回空字符串
    std::string TakeStats();
}
