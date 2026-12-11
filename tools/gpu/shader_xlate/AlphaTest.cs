// NVN's alpha test (a colour state's NVNalphaFunc with the command buffer's alpha reference): Vulkan has no such
// fixed function, so the fragment program must discard the fragment itself. The translator can emit that (its
// AlphaTestCompare), but only fixed at translation, which would mean a SPIR-V module per compare function and
// reference. This pass instead adds it to the one module, driven by dynamic state: word 0 of the support buffer
// (set 0, binding 0; the translator's own, otherwise unused "alpha_test" field), which the renderer writes per
// draw, so the pipeline (and its key) does not change with the alpha test:
//   bits 0-2   the compare function as a VkCompareOp (NVNalphaFunc - 1), XOR 7: a zero word is ALWAYS, no test
//   bits 3-31  the reference: a float whose low 3 mantissa bits read as 0
// Before every OpReturn of the entry point, after the translator has stored the outputs:
//       if (!(out0.a <op> ref)) OpKill
// VkCompareOp's values are bit sets of less (1), equal (2) and greater (4), so the test is
//   (a < r && op & 1) || (a == r && op & 2) || (a > r && op & 4) || (unordered && op & 5 == 5)
// (ALWAYS is 7, so it passes every alpha, NaN too; a NaN passes only ALWAYS and NOT_EQUAL, as a GL-style alpha
// test does). The branch is uniform: one word load and a few ALU operations per fragment.
// Only fragment programs whose colour target 0 is a float vec4 (Location 0) get it: an integer target has no alpha
// test on the hardware either. Types the module already declares are reused (SPIR-V forbids duplicate
// non-aggregate types); the rest is added.

using System;
using System.Collections.Generic;

namespace ShaderXlate
{
    static class AlphaTest
    {
        const uint FunctionMask = 7, ReferenceMask = ~7u;  // runtime/gpu/include/nx/gpu/shader.hpp alpha_test_word

        const uint OpEntryPoint = 15, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23,
                   OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43, OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61,
                   OpAccessChain = 65, OpDecorate = 71, OpBitcast = 124, OpIsNan = 156, OpLogicalOr = 166,
                   OpLogicalAnd = 167, OpIEqual = 170, OpINotEqual = 171, OpFOrdEqual = 180,
                   OpFOrdLessThan = 184, OpFOrdGreaterThan = 186, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpSelectionMerge = 247,
                   OpLabel = 248, OpBranchConditional = 250, OpKill = 252, OpReturn = 253;
        const uint DecorationLocation = 30, DecorationComponent = 31, DecorationBinding = 33,
                   DecorationDescriptorSet = 34, StorageUniform = 2, StorageOutput = 3, ExecutionModelFragment = 4;

        static uint Inst(uint op, int words) => ((uint)words << 16) | op;

