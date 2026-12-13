#include "Bindings.hpp"
#include "SwingOutput.hpp"


#include <cmath>
#include <cstring>

// 插件 Release 整体按 /Os 编译；每帧都跑的输出插值改为偏向速度。只影响本文件
#ifdef _MSC_VER
#pragma optimize("t", on)
#endif

namespace GakumasLocal::SwingPhysicsFix::Output {
    namespace {
        constexpr std::ptrdiff_t kObjectHeaderSize = 0x10;
        constexpr std::int32_t kInvalidIndex = -1;

        struct UnsafeListHead {
            std::uint8_t* ptr;
            std::int32_t length;
            std::int32_t capacity;
        };

        // UnityEngine.Animations.TransformStreamHandle
        struct StreamHandle {
            std::uint32_t bindingsVersion;
            std::int32_t handleIndex;
            std::int32_t skeletonIndex;
        };

        using ReadFn = void (*)(void* handle, void* stream, float* out);
        using WriteFn = void (*)(void* handle, void* stream, float* value);

        ReadFn getLocalRotation = nullptr;
        WriteFn setLocalRotation = nullptr;
        ReadFn getLocalPosition = nullptr;
        WriteFn setLocalPosition = nullptr;

        struct Layout {
            std::size_t skeletonDynamicBones = 0;
            std::size_t skeletonBreastBones = 0;
            std::size_t dynamicSize = 0;
            std::size_t dynActive = 0;
            std::size_t dynChildIndex = 0;
            std::size_t dynDynamicType = 0;
            std::size_t dynDriven = 0;
            std::size_t breastSize = 0;
            std::size_t breastLeft = 0;
            std::size_t breastRight = 0;
            std::size_t settingBreast = 0;
        };
        Layout L{};
        bool ready = false;

        std::ptrdiff_t FieldOffset(UnityResolve::Class* klass, const char* name) {
            const auto field = klass ? klass->Get<UnityResolve::Field>(name) : nullptr;
            if (!field || field->offset < kObjectHeaderSize) return -1;
            return field->offset - kObjectHeaderSize;
        }

        bool Assign(std::size_t& out, std::ptrdiff_t value) {
            if (value < 0) return false;
            out = static_cast<std::size_t>(value);
            return true;
        }

        std::size_t ValueSize(UnityResolve::Class* klass) {
            if (!klass) return 0;
            const auto size = UnityResolve::Invoke<std::int32_t, void*, void*>("il2cpp_class_value_size", klass->address, nullptr);
            return size > 0 ? static_cast<std::size_t>(size) : 0;
        }

        UnityResolve::Class* ActorClass(const char* name) {
            return Il2cppUtils::GetClass("ActorAnimation.Runtime.dll", "ActorAnimation", name);
        }

        std::uint32_t StreamVersion(void* stream) {
            std::uint32_t version;
            std::memcpy(&version, stream, sizeof(version));
            return version;
        }

        bool Usable(const void* handle, std::uint32_t streamVersion) {
            const auto h = static_cast<const StreamHandle*>(handle);
            return h->bindingsVersion == streamVersion && h->handleIndex != kInvalidIndex && h->skeletonIndex != kInvalidIndex;
        }

        void Add(std::vector<Entry>& entries, void* handle, std::uint32_t kind, void* stream, std::uint32_t version) {
            if (!Usable(handle, version)) return;
            Entry e{ handle, kind, { 0.0f, 0.0f, 0.0f, 1.0f } };
            if (kind == 0) getLocalRotation(handle, stream, e.value);
            else getLocalPosition(handle, stream, e.value);
            entries.push_back(e);
        }

        UnsafeListHead* List(void* skeleton, std::size_t offset) {
            return *reinterpret_cast<UnsafeListHead**>(static_cast<std::uint8_t*>(skeleton) + offset);
        }
    }

