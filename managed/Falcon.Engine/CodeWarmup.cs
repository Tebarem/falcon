using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using System.Threading;

namespace Falcon;

/// <summary>
/// Compiles a game's code before it is needed, on a thread of its own. .NET compiles a method when it is first
/// called: the first explosion of a game had the frame wait 20 ms for the code of explosions. What is compiled is the
/// game's own methods, and from those what they call of the engine's and of generic code (lists of the game's
/// structs, their sorting). With NativeAOT there is nothing to do.
/// </summary>
[UnconditionalSuppressMessage("Trimming", "IL2026", Justification = "JIT only: the NativeAOT build never gets here")]
[UnconditionalSuppressMessage("Trimming", "IL2070", Justification = "JIT only")]
[UnconditionalSuppressMessage("Trimming", "IL2075", Justification = "JIT only")]
[UnconditionalSuppressMessage("AOT", "IL3050", Justification = "JIT only")]
internal static class CodeWarmup
{
    private const int Most = 20000;  // (methods: never without an end)
    private const BindingFlags All = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic |
                                     BindingFlags.DeclaredOnly;
    private static Thread? s_thread;
    private static volatile bool s_stop;
    private static OpCode[]? s_one, s_two;  // by their byte (the second: after 0xFE)

    public static void Start(Assembly game)
    {
        if (!RuntimeFeature.IsDynamicCodeCompiled)
            return;
        Stop();
        s_stop = false;
        s_thread = new Thread(() => Run(game)) { IsBackground = true, Priority = ThreadPriority.BelowNormal, Name = "Script warm-up" };
        s_thread.Start();
    }

    /// <summary>Before the game's code is unloaded (it can't be while this looks at it).</summary>
    public static void Stop()
    {
        s_stop = true;
        s_thread?.Join();
        s_thread = null;
    }

    private static void Run(Assembly game)
    {
        try
        {
            Codes();
            var seen = new HashSet<MethodBase>();
            var next = new Queue<MethodBase>();
            foreach (Type type in game.GetTypes())
            {
                if (type.ContainsGenericParameters)
                    continue;
                foreach (MethodInfo m in type.GetMethods(All))
                    Add(m, seen, next);
                foreach (ConstructorInfo c in type.GetConstructors(All))
                    Add(c, seen, next);
            }
            Assembly engine = typeof(CodeWarmup).Assembly;
            while (!s_stop && next.TryDequeue(out MethodBase? method))
            {
                try
                {
                    Prepare(method);
                    Called(method, game, engine, seen, next);
                }
                catch (Exception)
                {
                    // (one that can't be: it says so when it is called)
                }
            }
        }
        catch (Exception e)
        {
            Log.Warning($"scripts: not compiled ahead: {e.Message}");
        }
    }

    private static void Add(MethodBase m, HashSet<MethodBase> seen, Queue<MethodBase> next)
    {
        if (!m.IsAbstract && !m.ContainsGenericParameters && seen.Count < Most && seen.Add(m))
            next.Enqueue(m);
    }

    private static void Prepare(MethodBase m)
    {
        Type[] ofType = m.DeclaringType?.GenericTypeArguments ?? Type.EmptyTypes;
        Type[] own = m.IsGenericMethod ? m.GetGenericArguments() : Type.EmptyTypes;
        if (ofType.Length + own.Length == 0)
        {
            RuntimeHelpers.PrepareMethod(m.MethodHandle);
            return;
        }
        var types = new RuntimeTypeHandle[ofType.Length + own.Length];
        for (int i = 0; i < types.Length; ++i)
            types[i] = (i < ofType.Length ? ofType[i] : own[i - ofType.Length]).TypeHandle;
        RuntimeHelpers.PrepareMethod(m.MethodHandle, types);
    }

    // The methods named in its code that aren't compiled already (.NET's own are, but for generic ones).
    private static void Called(MethodBase m, Assembly game, Assembly engine, HashSet<MethodBase> seen, Queue<MethodBase> next)
    {
        byte[]? code = m.GetMethodBody()?.GetILAsByteArray();
        if (code == null)
            return;
        Type[]? ofType = m.DeclaringType is { IsGenericType: true } t ? t.GenericTypeArguments : null;
        Type[]? own = m.IsGenericMethod ? m.GetGenericArguments() : null;
        for (int at = 0; at < code.Length;)
        {
            OpCode op = code[at] == 0xFE && at + 1 < code.Length ? s_two![code[at + 1]] : s_one![code[at]];
            at += Math.Max(op.Size, 1);
            switch (op.OperandType)
            {
                case OperandType.InlineNone:
                    break;
                case OperandType.ShortInlineBrTarget or OperandType.ShortInlineI or OperandType.ShortInlineVar:
                    at += 1;
                    break;
                case OperandType.InlineVar:
                    at += 2;
                    break;
                case OperandType.InlineI8 or OperandType.InlineR:
                    at += 8;
                    break;
                case OperandType.InlineSwitch:
                    at += 4 + 4 * BitConverter.ToInt32(code, at);
                    break;
                case OperandType.InlineMethod or OperandType.InlineTok:
                    int token = BitConverter.ToInt32(code, at);
                    at += 4;
                    if (op.OperandType == OperandType.InlineTok && (token >> 24) is not (0x06 or 0x0A or 0x2B))
                        break;
                    MethodBase? called;
                    try
                    {
                        called = m.Module.ResolveMember(token, ofType, own) as MethodBase;
                    }
                    catch (Exception)
                    {
                        break;
                    }
                    if (called != null && (called.IsGenericMethod || called.DeclaringType is { IsGenericType: true } ||
                                           called.Module.Assembly == game || called.Module.Assembly == engine))
                        Add(called, seen, next);
                    break;
                default:
                    at += 4;
                    break;
            }
        }
    }

    private static void Codes()
    {
        if (s_one != null)
            return;
        var one = new OpCode[256];
        var two = new OpCode[256];
        foreach (FieldInfo f in typeof(OpCodes).GetFields(BindingFlags.Public | BindingFlags.Static))
            if (f.GetValue(null) is OpCode op)
                (op.Size == 2 ? two : one)[op.Value & 0xFF] = op;
        s_two = two;
        s_one = one;
    }
}
