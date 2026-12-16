// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 窄子组（< 32 道）上的 warp 32 精确模拟：生产改写 pass（S2ANarrowWarp）改出的实际 IR 按工作组逐线程执行，屏障处全体同步；
//   期望按 Switch 32 道 warp 语义独立算（warp = 工作组线性序号 / 32，末尾 warp 不满），不调翻译器求值。
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using Ryujinx.Graphics.Shader.Translation.Transforms;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

static class Program
{
    const int Sx = 16, Sy = 5, Threads = Sx * Sy;   // 80 线程：两个满 warp + 一个 16 道的半 warp

    sealed class Accessor(int subgroup) : IGpuAccessor
    {
        public ReadOnlySpan<ulong> GetCode(ulong address, int minimumSize) => throw new NotSupportedException();
        public int QuerySamplerArrayLengthFromPool() => throw new NotSupportedException();
        public int QueryTextureArrayLengthFromBuffer(int slot) => throw new NotSupportedException();
        public int QueryTextureArrayLengthFromPool() => throw new NotSupportedException();
        public SetBindingPair CreateConstantBufferBinding(int index) => new(0, index + 1);
        public SetBindingPair CreateStorageBufferBinding(int index) => new(1, index);
        public SetBindingPair CreateImageBinding(int count, bool isBuffer) => new(3, 0);
        public SetBindingPair CreateTextureBinding(int count, bool isBuffer) => new(2, 0);
        public int QueryHostSubgroupSize() => subgroup;
    }

    static int failures;

    static void Check(bool ok, string what)
    {
        if (!ok)
        {
            failures++;
            Console.WriteLine("FAIL " + what);
        }
    }

