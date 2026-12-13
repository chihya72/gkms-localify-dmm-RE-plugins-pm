#pragma once
#include <windows.h>
#undef near
#undef far
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <unordered_map>

// Only the IL2CPP metadata operations used by the original swing modules.
// Metadata is resolved during startup. Animation jobs never call into the CLR.
namespace GakumasLocal {
namespace Config {
    inline std::atomic_bool enabled{false};
    inline int swingSolverMode = 0;
}
namespace Log {
    inline void Info(const char* text) { OutputDebugStringA(text); }
    inline void Error(const char* text) { Info(text); }
    inline void InfoFmt(const char* format, auto... args) {
        char text[512]{};
        std::snprintf(text, sizeof(text), format, args...);
        Info(text);
    }
    inline void ErrorFmt(const char* format, auto... args) { InfoFmt(format, args...); }
}
}
namespace UnityResolve {
    inline HMODULE module = nullptr;
    template<class T, class... Args> T Invoke(const char* name, Args... args) {
        const auto fn = reinterpret_cast<T(*)(Args...)>(GetProcAddress(module, name));
        if (fn) return fn(args...);
        if constexpr (!std::is_void_v<T>) return {};
    }
    struct Field { std::ptrdiff_t offset; };
    struct Class {
        void* address{};
        template<class T> T* Get(const char* name) {
            auto field = Invoke<void*>("il2cpp_class_get_field_from_name", address, name);
            if (!field) return nullptr;
            static thread_local T out;
            out.offset = Invoke<std::ptrdiff_t>("il2cpp_field_get_offset", field);
            return &out;
        }
    };
}
namespace GakumasLocal::Il2cppUtils {
    using UnityResolve::Invoke;
    inline void* il2cpp_resolve_icall(const char* signature) {
        return Invoke<void*>("il2cpp_resolve_icall", signature);
    }
    inline UnityResolve::Class* GetClass(const char* assembly, const char* ns, const char* name) {
        static std::unordered_map<void*, UnityResolve::Class> classes;
        auto domain = Invoke<void*>("il2cpp_domain_get");
        if (!domain) return nullptr;
        size_t count{};
        auto list = Invoke<void**>("il2cpp_domain_get_assemblies", domain, &count);
        for (size_t i = 0; list && i < count; ++i) {
            auto image = Invoke<void*>("il2cpp_assembly_get_image", list[i]);
            auto file = image ? Invoke<const char*>("il2cpp_image_get_name", image) : nullptr;
            if (!file || std::strcmp(file, assembly)) continue;
            auto klass = Invoke<void*>("il2cpp_class_from_name", image, ns, name);
            if (klass) return &classes.try_emplace(klass, UnityResolve::Class{klass}).first->second;
        }
        return nullptr;
    }
    inline void* GetMethodPointer(const char* assembly, const char* ns, const char* name, const char* method) {
        auto klass = GetClass(assembly, ns, name);
        if (!klass) return nullptr;
        auto info = Invoke<void**>("il2cpp_class_get_method_from_name", klass->address, method,
            std::strcmp(method, "ProcessAnimation") == 0 ? 1 : -1);
        return info ? *info : nullptr;
    }
}
