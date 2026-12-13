using System.Runtime.InteropServices;
using Gkms.Sdk;

namespace Gkms.Plugins.PhysicsFix;

public sealed class Plugin : ILocalifyPlugin, IPluginDiagnostics
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int StartNative(int enhanced);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void StopNative();
    private StopNative? stop;
    private readonly List<string> warnings = new();
    public IReadOnlyList<string> Warnings => warnings;

    public void Start(IPluginContext context)
    {
        if (!OperatingSystem.IsWindows() || RuntimeInformation.ProcessArchitecture != Architecture.X64)
            throw new PlatformNotSupportedException("需要 DMM x64");
        var enhanced = context.Option("enhanced", false);
        var lib = NativeLibrary.Load(Path.Combine(context.Services().PackageDirectory, "PM.Swing.dll"));
        try
        {
            var start = Marshal.GetDelegateForFunctionPointer<StartNative>(NativeLibrary.GetExport(lib, "StartSwing"));
            var shutdown = Marshal.GetDelegateForFunctionPointer<StopNative>(NativeLibrary.GetExport(lib, "StopSwing"));
            var status = start(enhanced ? 1 : 0);
            if (status == 0) throw new InvalidOperationException("物理初始化失败，保留游戏原逻辑。");
            stop = shutdown;
            if ((status & 1) == 0) warnings.Add("IL2CPP 动画入口未接入。");
            if ((status & 6) == 0) warnings.Add("未识别 Burst 动画入口，Burst 路径未修复。");
            if (enhanced && (status & 8) == 0) warnings.Add("增强求解器不可用，已回退到固定步长。");
            string mode = (status & 8) != 0 ? "增强求解器" : "60 Hz 插值";
            string burst = (status & 2) != 0 ? "已接入" : (status & 4) != 0 ? "等待模块加载" : "未接入";
            context.Log($"摆动物理初始化完成，{mode}，Burst {burst}。");
        }
        finally { NativeLibrary.Free(lib); } // StartSwing pins the module before installing callbacks.
    }

    public void Dispose() { stop?.Invoke(); stop = null; }
}
