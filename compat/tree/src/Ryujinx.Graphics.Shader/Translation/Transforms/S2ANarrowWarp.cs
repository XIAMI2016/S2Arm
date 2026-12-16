using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation.Optimizations;
using System;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Translation.Transforms
{
    // S2A（#2918）：宿主子组窄于 32 道（天玑 Mali 固定 16 道、lavapipe 4 道）时，计算着色器按 32 道 warp 精确模拟。
    //   Switch 着色器按 32 道 warp 写（shuffle 取别的车道、ballot / vote 看整个 warp）；窄子组上 warp 后半在另一个子组，原生子组运算取到的是自己子组的值。
    //   warp 号与车道号改由工作组内线性序号算（flat >> 5、flat & 31），不依赖驱动怎么划分子组；跨车道交换走一块共享内存 + 工作组屏障。
    //   屏障要求工作组每个线程都到：含交换的块必须在所在函数里恰好执行一次（不在循环里、函数每条出口都经过它），调用链上同理；
    //   有一处不满足就整支不改、照旧出原生子组运算（不让着色器翻译失败、整支绘制被跳过）；机上 warp_on_narrow_subgroup 照报。
    //   图形阶段没有共享内存，同样不改、照报。
    static class S2ANarrowWarp
    {
        public static void Run(List<Function> funcs, ShaderDefinitions definitions, ResourceManager resourceManager, IGpuAccessor gpuAccessor)
        {
            if (definitions.Stage != ShaderStage.Compute || gpuAccessor.QueryHostSubgroupSize() >= 32)
            {
                return;
            }

            int threads = definitions.ComputeLocalSizeX * definitions.ComputeLocalSizeY * definitions.ComputeLocalSizeZ;
            bool[] exchanges = FindExchangingFunctions(funcs);

            if (!Array.Exists(exchanges, x => x) && !UsesLaneIdentity(funcs))
            {
                return;
            }

            for (int i = 0; i < funcs.Count; i++)
            {
                if (exchanges[i] && !IsUniform(funcs, i, exchanges))
                {
                    return;
                }
            }

            int memoryId = -1;

            for (int i = 0; i < funcs.Count; i++)
            {
                foreach (BasicBlock block in funcs[i].Blocks)
                {
                    for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                    {
                        if (node.Value is Operation operation)
                        {
                            node = Rewrite(node, operation, definitions, threads, resourceManager, ref memoryId);
                        }
                    }
                }
            }
        }

        public static bool IsExchange(Operation operation)
        {
            return operation.Inst is Instruction.Shuffle or Instruction.ShuffleDown or Instruction.ShuffleUp or Instruction.ShuffleXor
                or Instruction.Ballot or Instruction.VoteAll or Instruction.VoteAny or Instruction.VoteAllEqual or Instruction.SubgroupBarrier;
        }

        private static bool IsLaneIdentity(Operation operation)
        {
            return operation.Inst == Instruction.Load && operation.StorageKind == StorageKind.Input && operation.GetSource(0).Type == OperandType.Constant &&
                (IoVariable)operation.GetSource(0).Value is IoVariable.SubgroupLaneId or IoVariable.SubgroupEqMask or IoVariable.SubgroupGeMask or
                IoVariable.SubgroupGtMask or IoVariable.SubgroupLeMask or IoVariable.SubgroupLtMask;
        }

        private static bool UsesLaneIdentity(List<Function> funcs)
        {
            foreach (Function func in funcs)
            {
                foreach (BasicBlock block in func.Blocks)
                {
                    foreach (INode node in block.Operations)
                    {
                        if (node is Operation operation && IsLaneIdentity(operation))
                        {
                            return true;
                        }
                    }
                }
            }

            return false;
        }

        // 函数（含它调用的函数）里有没有跨车道交换
        private static bool[] FindExchangingFunctions(List<Function> funcs)
        {
            bool[] result = new bool[funcs.Count];
            bool changed = true;

            while (changed)
            {
                changed = false;

                for (int i = 0; i < funcs.Count; i++)
                {
                    if (result[i])
                    {
                        continue;
                    }

                    foreach (BasicBlock block in funcs[i].Blocks)
                    {
                        foreach (INode node in block.Operations)
                        {
                            if (node is Operation operation && (IsExchange(operation) || (operation.Inst == Instruction.Call && result[operation.GetSource(0).Value])))
                            {
                                result[i] = true;
                                changed = true;
                                break;
                            }
                        }

                        if (result[i])
                        {
                            break;
                        }
                    }
                }
            }

            return result;
        }

        // 含交换（或调用含交换的函数）的块必须恰好执行一次：可达、不在环里、支配函数的每个出口
        private static bool IsUniform(List<Function> funcs, int index, bool[] exchanges)
        {
            BasicBlock[] blocks = funcs[index].Blocks;
            HashSet<BasicBlock>[] dominators = FindDominators(blocks);
            bool[] inCycle = FindBlocksInCycles(blocks);

            foreach (BasicBlock block in blocks)
            {
                bool needs = false;

                foreach (INode node in block.Operations)
                {
                    if (node is Operation operation && (IsExchange(operation) || (operation.Inst == Instruction.Call && exchanges[operation.GetSource(0).Value])))
                    {
                        needs = true;
                        break;
                    }
                }

                if (!needs)
                {
                    continue;
                }

                bool once = block.Reachable && !inCycle[block.Index];

                foreach (BasicBlock exit in blocks)
                {
                    if (exit.Reachable && exit.Next == null && exit.Branch == null && !dominators[exit.Index].Contains(block))
                    {
                        once = false;
                    }
                }

                if (!once)
                {
                    return false;
                }
            }

            return true;
        }

        private static HashSet<BasicBlock>[] FindDominators(BasicBlock[] blocks)
        {
            HashSet<BasicBlock>[] dom = new HashSet<BasicBlock>[blocks.Length];

            for (int i = 0; i < blocks.Length; i++)
            {
                dom[i] = i == 0 ? new HashSet<BasicBlock> { blocks[0] } : new HashSet<BasicBlock>(blocks);
            }

            bool changed = true;

            while (changed)
            {
                changed = false;

                for (int i = 1; i < blocks.Length; i++)
                {
                    HashSet<BasicBlock> next = null;

                    foreach (BasicBlock pred in blocks[i].Predecessors)
                    {
                        if (next == null)
                        {
                            next = new HashSet<BasicBlock>(dom[pred.Index]);
                        }
                        else
                        {
                            next.IntersectWith(dom[pred.Index]);
                        }
                    }

                    next ??= new HashSet<BasicBlock>();
                    next.Add(blocks[i]);

                    if (!next.SetEquals(dom[i]))
                    {
                        dom[i] = next;
                        changed = true;
                    }
                }
            }

            return dom;
        }

        private static bool[] FindBlocksInCycles(BasicBlock[] blocks)
        {
            bool[] result = new bool[blocks.Length];

            foreach (BasicBlock start in blocks)
            {
                // start 在环里 ⇔ 从它的后继能回到它
                Stack<BasicBlock> stack = new();
                HashSet<BasicBlock> seen = new();

                void Push(BasicBlock b)
                {
                    if (b != null && seen.Add(b))
                    {
                        stack.Push(b);
                    }
                }

                Push(start.Next);
                Push(start.Branch);

                while (stack.Count != 0)
                {
                    BasicBlock b = stack.Pop();

                    if (b == start)
                    {
                        result[start.Index] = true;
                        break;
                    }

                    Push(b.Next);
                    Push(b.Branch);
                }
            }

            return result;
        }

        private static LinkedListNode<INode> Rewrite(LinkedListNode<INode> node, Operation operation, ShaderDefinitions definitions, int threads,
            ResourceManager resourceManager, ref int memoryId)
        {
            if (!IsLaneIdentity(operation) && !IsExchange(operation))
            {
                return node;
            }

            if (operation.Inst is Instruction.Shuffle or Instruction.ShuffleXor or Instruction.ShuffleDown or Instruction.ShuffleUp && operation.SourcesCount != 2)
            {
                throw new NotSupportedException($"warp 32 emulation: {operation.Inst} with {operation.SourcesCount} sources (ShufflePass should have lowered it)");
            }

            List<Operation> ops = new();

            Operand Emit(Instruction inst, params Operand[] sources)
            {
                Operand dest = Local();
                ops.Add(new Operation(inst, dest, sources));
                return dest;
            }

            Operand Input(IoVariable variable, int index)
            {
                Operand dest = Local();
                ops.Add(new Operation(Instruction.Load, StorageKind.Input, dest, Const((int)variable), Const(index)));
                return dest;
            }

            Operand flat = Emit(Instruction.Add, Input(IoVariable.ThreadId, 0),
                Emit(Instruction.Add, Emit(Instruction.Multiply, Input(IoVariable.ThreadId, 1), Const(definitions.ComputeLocalSizeX)),
                    Emit(Instruction.Multiply, Input(IoVariable.ThreadId, 2), Const(definitions.ComputeLocalSizeX * definitions.ComputeLocalSizeY))));
            Operand lane = Emit(Instruction.BitwiseAnd, flat, Const(31));
            Operand warpBase = Emit(Instruction.BitwiseAnd, flat, Const(~31));

            int sharedId = memoryId;

            int Memory(ResourceManager rm)
            {
                if (sharedId < 0)
                {
                    sharedId = rm.Properties.AddSharedMemory(new MemoryDefinition("s2a_warp_xchg", AggregateType.Array | AggregateType.U32, Math.Max(32, (threads + 31) & ~31)));
                }

                return sharedId;
            }

            // 全 warp 写一个字、屏障、按车道读回：前一个屏障护住上一次交换的读
            Operand Exchange(Operand value, Operand srcLane)
            {
                int id = Memory(resourceManager);
                ops.Add(new Operation(Instruction.Barrier, (Operand)null));
                ops.Add(new Operation(Instruction.Store, StorageKind.SharedMemory, null, Const(id), flat, value));
                ops.Add(new Operation(Instruction.Barrier, (Operand)null));
                Operand dest = Local();
                ops.Add(new Operation(Instruction.Load, StorageKind.SharedMemory, dest, Const(id), Emit(Instruction.BitwiseOr, warpBase, Emit(Instruction.BitwiseAnd, srcLane, Const(31)))));
                return dest;
            }

            Operand Ballot(Operand pred)
            {
                int id = Memory(resourceManager);
                Operand bit = Emit(Instruction.ShiftLeft, Const(1), lane);
                ops.Add(new Operation(Instruction.Barrier, (Operand)null));
                ops.Add(new Operation(Instruction.Store, StorageKind.SharedMemory, null, Const(id), flat, Emit(Instruction.ConditionalSelect, pred, bit, Const(0))));
                ops.Add(new Operation(Instruction.Barrier, (Operand)null));
                Operand mask = Const(0);

                for (int l = 0; l < 32; l++)
                {
                    Operand word = Local();
                    ops.Add(new Operation(Instruction.Load, StorageKind.SharedMemory, word, Const(id), Emit(Instruction.BitwiseOr, warpBase, Const(l))));
                    mask = Emit(Instruction.BitwiseOr, mask, word);
                }

                // 末尾不满的 warp：不存在的车道不算（Switch 上它们不活跃）
                return Emit(Instruction.BitwiseAnd, mask, ActiveMask());
            }

            Operand ActiveMask()
            {
                Operand count = Emit(Instruction.Subtract, Const(threads), warpBase);
                Operand partial = Emit(Instruction.Subtract, Emit(Instruction.ShiftLeft, Const(1), Emit(Instruction.BitwiseAnd, count, Const(31))), Const(1));
                return Emit(Instruction.ConditionalSelect, Emit(Instruction.CompareGreaterOrEqual, count, Const(32)), Const(-1), partial);
            }

            Operand result;
            Operand dest = operation.Dest;

            switch (operation.Inst)
            {
                case Instruction.Load:
                    Operand eq = Emit(Instruction.ShiftLeft, Const(1), lane);
                    Operand lt = Emit(Instruction.Subtract, eq, Const(1));
                    Operand le = Emit(Instruction.BitwiseOr, lt, eq);
                    result = (IoVariable)operation.GetSource(0).Value switch
                    {
                        IoVariable.SubgroupLaneId => lane,
                        IoVariable.SubgroupEqMask => eq,
                        IoVariable.SubgroupLtMask => lt,
                        IoVariable.SubgroupLeMask => le,
                        IoVariable.SubgroupGtMask => Emit(Instruction.BitwiseNot, le),
                        _ => Emit(Instruction.BitwiseNot, lt),
                    };

                    // 窄子组上只有第 0 个字（32 道）；其余字恒 0
                    if (operation.GetSource(0).Value != (int)IoVariable.SubgroupLaneId && operation.SourcesCount > 1 &&
                        !(operation.GetSource(1).Type == OperandType.Constant && operation.GetSource(1).Value == 0))
                    {
                        result = Emit(Instruction.ConditionalSelect, Emit(Instruction.CompareEqual, operation.GetSource(1), Const(0)), result, Const(0));
                    }

                    break;
                case Instruction.Shuffle:
                    result = Exchange(operation.GetSource(0), operation.GetSource(1));
                    break;
                case Instruction.ShuffleXor:
                    result = Exchange(operation.GetSource(0), Emit(Instruction.BitwiseExclusiveOr, lane, operation.GetSource(1)));
                    break;
                case Instruction.ShuffleDown:
                    result = Exchange(operation.GetSource(0), Emit(Instruction.Add, lane, operation.GetSource(1)));
                    break;
                case Instruction.ShuffleUp:
                    result = Exchange(operation.GetSource(0), Emit(Instruction.Subtract, lane, operation.GetSource(1)));
                    break;
                case Instruction.Ballot:
                    result = operation.Index == 0 ? Ballot(operation.GetSource(0)) : Const(0);
                    break;
                case Instruction.VoteAny:
                    result = Emit(Instruction.CompareNotEqual, Ballot(operation.GetSource(0)), Const(0));
                    break;
                case Instruction.VoteAll:
                    result = Emit(Instruction.CompareEqual, Ballot(operation.GetSource(0)), ActiveMask());
                    break;
                case Instruction.VoteAllEqual:
                    Operand b = Ballot(operation.GetSource(0));
                    result = Emit(Instruction.LogicalOr, Emit(Instruction.CompareEqual, b, ActiveMask()), Emit(Instruction.CompareEqual, b, Const(0)));
                    break;
                default: // SubgroupBarrier：warp 跨两个子组，换成工作组屏障
                    ops.Add(new Operation(Instruction.Barrier, (Operand)null));
                    result = null;
                    break;
            }

            memoryId = sharedId;

            operation.Dest = null;

            foreach (Operation op in ops)
            {
                node.List.AddBefore(node, op);
            }

            LinkedListNode<INode> last = node.Previous;

            if (dest != null && result != null)
            {
                last = node.List.AddBefore(node, new Operation(Instruction.Copy, dest, result));
            }

            Utils.DeleteNode(node, operation);

            return last;
        }
    }
}
