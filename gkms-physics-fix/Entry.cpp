#include "Bindings.hpp"
#include "SwingPhysicsFix.hpp"
#include "SwingSolver.hpp"
#include "MinHook.h"
#include <mutex>

using namespace GakumasLocal;

static bool Hook(void* target, void* detour, void** original) {
    return MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK;
}

// The RE host marks this plugin restart-only. Jobs can be executing on worker
// threads during shutdown, so never unload their code or tear down trampolines.
extern "C" __declspec(dllexport) int StartSwing(int optimize) {
    static std::once_flag once;
    static int result = 0;
    std::call_once(once, [=] {
        UnityResolve::module = GetModuleHandleW(L"GameAssembly.dll");
        if (!UnityResolve::module) return;
        Config::swingSolverMode = optimize ? 2 : 0;
        if (!SwingPhysicsFix::Init() || MH_Initialize() != MH_OK) return;
        HMODULE pinned{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&StartSwing), &pinned)) return;
        bool managed = false;
        SwingPhysicsFix::InstallManagedHooks([&](void* target, void* detour, void** original) {
            return managed = Hook(target, detour, original);
        });
        if (managed) result |= 1;
        if (GetModuleHandleW(L"lib_burst_generated.dll")) {
            if (SwingPhysicsFix::InstallBurstHooks(Hook)) result |= 2;
        } else {
            SwingPhysicsFix::InstallBurstHooksWhenLoaded(Hook);
            result |= 4;
        }
        if (result && SwingPhysicsFix::Solver::Active()) result |= 8;
    });
    Config::enabled.store(result != 0);
    return result;
}

extern "C" __declspec(dllexport) void StopSwing() { Config::enabled.store(false); }
