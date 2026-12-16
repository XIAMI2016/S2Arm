using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.Translation.Optimizations
{
    /// <summary>
    /// S2A：顺着守卫条件把 phi 追到唯一的来源。
    /// 编译器把「if (P) { h = c[2][贴图字]; h |= c[2][采样器字]; …; 取数(h) }」拆成好几段各自带 @P 的小分支，寄存器还与别的值共用，
    /// SSA 之后读处的 h 是隔着几层 phi 的值，每层都混着另一条路上的旧寄存器值。读处既然在 P 成立的路上，那些旧值就到不了读处。
    /// Utils.FindLastOperation 只比最上面一层条件、匹配到一层就停，追不到底。
    ///
    /// 判据（不猜）：phi 所在块 M 支配使用处，条件 c 的定义严格支配 M（或 c 由这样的值纯算出来），则最近一次经过 M 时的 c 与使用处的 c 是同一个值
    ///（中途若重新算过 c，就有一条不经 M 到使用处的路，与支配矛盾）。于是「某个来源所在的路要求 c 为假、使用处要求 c 为真」的来源必定没被选中，可以排除。
    /// 排除后恰剩一个才往下追；多于一个就停，调用方照旧处理。
    /// </summary>
    class GuardedValue
    {
        private const int MaxConditionDepth = 8;

        public readonly record struct Fact(Operand Condition, bool Value);

        public readonly record struct Result(Operand Value, BasicBlock Block, List<Fact> Facts);

        private readonly Dictionary<INode, BasicBlock> _blockOf = [];

        public GuardedValue(BasicBlock[] blocks)
        {
            foreach (BasicBlock block in blocks)
            {
                foreach (INode node in block.Operations)
                {
                    _blockOf[node] = block;
                }
            }
        }

        /// <summary>从 block 里的一次使用出发追 value；追不动时返回追到的那一层（可能就是 value 本身）。</summary>
        public Result Resolve(Operand value, BasicBlock block) => Resolve(value, block, FactsAt(block));

        /// <summary>接着上一次的结果追它那条运算的某个源：条件沿用，换到那条运算所在的块。</summary>
        public Result ResolveSource(Result parent, int index)
        {
            Operation operation = (Operation)parent.Value.AsgOp;

            return Resolve(operation.GetSource(index), parent.Block, parent.Facts);
        }

        private Result Resolve(Operand value, BasicBlock block, List<Fact> facts)
        {
            HashSet<INode> visited = [];

            while (value.AsgOp != null && _blockOf.TryGetValue(value.AsgOp, out BasicBlock defBlock) && visited.Add(value.AsgOp))
            {
                if (value.AsgOp is Operation operation)
                {
                    // 从使用处挪到定义处：留下两处必定同值的条件，加上定义处自己的。
                    facts = Carry(facts, defBlock);
                    block = defBlock;

                    if (operation.Inst != Instruction.Copy || operation.StorageKind != StorageKind.None)
                    {
                        break;
                    }

                    value = operation.GetSource(0);

                    continue;
                }

                PhiNode phi = (PhiNode)value.AsgOp;

                if (!TrySelectSource(phi, defBlock, facts, out int selected, out BasicBlock from, out List<Fact> edgeFacts))
                {
                    break;
                }

                edgeFacts.AddRange(facts.FindAll(f => IsStable(f.Condition, defBlock, 0)));

                value = phi.GetSource(selected);
                block = from;
                facts = edgeFacts;
            }

            return new Result(value, block, facts);
        }

        private bool TrySelectSource(PhiNode phi, BasicBlock phiBlock, List<Fact> facts, out int selected, out BasicBlock from, out List<Fact> edgeFacts)
        {
            selected = -1;
            from = null;
            edgeFacts = null;

            foreach (BasicBlock predecessor in phiBlock.Predecessors)
            {
                int source = FindSource(phi, predecessor);

                if (source < 0)
                {
                    return false;
                }

                // 未定义的来源是读不执行的路径，取什么值都对。
                if (phi.GetSource(source).Type == OperandType.Undefined)
                {
                    continue;
                }

                List<Fact> predecessorFacts = FactsAt(predecessor);

                AddEdgeFact(predecessorFacts, predecessor, phiBlock);

                if (Excluded(facts, predecessorFacts, phiBlock))
                {
                    continue;
                }

                if (selected < 0)
                {
                    (selected, from, edgeFacts) = (source, predecessor, predecessorFacts);
                }
                else if (selected != source)
                {
                    return false;
                }
                else
                {
                    // 几条边送来同一个定义：只剩定义处自己的条件两边都成立。
                    from = phi.GetBlock(source);
                    edgeFacts = FactsAt(from);
                }
            }

            return selected >= 0;
        }

        // phi 的来源块记的是定义所在的块（Ssa.InsertPhi），不是前驱：某条边送来的是前驱的支配链上最近的那个定义。
        private static int FindSource(PhiNode phi, BasicBlock predecessor)
        {
            for (BasicBlock block = predecessor; block != null; block = block.ImmediateDominator != block ? block.ImmediateDominator : null)
            {
                for (int index = 0; index < phi.SourcesCount; index++)
                {
                    if (phi.GetBlock(index) == block)
                    {
                        return index;
                    }
                }
            }

            return -1;
        }

        private List<Fact> Carry(List<Fact> facts, BasicBlock block)
        {
            List<Fact> carried = FactsAt(block);

            carried.AddRange(facts.FindAll(f => IsStable(f.Condition, block, 0)));

            return carried;
        }

        // 两边的条件不能同时成立：拿一边已知的条件去推另一边的，推出相反的值。
        private bool Excluded(List<Fact> useFacts, List<Fact> sourceFacts, BasicBlock phiBlock)
        {
            return sourceFacts.Exists(f => Evaluate(f.Condition, useFacts, phiBlock, 0) == !f.Value) ||
                   useFacts.Exists(f => Evaluate(f.Condition, sourceFacts, phiBlock, 0) == !f.Value);
        }

        // 已知 facts 时这个条件的值；推不出为 null。
        private bool? Evaluate(Operand condition, List<Fact> facts, BasicBlock phiBlock, int depth)
        {
            foreach (Fact fact in facts)
            {
                if (IsSameValue(condition, fact.Condition, phiBlock, 0))
                {
                    return fact.Value;
                }
            }

            if (depth >= MaxConditionDepth || condition.AsgOp is not Operation { StorageKind: StorageKind.None } operation || !IsBoolean(condition, 0))
            {
                return null;
            }

            switch (operation.Inst)
            {
                case Instruction.BitwiseNot or Instruction.LogicalNot:
                    return !Evaluate(operation.GetSource(0), facts, phiBlock, depth + 1);
                case Instruction.BitwiseAnd or Instruction.LogicalAnd or Instruction.BitwiseOr or Instruction.LogicalOr:
                    // 与：有一个假就是假；或：有一个真就是真。否则两个都要知道。
                    bool dominant = operation.Inst is Instruction.BitwiseOr or Instruction.LogicalOr;
                    bool? x = Evaluate(operation.GetSource(0), facts, phiBlock, depth + 1);
                    bool? y = Evaluate(operation.GetSource(1), facts, phiBlock, depth + 1);

                    return x == dominant || y == dominant ? dominant : x != null && y != null ? !dominant : null;
                default:
                    return null;
            }
        }

        // 走到 block 时必定成立的条件：沿直接支配链往上，只有一个前驱、且由前驱的条件分支进来的块，那条边的条件成立。
        private static List<Fact> FactsAt(BasicBlock block)
        {
            List<Fact> facts = [];

            while (block != null)
            {
                if (block.Predecessors.Count == 1)
                {
                    AddEdgeFact(facts, block.Predecessors[0], block);
                }

                BasicBlock dominator = block.ImmediateDominator;

                block = dominator != block ? dominator : null;
            }

            return facts;
        }

        private static void AddEdgeFact(List<Fact> facts, BasicBlock from, BasicBlock to)
        {
            if (from.Next == from.Branch ||
                (from.Next != to && from.Branch != to) ||
                from.GetLastOp() is not Operation { Inst: Instruction.BranchIfTrue or Instruction.BranchIfFalse } branch)
            {
                return;
            }

            Operand condition = branch.GetSource(0);
            bool value = (branch.Inst == Instruction.BranchIfTrue) == (from.Branch == to);

            while (condition.AsgOp is Operation { Inst: Instruction.LogicalNot or Instruction.BitwiseNot } not &&
                   (not.Inst == Instruction.LogicalNot || IsBoolean(not.GetSource(0), 0)))
            {
                condition = not.GetSource(0);
                value = !value;
            }

            facts.Add(new Fact(condition, value));
        }

        // 值只会是 0 或 -1：这时按位取反就是条件取反。
        private static bool IsBoolean(Operand operand, int depth)
        {
            if (operand.Type == OperandType.Constant)
            {
                return operand.Value is 0 or -1;
            }

            if (depth >= MaxConditionDepth || operand.AsgOp is not Operation { StorageKind: StorageKind.None } operation)
            {
                return false;
            }

            if ((operation.Inst & Instruction.Mask).IsComparison() || operation.Inst == Instruction.LogicalNot)
            {
                return true;
            }

            if (operation.Inst is not (Instruction.BitwiseAnd or
                                       Instruction.BitwiseExclusiveOr or
                                       Instruction.BitwiseNot or
                                       Instruction.BitwiseOr or
                                       Instruction.Copy or
                                       Instruction.LogicalAnd or
                                       Instruction.LogicalExclusiveOr or
                                       Instruction.LogicalOr))
            {
                return false;
            }

            for (int index = 0; index < operation.SourcesCount; index++)
            {
                if (!IsBoolean(operation.GetSource(index), depth + 1))
                {
                    return false;
                }
            }

            return true;
        }

        private static bool StrictlyDominates(BasicBlock dominator, BasicBlock block)
        {
            while (block.ImmediateDominator != null && block.ImmediateDominator != block)
            {
                block = block.ImmediateDominator;

                if (block == dominator)
                {
                    return true;
                }
            }

            return false;
        }

        // 这个值在最近一次经过 block 时与在 block 支配的使用处必定相同。
        private bool IsStable(Operand operand, BasicBlock block, int depth)
        {
            if (operand.Type is OperandType.Constant or OperandType.ConstantBuffer)
            {
                return true;
            }

            if (operand.AsgOp == null)
            {
                return false;
            }

            if (_blockOf.TryGetValue(operand.AsgOp, out BasicBlock defBlock) && StrictlyDominates(defBlock, block))
            {
                return true;
            }

            if (depth >= MaxConditionDepth || operand.AsgOp is not Operation operation || !IsPure(operation))
            {
                return false;
            }

            for (int index = 0; index < operation.SourcesCount; index++)
            {
                if (!IsStable(operation.GetSource(index), block, depth + 1))
                {
                    return false;
                }
            }

            return true;
        }

        private bool IsSameValue(Operand x, Operand y, BasicBlock block, int depth)
        {
            if (x == y || (x.Type == y.Type && x.Value == y.Value && x.Type is OperandType.Constant or OperandType.ConstantBuffer))
            {
                return IsStable(x, block, 0);
            }

            if (depth >= MaxConditionDepth ||
                x.AsgOp is not Operation xOp ||
                y.AsgOp is not Operation yOp ||
                xOp.Inst != yOp.Inst ||
                xOp.SourcesCount != yOp.SourcesCount ||
                !IsPure(xOp) ||
                !IsPure(yOp))
            {
                return false;
            }

            for (int index = 0; index < xOp.SourcesCount; index++)
            {
                if (!IsSameValue(xOp.GetSource(index), yOp.GetSource(index), block, depth + 1))
                {
                    return false;
                }
            }

            return true;
        }

        // 结果只由源决定的运算：同样的源再算一遍还是同一个值。只列会拿来当条件的那些。
        private static bool IsPure(Operation operation)
        {
            return operation.StorageKind == StorageKind.None &&
                   ((operation.Inst & Instruction.Mask).IsComparison() ||
                    operation.Inst is
                        Instruction.BitwiseAnd or
                        Instruction.BitwiseExclusiveOr or
                        Instruction.BitwiseNot or
                        Instruction.BitwiseOr or
                        Instruction.Copy or
                        Instruction.LogicalAnd or
                        Instruction.LogicalExclusiveOr or
                        Instruction.LogicalNot or
                        Instruction.LogicalOr);
        }
    }
}