        // The module with the alpha test added, or null when it is not a fragment program with a float colour
        // target 0 and the support buffer (nothing to test against).
        public static byte[] Add(byte[] bytes)
        {
            uint[] w = new uint[bytes.Length / 4];
            Buffer.BlockCopy(bytes, 0, w, 0, w.Length * 4);
            uint bound = w[3];

            // ---- What the module declares ----
            uint entry = 0, boolType = 0, uintType = 0, floatType = 0, ptrOutFloat = 0, ptrUniformUint = 0;
            var vectors = new Dictionary<uint, (uint component, uint count)>();
            var structFirst = new Dictionary<uint, uint>();          // struct -> its member 0's type
            var pointerTarget = new Dictionary<uint, (uint storage, uint type)>();
            var location = new Dictionary<uint, uint>();
            var set = new Dictionary<uint, uint>();
            var binding = new Dictionary<uint, uint>();
            var hasComponent = new HashSet<uint>();
            var variables = new List<(uint var, uint ptrType, uint storage)>();
            int firstGlobal = -1, firstFunction = -1;
            for (int i = 5; i < w.Length; i += (int)(w[i] >> 16))
            {
                uint op = w[i] & 0xffff, n = w[i] >> 16;
                if (n == 0) return null;
                switch (op)
                {
                    case OpEntryPoint when w[i + 1] == ExecutionModelFragment: entry = w[i + 2]; break;
                    case OpDecorate when n >= 4 && w[i + 2] == DecorationLocation: location[w[i + 1]] = w[i + 3]; break;
                    case OpDecorate when n >= 4 && w[i + 2] == DecorationComponent: hasComponent.Add(w[i + 1]); break;
                    case OpDecorate when n >= 4 && w[i + 2] == DecorationDescriptorSet: set[w[i + 1]] = w[i + 3]; break;
                    case OpDecorate when n >= 4 && w[i + 2] == DecorationBinding: binding[w[i + 1]] = w[i + 3]; break;
                    case OpTypeBool: boolType = w[i + 1]; break;
                    case OpTypeInt when w[i + 2] == 32 && w[i + 3] == 0: uintType = w[i + 1]; break;
                    case OpTypeFloat when w[i + 2] == 32: floatType = w[i + 1]; break;
                    case OpTypeVector: vectors[w[i + 1]] = (w[i + 2], w[i + 3]); break;
                    case OpTypeStruct when n >= 3: structFirst[w[i + 1]] = w[i + 2]; break;
                    case OpTypePointer: pointerTarget[w[i + 1]] = (w[i + 2], w[i + 3]); break;
                    case OpVariable when firstFunction < 0: variables.Add((w[i + 2], w[i + 1], w[i + 3])); break;
                }
                bool global = op >= 19 && op <= 39 || op >= 41 && op <= 52 || op == OpVariable && firstFunction < 0;
                if (global && firstGlobal < 0) firstGlobal = i;
                if (op == OpFunction && firstFunction < 0) firstFunction = i;
            }
            if (entry == 0 || firstGlobal < 0 || firstFunction < 0 || floatType == 0 || uintType == 0) return null;

            // Colour target 0 (a float vec4 output at Location 0) and the support buffer (whose member 0 is a uint).
            uint target = 0, support = 0;
            foreach (var (v, ptr, storage) in variables)
            {
                if (!pointerTarget.TryGetValue(ptr, out var t)) continue;
                if (storage == StorageOutput && location.TryGetValue(v, out uint loc) && loc == 0 && !hasComponent.Contains(v) &&
                    vectors.TryGetValue(t.type, out var vec) && vec.component == floatType && vec.count == 4)
                    target = v;
                if (storage == StorageUniform && set.TryGetValue(v, out uint s) && s == 0 &&
                    binding.TryGetValue(v, out uint b) && b == 0 && structFirst.TryGetValue(t.type, out uint first) &&
                    first == uintType)
                    support = v;
            }
            if (target == 0 || support == 0) return null;
            foreach (var (ptr, t) in pointerTarget)
            {
                if (t.storage == StorageOutput && t.type == floatType) ptrOutFloat = ptr;
                if (t.storage == StorageUniform && t.type == uintType) ptrUniformUint = ptr;
            }

            // ---- Declarations: types and constants at the end of the global section ----
            var globals = new List<uint>();
            uint Next() => bound++;
            if (boolType == 0) { boolType = Next(); globals.AddRange([Inst(OpTypeBool, 2), boolType]); }
            if (ptrOutFloat == 0) { ptrOutFloat = Next(); globals.AddRange([Inst(OpTypePointer, 4), ptrOutFloat, StorageOutput, floatType]); }
            if (ptrUniformUint == 0) { ptrUniformUint = Next(); globals.AddRange([Inst(OpTypePointer, 4), ptrUniformUint, StorageUniform, uintType]); }
            uint Constant(uint value)
            {
                uint id = Next();
                globals.AddRange([Inst(OpConstant, 4), uintType, id, value]);
                return id;
            }
            uint c0 = Constant(0), c1 = Constant(1), c2 = Constant(2), c3 = Constant(3), c4 = Constant(4),
                 c5 = Constant(5), functionMask = Constant(FunctionMask), referenceMask = Constant(ReferenceMask);

            // The test and the discard; the block that held the OpReturn ends in the branch, and the OpReturn follows
            // in a new merge block.
            List<uint> Test()
            {
                var code = new List<uint>();
                uint Op(uint type, uint opcode, uint a, uint b)
                {
                    uint id = Next();
                    code.AddRange([Inst(opcode, 5), type, id, a, b]);
                    return id;
                }
                uint pa = Next(), alpha = Next(), pr = Next(), bits = Next(), reference = Next();
                code.AddRange([Inst(OpAccessChain, 5), ptrOutFloat, pa, target, c3]);
                code.AddRange([Inst(OpLoad, 4), floatType, alpha, pa]);
                code.AddRange([Inst(OpAccessChain, 5), ptrUniformUint, pr, support, c0]);
                code.AddRange([Inst(OpLoad, 4), uintType, bits, pr]);
                uint op = Op(uintType, OpBitwiseXor, Op(uintType, OpBitwiseAnd, bits, functionMask), functionMask);
                code.AddRange([Inst(OpBitcast, 4), floatType, reference, Op(uintType, OpBitwiseAnd, bits, referenceMask)]);
                uint Bit(uint mask) => Op(boolType, OpINotEqual, Op(uintType, OpBitwiseAnd, op, mask), c0);
                uint passUnordered = Op(boolType, OpIEqual, Op(uintType, OpBitwiseAnd, op, c5), c5);
                uint nanA = Next(), nanR = Next();
                code.AddRange([Inst(OpIsNan, 4), boolType, nanA, alpha]);
                code.AddRange([Inst(OpIsNan, 4), boolType, nanR, reference]);
                uint less = Op(boolType, OpLogicalAnd, Op(boolType, OpFOrdLessThan, alpha, reference), Bit(c1));
                uint equal = Op(boolType, OpLogicalAnd, Op(boolType, OpFOrdEqual, alpha, reference), Bit(c2));
                uint greater = Op(boolType, OpLogicalAnd, Op(boolType, OpFOrdGreaterThan, alpha, reference), Bit(c4));
                uint unordered = Op(boolType, OpLogicalAnd, Op(boolType, OpLogicalOr, nanA, nanR), passUnordered);
                uint pass = Op(boolType, OpLogicalOr, Op(boolType, OpLogicalOr, less, equal), Op(boolType, OpLogicalOr, greater, unordered));
                uint kill = Next(), merge = Next();
                code.AddRange([Inst(OpSelectionMerge, 3), merge, 0]);
                code.AddRange([Inst(OpBranchConditional, 4), pass, merge, kill]);
                code.AddRange([Inst(OpLabel, 2), kill, Inst(OpKill, 1)]);
                code.AddRange([Inst(OpLabel, 2), merge]);
                return code;
            }

            // ---- The module again, with the additions ----
            var result = new List<uint>(w.Length + 512);
            for (int i = 0; i < 5; i++) result.Add(w[i]);
            uint function = 0;
            int sites = 0;
            for (int i = 5; i < w.Length; i += (int)(w[i] >> 16))
            {
                uint op = w[i] & 0xffff, n = w[i] >> 16;
                if (i == firstFunction) result.AddRange(globals);
                if (op == OpFunction) function = w[i + 2];
                if (op == OpReturn && function == entry)
                {
                    result.AddRange(Test());
                    sites++;
                }
                for (int k = 0; k < n; k++) result.Add(w[i + k]);
                if (op == OpFunctionEnd) function = 0;
            }
            if (sites == 0) return null;
            result[3] = bound;
            byte[] output = new byte[result.Count * 4];
            Buffer.BlockCopy(result.ToArray(), 0, output, 0, output.Length);
            return output;
        }
    }
}
