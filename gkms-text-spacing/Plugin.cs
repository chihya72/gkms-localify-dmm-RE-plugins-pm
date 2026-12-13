using System.Reflection;
using System.Runtime.InteropServices;
using Gkms.Sdk;

namespace Gkms.Plugins.TextSpacing;

public sealed class Plugin : ILocalifyPlugin, IPluginDiagnostics
{
    private const string Tmp = "Unity.TextMeshPro", Text = "TMPro.TMP_Text";
    private static readonly Dictionary<object, (object? Body, object? Ruby, object? Speaker)> stories = new();
    private static readonly HashSet<string> mixedTranslations = new(StringComparer.Ordinal);
    private static readonly HashSet<string> warnings = new();
    public IReadOnlyList<string> Warnings => warnings.ToArray();
    private static FieldInfo spacing = null!, buffer = null!, length = null!;
    [DllImport("GameAssembly.dll", CallingConvention = CallingConvention.Cdecl)]
    private static extern int il2cpp_array_element_size(nint klass);

    public void Start(IPluginContext context)
    {
        var tmp = context.RequireType(Tmp, Text);
        FieldInfo Field(string name) => tmp.GetField(name, GameMethods.Declared) ?? throw new MissingFieldException(name);
        spacing = Field("m_characterSpacing");
        buffer = Field("m_TextProcessingArray");
        length = Field("m_InternalTextProcessingArraySize");
        MethodInfo Handler(string name) => GameMethods.Handler<Plugin>(name);
        void Bind(MethodInfo target) => context.PatchAdvanced(target, Handler(nameof(Begin)), finalizer: Handler(nameof(Restore)));
        Bind(context.Require(Tmp, "TMPro.TextMeshProUGUI", "GenerateTextMesh"));
        Bind(context.Require(Tmp, "TMPro.TextMeshPro", "GenerateTextMesh"));
        Bind(tmp.GetMethods(GameMethods.Declared).Single(m => m.Name == "CalculatePreferredValues" && m.GetParameters().Length == 4));
        context.Patch(context.Require("ADV.Runtime", "Campus.ADV.ADVEngine", "OnPlay"), Handler(nameof(Stop)), Handler(nameof(Play)));
        context.Patch(context.Require("ADV.Runtime", "Campus.ADV.ADVEngine", "OnStop"), Handler(nameof(Stop)));

        // Observe changes made by the translation plugin without loading another copy of its dictionaries.
        foreach (var method in tmp.GetMethods(GameMethods.Declared).Where(m => m.Name is "set_text" or "SetText" &&
            m.GetParameters() is [{ ParameterType.FullName: "System.String" }] or
                [{ ParameterType.FullName: "System.String" }, { ParameterType.FullName: "System.Boolean" }]))
            context.Patch(method, Handler(nameof(BeforeText)), Handler(nameof(AfterText)), priority: 1100);
    }

    public static void BeforeText(string? __0, out string? __state) => __state = __0;
    public static void AfterText(string? __0, string? __state)
    {
        if (__0 != null && __0 != __state && __0.Any(c => Mixed(c))) mixedTranslations.Add(__0);
    }

    public static void Stop(object __instance) => stories.Remove(__instance);
    public static void Play(object __instance)
    {
        if (Interop.Get(__instance, "UI") is not { } ui ||
            Interop.Get(ui, "MessageContainer") is not { } container) return;
        var message = Interop.Get(container, "MessageText");
        var body = message != null && Convert.ToInt32(Interop.Get(__instance, "EngineType")) == 0 ?
            Interop.Get(message, "TargetTMP") : null;
        var ruby = message == null ? null : Interop.Get(message, "RubyTMP");
        var name = Interop.Get(container, "_nameLabel");
        stories[__instance] = (body, ruby, name);
        foreach (var label in new[] { body, ruby, name })
            if (label != null) Interop.Call(label, "SetAllDirty");
    }

    private static bool Mixed(int c) => c is >= 0x3041 and <= 0x309f or >= 0x30a1 and <= 0x30fa
        or >= 0xff66 and <= 0xff9f or >= 0xac00 and <= 0xd7a3;

    private static bool Chinese(object label)
    {
        if (length.GetValue(label) is not int count || count <= 0 || buffer.GetValue(label) is not { } array) return false;
        // IL2CPP x64 array header followed by TMP TextProcessingElement (type, unicode, index, length).
        // Avoid constructing a boxed IL2CPP object for every character.
        var pointer = Interop.PointerOf(array);
        if (pointer == IntPtr.Zero || IntPtr.Size != 8 || (long)count > Marshal.ReadInt64(pointer, 24) ||
            count > (int.MaxValue - 36) / 16 || il2cpp_array_element_size(Marshal.ReadIntPtr(pointer)) != 16) return false;
        int At(int index) => Marshal.ReadInt32(pointer, 36 + index * 16);
        bool han = false, mixed = false;
        for (int i = 0; i < count; i++)
        {
            int c = At(i);
            if (c == 0) break;
            if (c == '<')
            {
                int end = i + 1;
                while (end < count && At(end) is not (0 or '<' or '>')) end++;
                if (end < count && At(end) == '>') { i = end; continue; }
            }
            mixed |= Mixed(c);
            han |= c is >= 0x3400 and <= 0x4dbf or >= 0x4e00 and <= 0x9fff or
                >= 0xf900 and <= 0xfaff or >= 0x20000 and <= 0x323af;
        }
        GC.KeepAlive(array);
        return han && (!mixed || Interop.Get(label, "text") is string text && mixedTranslations.Contains(text));
    }

    private static float? Target(object label)
    {
        foreach (var story in stories.Values)
        {
            if (Equals(label, story.Ruby) || Equals(label, story.Speaker)) return 12f;
            if (Equals(label, story.Body)) return 6f;
        }
        if (!Chinese(label)) return null;
        return Interop.Get(label, "outlineWidth") is float width && width > 0 &&
            Interop.Get(label, "outlineColor") is { } color && Convert.ToByte(Interop.Get(color, "a")) != 0 ? 8f : 0f;
    }

    public static void Begin(object __instance, out (float Before, float Applied)? __state)
    {
        __state = null;
        try
        {
            if (Target(__instance) is not float target || spacing.GetValue(__instance) is not float old || old == target) return;
            spacing.SetValue(__instance, target);
            __state = (old, target);
        }
        catch (Exception error) { warnings.Add("字距沿用原值。" + error.GetBaseException().Message); }
    }

    public static void Restore(object __instance, (float Before, float Applied)? __state)
    {
        if (__state is { } state && spacing.GetValue(__instance) is float current && current == state.Applied)
            spacing.SetValue(__instance, state.Before);
    }

    public void Dispose()
    {
        stories.Clear();
        mixedTranslations.Clear();
        warnings.Clear();
    }
}
