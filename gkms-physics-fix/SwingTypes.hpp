#pragma once

#include <cstddef>
#include <cstdint>

// 摆动物理用到的游戏数据结构（ActorAnimation.Runtime.dll 的值类型，内存布局与 il2cpp 一致）。
// 各模块直接按这些结构读写游戏缓冲区；Init 时逐字段与 il2cpp 元数据核对（SwingSolver::Init），
// 游戏更新导致布局变化时自动停用相关功能。
namespace GakumasLocal::SwingPhysicsFix {
    struct Float3 {
        float x, y, z;
    };

    // Unity.Mathematics.quaternion（x, y, z, w）
    struct Quat {
        float x, y, z, w;
    };

    // ActorSwingAffineTransform
    struct AffineTx {
        Float3 t;
        Quat r;
    };
    static_assert(sizeof(AffineTx) == 0x1C);

    // ActorSwingJobCollider
    struct Collider {
        std::uint8_t active;
        std::uint8_t type;  // 0 球, 1 胶囊, 2 线段(胶囊), 3 平面, 4 无
        std::uint8_t pad[2];
        std::int32_t collisionMask;
        std::int32_t seatDisableMask;
        Float3 fastHitPosition;
        float fastHitRadius;
        Float3 float3A;
        Float3 float3B;
        float floatA;  // 半径（胶囊为 position 端）/ 平面偏移
        float floatB;  // 胶囊 subPosition 端半径
        Float3 position;
        Float3 subPosition;  // 胶囊另一端 / 平面法线
        float scale;
    };
    static_assert(sizeof(Collider) == 0x58);

    // CollisionInfo：上一步碰撞结果
    struct CollisionInfo {
        Float3 normal;
        Float3 position;
        std::uint8_t hitCheckCount;
        std::uint8_t pad[3];
    };
    static_assert(sizeof(CollisionInfo) == 0x1C);

    // HitInfo：单次碰撞测试结果
    struct HitInfo {
        Float3 normal;
        Float3 position;
        float distance;
    };
    static_assert(sizeof(HitInfo) == 0x1C);

    // UnityEngine.Animations.TransformStreamHandle（ReadWriteTransformHandle 只包这一个字段）
    struct StreamHandle {
        std::uint32_t bindingsVersion;
        std::int32_t handleIndex;
        std::int32_t skeletonIndex;
    };
    static_assert(sizeof(StreamHandle) == 0x0C);

    // UnityEngine.Animations.Rigging.ReadOnlyTransformHandle
    struct ReadOnlyHandle {
        StreamHandle stream;
        std::uint32_t sceneValid;
        std::int32_t sceneIndex;
        std::uint8_t inStream;
        std::uint8_t pad[3];
    };
    static_assert(sizeof(ReadOnlyHandle) == 0x18);

    // ActorSwingJobLimitInfo（Swing 为角度，Slide 为毫米）
    struct LimitInfo {
        std::uint8_t useLimit;
        std::uint8_t pad[3];
        Float3 positive;
        Float3 negative;
    };
    static_assert(sizeof(LimitInfo) == 0x1C);

    // ActorSwingJobReferenceLimitInfo
    struct ReferenceLimitInfo {
        std::uint8_t min[3];
        std::uint8_t max[3];
        std::uint8_t pad[2];
        std::int32_t boneIndex;
    };
    static_assert(sizeof(ReferenceLimitInfo) == 0x0C);

    // ActorSwingJobDynamicBoneCash：预热时判断是否已稳定的最近 5 个位置
    struct BoneCache {
        Float3 t[5];
        std::int32_t start;
    };
    static_assert(sizeof(BoneCache) == 0x40);

