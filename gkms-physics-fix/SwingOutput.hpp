#pragma once

#include <cstdint>
#include <vector>

// 摆动骨骼输出的采样与插值。
//
// 物理按 60 Hz 推进，渲染帧率更高时，每推进一步就把游戏写入动画流的骨骼姿态（相对父骨骼的局部旋转/位置）
// 记下来；两步之间的帧不再运行物理，直接在最近两次采样之间平滑过渡并写回动画流。
// 这样头发每帧都平滑移动，代价是摆动比身体晚最多一步（约 16 ms）。
//
// 游戏写入的骨骼（反编译 ProcessDynamicBones / ProcessBreastBones 确认，只有这两处写流）：
//   - DynamicBone：active 且有子骨骼时，子骨骼为 Swing 型写本骨骼旋转，否则写子骨骼位置
//   - BreastBone：左右两个 breast 句柄的旋转
namespace GakumasLocal::SwingPhysicsFix::Output {
    struct Entry {
        void* handle;        // TransformStreamHandle*（位于物理缓冲区内）
        std::uint32_t kind;  // 0 局部旋转，1 局部位置
        float value[4];
    };

    struct Sample {
        std::vector<Entry> entries;
        bool valid = false;
    };

    // il2cpp 就绪后调用：解析字段偏移和动画流读写函数。
    bool Init();
    bool Ready();

    // 在游戏刚写完输出之后调用：列出本帧写入的骨骼并读取它们的局部姿态。
    bool Capture(void* skeleton, void* stream, Sample& out);

    // 句柄是否仍可直接写入（动画绑定未变化）。
    bool CanWrite(const Sample& sample, void* stream);

    // 写入 from→to 之间 alpha 处的姿态。两次采样的骨骼列表不一致时直接写 to。
    void WriteBlend(const Sample& from, const Sample& to, float alpha, void* stream);
}