    bool Init() {
        if (ready) return true;
        getLocalRotation = reinterpret_cast<ReadFn>(Il2cppUtils::il2cpp_resolve_icall(
            "UnityEngine.Animations.TransformStreamHandle::GetLocalRotationInternal_Injected(UnityEngine.Animations.TransformStreamHandle&,UnityEngine.Animations.AnimationStream&,UnityEngine.Quaternion&)"));
        setLocalRotation = reinterpret_cast<WriteFn>(Il2cppUtils::il2cpp_resolve_icall(
            "UnityEngine.Animations.TransformStreamHandle::SetLocalRotationInternal_Injected(UnityEngine.Animations.TransformStreamHandle&,UnityEngine.Animations.AnimationStream&,UnityEngine.Quaternion&)"));
        getLocalPosition = reinterpret_cast<ReadFn>(Il2cppUtils::il2cpp_resolve_icall(
            "UnityEngine.Animations.TransformStreamHandle::GetLocalPositionInternal_Injected(UnityEngine.Animations.TransformStreamHandle&,UnityEngine.Animations.AnimationStream&,UnityEngine.Vector3&)"));
        setLocalPosition = reinterpret_cast<WriteFn>(Il2cppUtils::il2cpp_resolve_icall(
            "UnityEngine.Animations.TransformStreamHandle::SetLocalPositionInternal_Injected(UnityEngine.Animations.TransformStreamHandle&,UnityEngine.Animations.AnimationStream&,UnityEngine.Vector3&)"));

        const auto skeleton = ActorClass("ActorAnimationSwingJobSkeleton");
        const auto dynamic = ActorClass("ActorSwingJobDynamicBone");
        const auto breast = ActorClass("ActorSwingJobBreastBone");
        const auto setting = ActorClass("ActorSwingJobBreastBoneSetting");
        const auto rwHandle = Il2cppUtils::GetClass("Unity.Animation.Rigging.dll", "UnityEngine.Animations.Rigging", "ReadWriteTransformHandle");
        const auto streamHandle = Il2cppUtils::GetClass("UnityEngine.AnimationModule.dll", "UnityEngine.Animations", "TransformStreamHandle");

        bool ok = getLocalRotation && setLocalRotation && getLocalPosition && setLocalPosition;
        ok &= Assign(L.skeletonDynamicBones, FieldOffset(skeleton, "dynamicBones"));
        ok &= Assign(L.skeletonBreastBones, FieldOffset(skeleton, "breastBones"));
        ok &= Assign(L.dynActive, FieldOffset(dynamic, "active"));
        ok &= Assign(L.dynChildIndex, FieldOffset(dynamic, "childIndex"));
        ok &= Assign(L.dynDynamicType, FieldOffset(dynamic, "dynamicType"));
        ok &= Assign(L.dynDriven, FieldOffset(dynamic, "driven"));
        ok &= Assign(L.breastLeft, FieldOffset(breast, "leftBreastSetting"));
        ok &= Assign(L.breastRight, FieldOffset(breast, "rightBreastSetting"));
        ok &= Assign(L.settingBreast, FieldOffset(setting, "breast"));
        L.dynamicSize = ValueSize(dynamic);
        L.breastSize = ValueSize(breast);
        ok &= L.dynamicSize && L.breastSize;
        // ReadWriteTransformHandle 只包一个 TransformStreamHandle；两者布局必须与 StreamHandle 一致
        ok &= FieldOffset(rwHandle, "m_Handle") == 0 && ValueSize(rwHandle) == sizeof(StreamHandle);
        ok &= FieldOffset(streamHandle, "m_AnimatorBindingsVersion") == 0 &&
              FieldOffset(streamHandle, "handleIndex") == 4 && FieldOffset(streamHandle, "skeletonIndex") == 8;

        ready = ok;
        if (!ok) Log::Error("SwingOutput: unavailable, interpolation disabled");
        return ok;
    }

    bool Ready() {
        return ready;
    }

    bool Capture(void* skeleton, void* stream, Sample& out) {
        out.entries.clear();
        out.valid = false;
        if (!ready || !skeleton || !stream) return false;
        const auto version = StreamVersion(stream);

        if (const auto dyn = List(skeleton, L.skeletonDynamicBones); dyn && dyn->ptr) {
            const auto count = dyn->length;
            for (std::int32_t i = 0; i < count; ++i) {
                const auto bone = dyn->ptr + static_cast<std::size_t>(i) * L.dynamicSize;
                if (!bone[L.dynActive]) continue;
                std::int32_t childIndex;
                std::memcpy(&childIndex, bone + L.dynChildIndex, 4);
                if (childIndex < 0 || childIndex >= count) continue;
                const auto child = dyn->ptr + static_cast<std::size_t>(childIndex) * L.dynamicSize;
                std::int32_t childType;
                std::memcpy(&childType, child + L.dynDynamicType, 4);
                if (childType == 0) Add(out.entries, bone + L.dynDriven, 0, stream, version);
                else Add(out.entries, child + L.dynDriven, 1, stream, version);
            }
        }

        if (const auto breast = List(skeleton, L.skeletonBreastBones); breast && breast->ptr) {
            for (std::int32_t i = 0; i < breast->length; ++i) {
                const auto element = breast->ptr + static_cast<std::size_t>(i) * L.breastSize;
                Add(out.entries, element + L.breastLeft + L.settingBreast, 0, stream, version);
                Add(out.entries, element + L.breastRight + L.settingBreast, 0, stream, version);
            }
        }

        out.valid = true;
        return true;
    }

    bool CanWrite(const Sample& sample, void* stream) {
        if (!ready || !sample.valid || !stream) return false;
        const auto version = StreamVersion(stream);
        for (const auto& e : sample.entries) {
            if (!Usable(e.handle, version)) return false;
        }
        return true;
    }

    void WriteBlend(const Sample& from, const Sample& to, float alpha, void* stream) {
        if (!ready || !to.valid || !stream) return;
        const bool matched = from.valid && from.entries.size() == to.entries.size();
        const float a = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
        for (std::size_t i = 0; i < to.entries.size(); ++i) {
            const Entry& t = to.entries[i];
            float v[4] = { t.value[0], t.value[1], t.value[2], t.value[3] };
            if (matched && from.entries[i].handle == t.handle && from.entries[i].kind == t.kind && a < 1.0f) {
                const float* f = from.entries[i].value;
                if (t.kind == 0) {
                    // 四元数归一化线性插值（相邻两步的角度差很小，与球面插值几乎相同），先取同半球
                    const float d = f[0] * t.value[0] + f[1] * t.value[1] + f[2] * t.value[2] + f[3] * t.value[3];
                    const float s = d < 0.0f ? -1.0f : 1.0f;
                    float lenSq = 0.0f;
                    for (int k = 0; k < 4; ++k) {
                        v[k] = f[k] * (1.0f - a) + t.value[k] * s * a;
                        lenSq += v[k] * v[k];
                    }
                    if (lenSq > 1e-12f) {
                        const float inv = 1.0f / std::sqrt(lenSq);
                        for (float& c : v) c *= inv;
                    }
                    else {
                        std::memcpy(v, t.value, sizeof(v));
                    }
                }
                else {
                    for (int k = 0; k < 3; ++k) v[k] = f[k] + (t.value[k] - f[k]) * a;
                }
            }
            if (t.kind == 0) setLocalRotation(t.handle, stream, v);
            else setLocalPosition(t.handle, stream, v);
        }
    }
}