    // ActorSwingJobDynamicBone
    struct DynamicBone {
        std::uint8_t active;
        std::uint8_t pad0[3];
        std::int32_t resetType;
        std::int32_t dynamicType;  // 0 Swing（输出旋转），1 Slide（输出位置）
        Collider collider;
        CollisionInfo collision;
        std::int32_t depth;
        std::int32_t parentIndex;
        std::int32_t childIndex;
        Float3 boneAxis;
        float boneLength;
        AffineTx modelingLocalTx;
        AffineTx localTx;
        Quat defaultRotation;
        AffineTx selfTx;
        AffineTx parentTx;
        Float3 childSpeed;
        StreamHandle driven;
        ReadOnlyHandle parent;
        float damping;
        float stiffness;
        float spring;
        float pendulum;
        float pendulumRange;
        float mass;
        float axisAddXToY;
        float axisAddXToZ;
        float wind;
        std::uint8_t syncProperties[0x1D0];  // 11 个同步属性句柄，求解器不读写
        std::uint8_t useWindGlobalForce;
        std::uint8_t pad1[3];
        LimitInfo limit;
        float rootWeight;
        float seatDynamicCorrection;
        std::uint8_t useArmCorrection;
        std::uint8_t pad2[3];
        std::int32_t prewarmCount;
        ReferenceLimitInfo referenceLimit;
        BoneCache cachedTransform;
    };
    static_assert(offsetof(DynamicBone, collider) == 0x0C);
    static_assert(offsetof(DynamicBone, collision) == 0x64);
    static_assert(offsetof(DynamicBone, depth) == 0x80);
    static_assert(offsetof(DynamicBone, boneAxis) == 0x8C);
    static_assert(offsetof(DynamicBone, modelingLocalTx) == 0x9C);
    static_assert(offsetof(DynamicBone, localTx) == 0xB8);
    static_assert(offsetof(DynamicBone, defaultRotation) == 0xD4);
    static_assert(offsetof(DynamicBone, selfTx) == 0xE4);
    static_assert(offsetof(DynamicBone, parentTx) == 0x100);
    static_assert(offsetof(DynamicBone, childSpeed) == 0x11C);
    static_assert(offsetof(DynamicBone, driven) == 0x128);
    static_assert(offsetof(DynamicBone, parent) == 0x134);
    static_assert(offsetof(DynamicBone, damping) == 0x14C);
    static_assert(offsetof(DynamicBone, wind) == 0x16C);
    static_assert(offsetof(DynamicBone, useWindGlobalForce) == 0x340);
    static_assert(offsetof(DynamicBone, limit) == 0x344);
    static_assert(offsetof(DynamicBone, rootWeight) == 0x360);
    static_assert(offsetof(DynamicBone, prewarmCount) == 0x36C);
    static_assert(offsetof(DynamicBone, referenceLimit) == 0x370);
    static_assert(offsetof(DynamicBone, cachedTransform) == 0x37C);
    static_assert(sizeof(DynamicBone) == 0x3BC);

    // ActorSwingJobChainBone：同一深度相邻两根骨骼之间的横向连线（裙摆等）
    struct ChainBone {
        Collider collider;
        CollisionInfo collision;
        std::int32_t dynamicBoneIndex;
        std::int32_t chainOffsetIndex;
        std::int32_t depth;
        float smoothing;
        std::uint8_t around;
        std::uint8_t pad[3];
        float initialLoopLength;
    };
    static_assert(offsetof(ChainBone, dynamicBoneIndex) == 0x74);
    static_assert(offsetof(ChainBone, initialLoopLength) == 0x88);
    static_assert(sizeof(ChainBone) == 0x8C);

    // ActorAnimationManagePropertyData：每帧从动画属性读取的整体参数
    struct ManageData {
        float weight;
        float modelingPoseWeight;
        float swingPowerWeight;
        float swingBreastPowerWeight;
        float swingBreastCorrectionPowerWeight;
        float rootWeight;
        float rootHorizontalWeight;
        float rootVerticalWeight;
        Float3 globalForce;
        Float3 windDirection;
        float windPower;
        float windFluctuation;
        float windWaveAmplitude;
        float windWaveFrequency;
        float windWavePhase;
        float windRangeMax;
        float windRangeMin;
        float windRangeFrequency;
        float windRangePhase;
        float randomPower;
        float randomFluctuation;
        std::int32_t prewarmCount;
    };
    static_assert(sizeof(ManageData) == 0x68);

    // Unity.Collections 的 UnsafeList<T> 头部（NativeList 字段里存的是指向它的指针）
    struct UnsafeListHead {
        std::uint8_t* ptr;
        std::int32_t length;
        std::int32_t capacity;
    };

    // UnityEngine.Animations.AnimationStream（uint + 6 个指针）
    struct AnimationStream {
        std::uint32_t bindingsVersion;
        std::uint32_t pad;
        void* constant;
        void* input;
        void* output;
        void* workspace;
        void* inputStreamAccessor;
        void* animationHandleBinder;
    };
    static_assert(sizeof(AnimationStream) == 0x38);
}
