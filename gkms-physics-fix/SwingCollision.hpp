#pragma once

#include "SwingTypes.hpp"

#include <cstdint>
#include <string>
#include <vector>

// 摆动骨骼碰撞的复刻与改进（供自研求解器 SwingSolver 调用）。
//
// 游戏每一步物理里，每根 DynamicBone 的末端（以及裙摆 ChainBone 的横向连线）会和身体的静态碰撞体
// 逐个测试，碰到就推到“最近的表面”，只处理一轮。这会带来：麻花辫越过手臂中线后被推到另一侧（翻面）、
// 两个碰撞体夹角处推出一个又推进另一个（穿模）、快速运动时一步跨过细碰撞体（穿透）、
// 贴着碰撞体时速度仍朝内导致黏住后突然弹开。增强模式按上一步的相对位置修正这些情况，加入软接触、贴身力度，
// 另外加入重力：被抬高的末端按真实重力加速度落回静止造型的高度。
// 游戏的几何测试、类型 / 掩码 / 快速球判定、弹簧长度约束、碰撞体更新按反编译逐项移植成 C++（与游戏逐位相同）。
namespace GakumasLocal::SwingPhysicsFix::Collision {
    // 每个角色一份：上一步结束时各骨骼碰撞体、身体碰撞体的状态（增强模式用）。
    struct Memory {
        std::vector<Collider> bones;
        std::vector<std::uint8_t> boneValid;
        std::vector<float> gravity;  // 每根骨骼末端的重力下落速度（米/步）
        std::vector<Collider> chains;
        std::vector<std::uint8_t> chainValid;
        std::vector<Collider> statics;
        bool staticsValid = false;

        void Clear();
    };

    enum class Mode {
        Port,      // 1:1 复刻
        Enhanced,  // 复刻 + 改进
    };

    // il2cpp 就绪后调用：解析并核对字段偏移。
    bool Init();

    // 在当前线程上为一步物理启用接管；析构时记下本步的身体碰撞体。
    // stepFraction：本步时长 / (1/60 秒)。软接触、贴身力度、重力的“每步”量按它换算（游戏步长为 1）。
    class Scope {
    public:
        Scope(void* skeleton, Memory* memory, Mode mode, float stepFraction = 1.0f);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        bool owner_ = false;
    };

    // 本 Scope 内，按骨骼下标（子骨）非 0 的骨骼不做“贴身力度”：碰到身体 / 环链连线碰到身体时，朝身体的速度按游戏原样保留。
    // Scope 析构时清空。连续模式的衣物链用
    void SetBodyPullExempt(const std::uint8_t* flags);

    // 在 Scope 内按 Scope 的模式处理并维护碰撞记忆，不在 Scope 内时按复刻处理。
    // ActorSwingCollisionUtility.CheckDynamicCollision：一根骨骼末端与身体碰撞体
    void Dynamic(UnsafeListHead* statics, DynamicBone* child, bool seated, AffineTx* selfTx, AffineTx* childTx);
    // ActorSwingCollisionUtility.CheckChainCollision：一段环链连线与身体碰撞体
    void Chain(UnsafeListHead* statics, ChainBone* chain, AffineTx* selfTx, AffineTx* subTx, DynamicBone* head,
               DynamicBone* bone, DynamicBone* subBone, ManageData* manage, AffineTx* hips, bool seated, bool isCmmn,
               float invScale);
    // 游戏的 ActorSwingColliderUtility.UpdateCollider（C++ 移植；参数按值传入，函数内的修改不影响调用方）
    void UpdateCollider(Collider* collider, Float3 position, Float3 subPosition, Quat rotation);

    // 统计信息（写日志用），调用后清零
    std::string TakeStats();
}
