using Ryujinx.Graphics.Shader.Instructions;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System;
using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.Translation.Optimizations
{
    class BindlessElimination
    {
        public static void RunPass(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor, GuardedValue guards)
        {
            // We can turn a bindless into regular access by recognizing the pattern
            // produced by the compiler for separate texture and sampler.
            // We check for the following conditions:
            // - The handle is a constant buffer value.
            // - The handle is the result of a bitwise OR logical operation.
            // - Both sources of the OR operation comes from a constant buffer.
            LinkedListNode<INode> nextNode;

            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = nextNode)
            {
                nextNode = node.Next;

                if (node.Value is not TextureOperation texOp)
                {
                    continue;
                }

                if ((texOp.Flags & TextureFlags.Bindless) == 0)
                {
                    continue;
                }

                if (!TryConvertBindless(block, resourceManager, gpuAccessor, guards, texOp) &&
                    !GenerateBindlessAccess(block, resourceManager, gpuAccessor, texOp, node))
                {
                    // If we can't do bindless elimination, remove the texture operation.
                    // Set any destination variables to zero.

                    string typeName = texOp.Inst.IsImage()
                        ? texOp.Type.GetGlslImageTypeName(texOp.Format.GetComponentType())
                        : texOp.Type.GlslTextureTypeName;

                    gpuAccessor.Log($"Failed to find handle source for bindless access of type \"{typeName}\".");

                    for (int destIndex = 0; destIndex < texOp.DestsCount; destIndex++)
                    {
                        block.Operations.AddBefore(node, new Operation(Instruction.Copy, texOp.GetDest(destIndex), OperandHelper.Const(0)));
                    }

                    Utils.DeleteNode(node, texOp);
                }
            }
        }

        private static bool GenerateBindlessAccess(
            BasicBlock block,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TextureOperation texOp,
            LinkedListNode<INode> node)
        {
            if (!gpuAccessor.QueryHostSupportsSeparateSampler())
            {
                // We depend on combining samplers and textures in the shader being supported for this.

                return false;
            }

            // S2A：句柄从哪来都走整池数组（上游只放行常量缓冲 / 输入 / 存储缓冲读出的句柄，其余删掉取样、结果当 0，是为避开整池绑定开销的人为限制）。
            //   句柄经算术、共享 / 全局内存、守卫下拼成的 phi（#82）等来源原先读成 0、物体全黑；硬件就是按句柄的值读池，这里同样按值读。
            //   宿主按池表整段绑（iOS 池表指针、安卓整池描述符数组、通用宿主 TextureBindingsArrayCache），代价只落在原先就画错的着色器上
            Operand bindlessHandle = texOp.GetSource(0);

            Operand textureHandle = OperandHelper.Local();
            Operand samplerHandle = OperandHelper.Local();
            Operand textureIndex = OperandHelper.Local();

            block.Operations.AddBefore(node, new Operation(Instruction.BitwiseAnd, textureHandle, bindlessHandle, OperandHelper.Const(0xfffff)));
            block.Operations.AddBefore(node, new Operation(Instruction.ShiftRightU32, samplerHandle, bindlessHandle, OperandHelper.Const(20)));

            // S2A（直连）：采样贴图、贴图缓冲、图像一律按整个池长，宿主按编号建池表（iOS nvn_mtl.m pool_gpu 按元素类型分表：采样 / 贴图缓冲 / 可写图像）。
            //   原先贴图缓冲与图像按 32 槽绑（QueryBindlessSlotArrayLength，上游参考实现 pooled / NvnSlotArrayLength 的分法），宿主只能把 c2 里的句柄改成槽号；
            //   句柄从存储缓冲 / 游戏 uniform 缓冲等别处读来时改不到，写进 / 读出的是槽里碰巧放着的那张（一款双人合作游戏 119 支计算着色器贴图缓冲写）
            int texturePoolLength = Math.Max(BindlessToArray.MinimumArrayLength, gpuAccessor.QueryTextureArrayLengthFromPool());

            block.Operations.AddBefore(node, new Operation(Instruction.MinimumU32, textureIndex, textureHandle, OperandHelper.Const(texturePoolLength - 1)));

            texOp.SetSource(0, textureIndex);

            bool hasSampler = !texOp.Inst.IsImage();

            SetBindingPair textureSetAndBinding = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                texOp.Type,
                texOp.Format,
                texOp.Flags & ~TextureFlags.Bindless,
                0,
                TextureHandle.PackOffsets(0, 0, TextureHandleType.Direct),
                texturePoolLength,
                hasSampler);

            if (hasSampler)
            {
                Operand samplerIndex = OperandHelper.Local();

                int samplerPoolLength = Math.Max(BindlessToArray.MinimumArrayLength, gpuAccessor.QuerySamplerArrayLengthFromPool());

                block.Operations.AddBefore(node, new Operation(Instruction.MinimumU32, samplerIndex, samplerHandle, OperandHelper.Const(samplerPoolLength - 1)));

                texOp.InsertSource(1, samplerIndex);

                SetBindingPair samplerSetAndBinding = resourceManager.GetTextureOrImageBinding(
                    texOp.Inst,
                    SamplerType.None,
                    texOp.Format,
                    TextureFlags.None,
                    0,
                    TextureHandle.PackOffsets(0, 0, TextureHandleType.Direct),
                    samplerPoolLength);

                texOp.TurnIntoArray(textureSetAndBinding, samplerSetAndBinding);
            }
            else
            {
                texOp.TurnIntoArray(textureSetAndBinding);
            }

            return true;
        }

        private static bool TryConvertBindless(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor, GuardedValue guards, TextureOperation texOp)
        {
            if (texOp.Inst == Instruction.TextureSample || texOp.Inst.IsTextureQuery())
            {
                Operand bindlessHandle = texOp.GetSource(0);

                // In some cases the compiler uses a shuffle operation to get the handle,
                // for some textureGrad implementations. In those cases, we can skip the shuffle.
                if (bindlessHandle.AsgOp is Operation shuffleOp && shuffleOp.Inst == Instruction.Shuffle)
                {
                    bindlessHandle = shuffleOp.GetSource(0);
                }

                // S2A（直连）：先按守卫条件追，追到常量缓冲字或拼句柄的 OR 才采用；追不到底照旧走下面按层猜的那一套。
                GuardedValue.Result? guarded = null;

                if (guards != null && bindlessHandle.AsgOp is PhiNode)
                {
                    GuardedValue.Result result = guards.Resolve(bindlessHandle, block);

                    if (result.Value.Type == OperandType.ConstantBuffer || result.Value.AsgOp is Operation { Inst: Instruction.BitwiseOr })
                    {
                        guarded = result;
                    }
                }

                bindlessHandle = guarded?.Value ??
                    Utils.FindLastOperation(bindlessHandle, block, undefTopOnly: gpuAccessor.QueryBindlessPhiSeeThrough());

                // Some instructions do not encode an accurate sampler type:
                // - Most instructions uses the same type for 1D and Buffer.
                // - Query instructions may not have any type.
                // For those cases, we need to try getting the type from current GPU state,
                // as long bindless elimination is successful and we know where the texture descriptor is located.
                bool rewriteSamplerType =
                    texOp.Type == SamplerType.TextureBuffer ||
                    texOp.Inst == Instruction.TextureQuerySamples ||
                    texOp.Inst == Instruction.TextureQuerySize;

                if (bindlessHandle.Type == OperandType.ConstantBuffer)
                {
                    SetHandle(
                        resourceManager,
                        gpuAccessor,
                        texOp,
                        bindlessHandle.GetCbufOffset(),
                        bindlessHandle.GetCbufSlot(),
                        rewriteSamplerType,
                        isImage: false);

                    return true;
                }

                if (!TryGetOperation(bindlessHandle.AsgOp, gpuAccessor.QueryBindlessPhiSeeThrough(), out Operation handleCombineOp))
                {
                    return false;
                }

                if (handleCombineOp.Inst != Instruction.BitwiseOr)
                {
                    return false;
                }

                Operand src0 = guarded != null ? guards.ResolveSource(guarded.Value, 0).Value : Utils.FindLastOperation(handleCombineOp.GetSource(0), block);
                Operand src1 = guarded != null ? guards.ResolveSource(guarded.Value, 1).Value : Utils.FindLastOperation(handleCombineOp.GetSource(1), block);

                // For cases where we have a constant, ensure that the constant is always
                // the second operand.
                // Since this is a commutative operation, both are fine,
                // and having a "canonical" representation simplifies some checks below.
                if (src0.Type == OperandType.Constant && src1.Type != OperandType.Constant)
                {
                    (src0, src1) = (src1, src0);
                }

                // S2A（直连，上游参考实现（MIT）67f1d0055）：编译器两个字的先后都出（星际火狐 62 支片元着色器采样器字在前，把采样器字当纹理、绑定落到没有的槽）。
                // c[2] 分离采样器表（0x568 起 128 项，nvn_mtl.m C2_SAMP）里的字是采样器，另一个是纹理
                if (gpuAccessor.QueryBindlessPhiSeeThrough() && IsSeparateSamplerWord(src0) && !IsSeparateSamplerWord(src1))
                {
                    (src0, src1) = (src1, src0);
                }

                TextureHandleType handleType = TextureHandleType.SeparateSamplerHandle;

                // Try to match the following patterns:
                // Masked pattern:
                //  - samplerHandle = samplerHandle & 0xFFF00000;
                //  - textureHandle = textureHandle & 0xFFFFF;
                //  - combinedHandle = samplerHandle | textureHandle;
                //  Where samplerHandle and textureHandle comes from a constant buffer.
                // Shifted pattern:
                //  - samplerHandle = samplerId << 20;
                //  - combinedHandle = samplerHandle | textureHandle;
                //  Where samplerId and textureHandle comes from a constant buffer.
                // Constant pattern:
                //  - combinedHandle = samplerHandleConstant | textureHandle;
                //  Where samplerHandleConstant is a constant value, and textureHandle comes from a constant buffer.
                if (src0.AsgOp is Operation src0AsgOp)
                {
                    if (src1.AsgOp is Operation src1AsgOp &&
                        src0AsgOp.Inst == Instruction.BitwiseAnd &&
                        src1AsgOp.Inst == Instruction.BitwiseAnd)
                    {
                        src0 = GetSourceForMaskedHandle(src0AsgOp, 0xFFFFF);
                        src1 = GetSourceForMaskedHandle(src1AsgOp, 0xFFF00000);

                        // The OR operation is commutative, so we can also try to swap the operands to get a match.
                        if (src0 == null || src1 == null)
                        {
                            src0 = GetSourceForMaskedHandle(src1AsgOp, 0xFFFFF);
                            src1 = GetSourceForMaskedHandle(src0AsgOp, 0xFFF00000);
                        }

                        if (src0 == null || src1 == null)
                        {
                            return false;
                        }
                    }
                    else if (src0AsgOp.Inst == Instruction.ShiftLeft)
                    {
                        Operand shift = src0AsgOp.GetSource(1);

                        if (shift.Type == OperandType.Constant && shift.Value == 20)
                        {
                            src0 = src1;
                            src1 = src0AsgOp.GetSource(0);
                            handleType = TextureHandleType.SeparateSamplerId;
                        }
                    }
                }
                else if (src1.AsgOp is Operation src1AsgOp && src1AsgOp.Inst == Instruction.ShiftLeft)
                {
                    Operand shift = src1AsgOp.GetSource(1);

                    if (shift.Type == OperandType.Constant && shift.Value == 20)
                    {
                        src1 = src1AsgOp.GetSource(0);
                        handleType = TextureHandleType.SeparateSamplerId;
                    }
                }
                else if (src1.Type == OperandType.Constant && (src1.Value & 0xfffff) == 0)
                {
                    handleType = TextureHandleType.SeparateConstantSamplerHandle;
                }

                if (src0.Type != OperandType.ConstantBuffer)
                {
                    return false;
                }

                if (handleType == TextureHandleType.SeparateConstantSamplerHandle)
                {
                    SetHandle(
                        resourceManager,
                        gpuAccessor,
                        texOp,
                        TextureHandle.PackOffsets(src0.GetCbufOffset(), (src1.Value >> 20) & 0xfff, handleType),
                        TextureHandle.PackSlots(src0.GetCbufSlot(), 0),
                        rewriteSamplerType,
                        isImage: false);

                    return true;
                }
                else if (src1.Type == OperandType.ConstantBuffer)
                {
                    SetHandle(
                        resourceManager,
                        gpuAccessor,
                        texOp,
                        TextureHandle.PackOffsets(src0.GetCbufOffset(), src1.GetCbufOffset(), handleType),
                        TextureHandle.PackSlots(src0.GetCbufSlot(), src1.GetCbufSlot()),
                        rewriteSamplerType,
                        isImage: false);

                    return true;
                }
            }
            else if (texOp.Inst.IsImage())
            {
                Operand src0 = Utils.FindLastOperation(texOp.GetSource(0), block);

                if (src0.Type == OperandType.ConstantBuffer)
                {
                    int cbufOffset = src0.GetCbufOffset();
                    int cbufSlot = src0.GetCbufSlot();

                    if (texOp.Format == TextureFormat.Unknown)
                    {
                        if (texOp.Inst == Instruction.ImageAtomic)
                        {
                            texOp.Format = ShaderProperties.GetTextureFormatAtomic(gpuAccessor, cbufOffset, cbufSlot);
                        }
                        else
                        {
                            texOp.Format = ShaderProperties.GetTextureFormat(gpuAccessor, cbufOffset, cbufSlot);
                        }
                    }

                    bool rewriteSamplerType = texOp.Type == SamplerType.TextureBuffer;

                    SetHandle(resourceManager, gpuAccessor, texOp, cbufOffset, cbufSlot, rewriteSamplerType, isImage: true);

                    return true;
                }
            }

            return false;
        }

        private static bool TryGetOperation(INode asgOp, bool seeThrough, out Operation outOperation)
        {
            if (asgOp is PhiNode upstreamPhi && !seeThrough)
            {
                // 上游原样（通用模式）：只比 phi 的直接输入
                Operand first = upstreamPhi.GetSource(0);

                for (int index = 1; index < upstreamPhi.SourcesCount; index++)
                {
                    if (!IsSameOperand(first, upstreamPhi.GetSource(index), seeThrough: false))
                    {
                        outOperation = null;

                        return false;
                    }
                }

                asgOp = first.AsgOp;
            }
            else if (asgOp is PhiNode phi)
            {
                // If we have a phi, let's check if all inputs are effectively the same value.
                // If so, we can "see through" the phi and pick any of the inputs (since they are all the same).
                // S2A（直连，原 graphics/nvn/third_party/ryujinx 的改动；IGpuAccessor.QueryBindlessPhiSeeThrough 为真时）：the inputs are gathered through the phis they come from, as a loop makes (a handle kept in a loop variable
                // reaches the phi from the loop's own phi). Upstream compared the phi's direct inputs only and gave up on such handles.

                List<Operand> leaves = new();
                HashSet<PhiNode> visited = new();
                Stack<PhiNode> pending = new();
                pending.Push(phi);

                while (pending.Count > 0)
                {
                    PhiNode current = pending.Pop();

                    if (!visited.Add(current))
                    {
                        continue;
                    }

                    for (int index = 0; index < current.SourcesCount; index++)
                    {
                        Operand src = current.GetSource(index);

                        if (src.AsgOp is PhiNode srcPhi)
                        {
                            pending.Push(srcPhi);
                        }
                        else
                        {
                            leaves.Add(src);
                        }
                    }
                }

                // S2A（上游参考实现（MIT）4a0551e4b 的语义）：守卫下拼成的句柄（R = c[b][a]; @P R |= c[b][s]），读处的守卫又对不上拼的守卫：phi 里还有句柄的第一个字本身和
                // 寄存器原先的值（未定义）。未定义的输入是读不执行的路径；单独一个字、又正是某个 OR 的一个源，是半路的句柄而不是另一个句柄。其余输入照旧须相同
                List<Operation> ors = leaves.ConvertAll(l => l.AsgOp as Operation).FindAll(o => o != null && o.Inst == Instruction.BitwiseOr);

                List<Operand> orWords = new();

                foreach (Operation o in ors)
                {
                    CollectLeaves(o.GetSource(0), orWords);
                    CollectLeaves(o.GetSource(1), orWords);
                }

                leaves.RemoveAll(l => l.Type == OperandType.Undefined ||
                    (l.Type == OperandType.ConstantBuffer && orWords.Exists(w => AreBothEqualConstantBuffers(w, l))));

                Operand firstSrc = leaves.Count != 0 ? leaves[0] : null;

                if (firstSrc == null || !leaves.TrueForAll(l => IsSameOperand(firstSrc, l, seeThrough: true)))
                {
                    outOperation = null;

                    return false;
                }

                asgOp = firstSrc.AsgOp;
            }

            if (asgOp is Operation operation)
            {
                outOperation = operation;

                return true;
            }

            outOperation = null;

            return false;
        }

        private static bool IsSameOperand(Operand x, Operand y, bool seeThrough)
        {
            if (seeThrough && x == y)
            {
                return true;
            }

            if (x.Type == y.Type && x.Type == OperandType.LocalVariable)
            {
                // Reference port: the second source may also be the same constant (a constant sampler ORed into a texture handle).
                return x.AsgOp is Operation xOp &&
                    y.AsgOp is Operation yOp &&
                    xOp.Inst == Instruction.BitwiseOr &&
                    yOp.Inst == Instruction.BitwiseOr &&
                    AreBothEqualConstantBuffers(xOp.GetSource(0), yOp.GetSource(0)) &&
                    (AreBothEqualConstantBuffers(xOp.GetSource(1), yOp.GetSource(1)) || (seeThrough && AreBothEqualConstants(xOp.GetSource(1), yOp.GetSource(1))));
            }

            return false;
        }

        // The values an operand can take through the phis it comes from (each phi visited once)
        private static void CollectLeaves(Operand operand, List<Operand> leaves)
        {
            HashSet<PhiNode> visited = new();
            Stack<Operand> pending = new();
            pending.Push(operand);

            while (pending.Count > 0)
            {
                Operand o = pending.Pop();

                if (o.AsgOp is PhiNode phi)
                {
                    if (visited.Add(phi))
                    {
                        for (int i = 0; i < phi.SourcesCount; i++)
                        {
                            pending.Push(phi.GetSource(i));
                        }
                    }
                }
                else
                {
                    leaves.Add(o);
                }
            }
        }

        private static bool IsSeparateSamplerWord(Operand operand)
        {
            const int Base = 0x568, End = Base + 8 * 128;   // c[2] 分离采样器表（nvn_mtl.m C2_SAMP），8 字节一项

            return operand.Type == OperandType.ConstantBuffer && operand.GetCbufSlot() == 2 && operand.GetCbufOffset() * 4 is >= Base and < End;
        }

        private static bool AreBothEqualConstantBuffers(Operand x, Operand y)
        {
            return x.Type == y.Type && x.Value == y.Value && x.Type == OperandType.ConstantBuffer;
        }

        private static bool AreBothEqualConstants(Operand x, Operand y)
        {
            return x.Type == y.Type && x.Value == y.Value && x.Type == OperandType.Constant;
        }

        private static Operand GetSourceForMaskedHandle(Operation asgOp, uint mask)
        {
            // Assume it was already checked that the operation is bitwise AND.

            Operand src0 = asgOp.GetSource(0);
            Operand src1 = asgOp.GetSource(1);

            if (src0.Type == OperandType.ConstantBuffer && src1.Type == OperandType.ConstantBuffer)
            {
                // We can't check if the mask matches here as both operands are from a constant buffer.
                // Be optimistic and assume it matches. Avoid constant buffer 1 as official drivers
                // uses this one to store compiler constants.

                return src0.GetCbufSlot() == 1 ? src1 : src0;
            }
            else if (src0.Type == OperandType.ConstantBuffer && src1.Type == OperandType.Constant)
            {
                if ((uint)src1.Value == mask)
                {
                    return src0;
                }
            }
            else if (src0.Type == OperandType.Constant && src1.Type == OperandType.ConstantBuffer)
            {
                if ((uint)src0.Value == mask)
                {
                    return src1;
                }
            }

            return null;
        }

        private static void SetHandle(
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TextureOperation texOp,
            int cbufOffset,
            int cbufSlot,
            bool rewriteSamplerType,
            bool isImage)
        {
            if (rewriteSamplerType)
            {
                SamplerType newType = gpuAccessor.QuerySamplerType(cbufOffset, cbufSlot);

                if (texOp.Inst.IsTextureQuery())
                {
                    texOp.Type = newType;
                }
                else if (texOp.Type == SamplerType.TextureBuffer && newType == SamplerType.Texture1D)
                {
                    int coordsCount = 2;

                    if (InstEmit.Sample1DAs2D)
                    {
                        newType = SamplerType.Texture2D;
                        texOp.InsertSource(coordsCount++, OperandHelper.Const(0));
                    }

                    if (!isImage &&
                        (texOp.Flags & TextureFlags.IntCoords) != 0 &&
                        (texOp.Flags & TextureFlags.LodLevel) == 0)
                    {
                        // IntCoords textures must always have explicit LOD.
                        texOp.SetLodLevelFlag();
                        texOp.InsertSource(coordsCount, OperandHelper.Const(0));
                    }

                    texOp.Type = newType;
                }
            }

            // S2A：texel buffer 图像操作的声明数值型必须与绑定视图一致（VUID-07753）。无绑定路径拿不到
            // 描述符格式，转有绑定后按描述符补齐——Unknown 时保持原样（与直接路径的未知格式行为一致）。
            if (isImage &&
                (texOp.Type & SamplerType.Mask) == SamplerType.TextureBuffer &&
                texOp.Format == TextureFormat.Unknown)
            {
                texOp.Format = gpuAccessor.QueryTextureFormat(cbufOffset, cbufSlot);
            }

            SetBindingPair setAndBinding = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                texOp.Type,
                texOp.Format,
                texOp.Flags & ~TextureFlags.Bindless,
                cbufSlot,
                cbufOffset);

            texOp.SetBinding(setAndBinding);
        }
    }
}