    // 被测程序（模仿翻译器前端对 SHFL / VOTE / S2R 发出的原生 IR），返回各结果的目的操作数
    static (List<Function> funcs, Dictionary<string, Operand> outs) Build()
    {
        EmitterContext c = new();
        Operand tx = c.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(0));
        Operand ty = c.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(1));
        Operand v = c.IAdd(c.IAdd(c.IMultiply(tx, Const(7)), c.IMultiply(ty, Const(1000))), Const(3));
        Operand lane = c.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
        Operand p = c.ICompareEqual(c.BitwiseAnd(c.ShiftRightU32(v, Const(1)), Const(1)), Const(0));
        var outs = new Dictionary<string, Operand>
        {
            ["lane"] = lane,
            ["shfl5"] = c.Shuffle(v, Const(5)),
            ["shflxor17"] = c.Shuffle(v, c.BitwiseExclusiveOr(lane, Const(17))),
            ["ballot"] = c.Ballot(p, 0),
            ["all"] = c.VoteAll(p),
            ["any"] = c.VoteAny(p),
            ["alleq_true"] = c.VoteAllEqual(c.ICompareGreaterOrEqual(ty, Const(0))),
            ["alleq_p"] = c.VoteAllEqual(p),
            ["lt"] = c.Load(StorageKind.Input, IoVariable.SubgroupLtMask, null, Const(0)),
            ["ge"] = c.Load(StorageKind.Input, IoVariable.SubgroupGeMask, null, Const(0)),
        };
        c.SubgroupBarrier();
        outs["shfl_after_barrier"] = c.Shuffle(v, c.ISubtract(Const(31), lane));
        c.Return();
        return ([new Function(ControlFlowGraph.Create(c.GetOperations()).Blocks, "main", false, 0, 0)], outs);
    }

    // 逐线程严格执行（单块直线代码）；Barrier 处全体同步。改写后不该再剩原生子组运算，遇到即报错
    static Dictionary<string, uint>[] Execute(Function main, Dictionary<string, Operand> outs)
    {
        var ops = main.Blocks.SelectMany(b => b.Operations).OfType<Operation>().ToList();
        var values = Enumerable.Range(0, Threads).Select(_ => new Dictionary<Operand, uint>()).ToArray();
        var shared = new Dictionary<int, uint[]>();
        int barriers = 0;

        for (int pc = 0; pc < ops.Count; pc++)
        {
            Operation op = ops[pc];

            if (op.Inst == Instruction.Barrier)
            {
                barriers++;   // 每个线程都按序执行到这里才继续：逐指令轮流执行全体线程即满足屏障语义
                continue;
            }

            if (op.Inst is Instruction.Return)
            {
                break;
            }

            for (int t = 0; t < Threads; t++)
            {
                uint R(Operand x) => x.Type switch
                {
                    OperandType.Constant => (uint)x.Value,
                    OperandType.LocalVariable => values[t][x],
                    _ => throw new Exception("unsupported operand " + x.Type),
                };
                uint x0 = op.SourcesCount > 0 ? R(op.GetSource(0)) : 0;
                uint x1 = op.SourcesCount > 1 && op.Inst != Instruction.Load ? R(op.GetSource(1)) : 0;
                uint value;

                switch (op.Inst)
                {
                    case Instruction.Load when op.StorageKind == StorageKind.Input && op.GetSource(0).Value == (int)IoVariable.ThreadId:
                        int axis = op.GetSource(1).Value;
                        value = (uint)(axis == 0 ? t % Sx : axis == 1 ? t / Sx : 0);
                        break;
                    case Instruction.Load when op.StorageKind == StorageKind.SharedMemory:
                        uint[] mem = shared[op.GetSource(0).Value];
                        uint at = R(op.GetSource(1));
                        if (at >= mem.Length) throw new Exception($"shared read {at} of {mem.Length}");
                        value = mem[at];
                        break;
                    case Instruction.Store when op.StorageKind == StorageKind.SharedMemory:
                        if (!shared.TryGetValue(op.GetSource(0).Value, out uint[] wmem))
                        {
                            shared[op.GetSource(0).Value] = wmem = new uint[RequireSize(op.GetSource(0).Value)];
                        }
                        uint wat = R(op.GetSource(1));
                        if (wat >= wmem.Length) throw new Exception($"shared write {wat} of {wmem.Length}");
                        wmem[wat] = R(op.GetSource(2));
                        continue;
                    case Instruction.Copy: value = x0; break;
                    case Instruction.Add: value = x0 + x1; break;
                    case Instruction.Subtract: value = x0 - x1; break;
                    case Instruction.Multiply: value = x0 * x1; break;
                    case Instruction.BitwiseAnd: value = x0 & x1; break;
                    case Instruction.BitwiseOr: value = x0 | x1; break;
                    case Instruction.BitwiseExclusiveOr: value = x0 ^ x1; break;
                    case Instruction.BitwiseNot: value = ~x0; break;
                    case Instruction.ShiftLeft: value = x1 >= 32 ? throw new Exception("shift " + x1) : x0 << (int)x1; break;
                    case Instruction.ShiftRightU32: value = x1 >= 32 ? throw new Exception("shift " + x1) : x0 >> (int)x1; break;
                    case Instruction.CompareEqual: value = x0 == x1 ? uint.MaxValue : 0; break;
                    case Instruction.CompareNotEqual: value = x0 != x1 ? uint.MaxValue : 0; break;
                    case Instruction.CompareGreaterOrEqual: value = (int)x0 >= (int)x1 ? uint.MaxValue : 0; break;
                    case Instruction.LogicalOr: value = (x0 | x1) != 0 ? uint.MaxValue : 0; break;
                    case Instruction.ConditionalSelect: value = x0 != 0 ? x1 : R(op.GetSource(2)); break;
                    default: throw new Exception("unsupported instruction left after rewrite: " + op.Inst + " " + op.StorageKind);
                }

                values[t][op.Dest] = value;
            }
        }

        Check(barriers > 0, "rewritten program has workgroup barriers");
        return Enumerable.Range(0, Threads).Select(t => outs.ToDictionary(kv => kv.Key, kv => values[t][kv.Value])).ToArray();
    }

    static ResourceManager rm;
    static int RequireSize(int id) => rm.Properties.SharedMemories[id].ArrayLength;

    static void Narrow(int subgroup)
    {
        var (funcs, outs) = Build();
        rm = new ResourceManager(ShaderStage.Compute, new Accessor(subgroup));
        S2ANarrowWarp.Run(funcs, new ShaderDefinitions(ShaderStage.Compute, Sx, Sy, 1), rm, new Accessor(subgroup));
        var got = Execute(funcs[0], outs);

        // Switch 语义独立算：warp = flat / 32，lane = flat % 32，末尾 warp 只有 n 道
        static uint V(int f) => (uint)((f % Sx) * 7 + (f / Sx) * 1000 + 3);
        static bool P(int f) => ((V(f) >> 1) & 1) == 0;
        int checkedValues = 0;

        for (int f = 0; f < Threads; f++)
        {
            int w = f >> 5, l = f & 31, b = w * 32, n = Math.Min(32, Threads - b);
            uint ballot = 0;
            for (int i = 0; i < n; i++) ballot |= P(b + i) ? 1u << i : 0;
            uint act = n == 32 ? uint.MaxValue : (1u << n) - 1;
            var e = new Dictionary<string, uint>
            {
                ["lane"] = (uint)l,
                ["ballot"] = ballot,
                ["all"] = ballot == act ? uint.MaxValue : 0,
                ["any"] = ballot != 0 ? uint.MaxValue : 0,
                ["alleq_true"] = uint.MaxValue,
                ["alleq_p"] = ballot == act || ballot == 0 ? uint.MaxValue : 0,
                ["lt"] = (1u << l) - 1,
                ["ge"] = ~((1u << l) - 1),
            };
            if (5 < n) e["shfl5"] = V(b + 5);
            if ((l ^ 17) < n) e["shflxor17"] = V(b + (l ^ 17));
            if (31 - l < n) e["shfl_after_barrier"] = V(b + 31 - l);

            foreach (var kv in e)
            {
                checkedValues++;
                Check(got[f][kv.Key] == kv.Value, $"subgroup {subgroup} thread {f} (warp {w} lane {l}) {kv.Key}: got 0x{got[f][kv.Key]:x8} want 0x{kv.Value:x8}");
            }
        }

        Console.WriteLine($"subgroup {subgroup}: {Threads} threads, {checkedValues} values against Switch warp-32 semantics");
    }

    static int CountNative(List<Function> funcs) => funcs.SelectMany(f => f.Blocks).SelectMany(b => b.Operations).OfType<Operation>().Count(S2ANarrowWarp.IsExchange);

    // 交换不是「每个线程恰好一次」的形状：整支不改（原生运算一个不少、不抛），不能让着色器翻译失败
    static void KeepsNative(string name, Action<EmitterContext> body, bool want)
    {
        EmitterContext c = new();
        body(c);
        c.Return();
        List<Function> funcs = [new Function(ControlFlowGraph.Create(c.GetOperations()).Blocks, "main", false, 0, 0)];
        int before = CountNative(funcs);
        S2ANarrowWarp.Run(funcs, new ShaderDefinitions(ShaderStage.Compute, 64, 1, 1), new ResourceManager(ShaderStage.Compute, new Accessor(16)), new Accessor(16));
        int after = CountNative(funcs);
        Check(before > 0 && after == (want ? before : 0), $"{name}: native ops {before} → {after}, must be {(want ? "kept" : "replaced")}");
        Console.WriteLine($"{name}: native ops {before} → {after}");
    }

    static int Main()
    {
        Narrow(16);   // 天玑 Mali
        Narrow(4);    // lavapipe

        // 32 道宿主（Apple / 多数桌面）原样：改写 pass 不动原生子组运算
        var (native, _) = Build();
        int before = CountNative(native);
        S2ANarrowWarp.Run(native, new ShaderDefinitions(ShaderStage.Compute, Sx, Sy, 1), new ResourceManager(ShaderStage.Compute, new Accessor(32)), new Accessor(32));
        Check(before > 0 && CountNative(native) == before, $"subgroup 32 keeps the native ops ({before} → {CountNative(native)})");
        Console.WriteLine($"subgroup 32: native ops kept {CountNative(native)}/{before}");

        Operand V(EmitterContext c) => c.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(0));

        KeepsNative("shuffle under a lane-dependent branch", c =>
        {
            Operand skip = Label();
            c.BranchIfTrue(skip, c.ICompareEqual(V(c), Const(3)));
            c.Shuffle(V(c), Const(1));
            c.MarkLabel(skip);
        }, true);

        KeepsNative("ballot inside a loop", c =>
        {
            Operand top = Label();
            c.MarkLabel(top);
            c.Ballot(c.ICompareEqual(V(c), Const(3)), 0);
            c.BranchIfTrue(top, c.ICompareEqual(V(c), Const(3)));
        }, true);

        KeepsNative("shuffle after an early exit of some lanes", c =>
        {
            Operand go = Label();
            c.BranchIfTrue(go, c.ICompareEqual(V(c), Const(3)));
            c.Return();
            c.MarkLabel(go);
            c.Shuffle(V(c), Const(1));
        }, true);

        KeepsNative("shuffle after an if / else join", c =>
        {
            Operand other = Label(), join = Label();
            c.BranchIfTrue(other, c.ICompareEqual(V(c), Const(3)));
            c.IAdd(V(c), Const(1));
            c.Branch(join);
            c.MarkLabel(other);
            c.IAdd(V(c), Const(2));
            c.MarkLabel(join);
            c.Shuffle(V(c), Const(1));
        }, false);

        Console.WriteLine(failures == 0 ? "PASS narrow warp emulation" : $"FAIL {failures}");
        return failures == 0 ? 0 : 1;
    }
}
