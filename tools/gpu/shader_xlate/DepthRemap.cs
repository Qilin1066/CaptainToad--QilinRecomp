// NVN's depth mode NEAR_IS_MINUS_W (clip z in -w..w), on a Vulkan device without VK_EXT_depth_clip_control: the
// last pre-rasterization stage must end with z = (z + w) / 2. The translator can emit that itself (its DepthMode),
// but only fixed at translation, which would mean a second SPIR-V for every vertex program. This pass instead adds
// it to the one SPIR-V module, behind a boolean specialization constant (SpecId kSpecId, default false): the
// renderer turns it on at pipeline creation where it needs it, for the stage that feeds the rasterizer.
//
// Where: before every OpReturn of the entry point (vertex, tessellation evaluation) and before every
// OpEmitVertex / OpEmitStreamVertex (geometry), the places the translator itself puts its DepthMode code:
//   z' = spec ? z * 0.5 + w * 0.5 : z      on gl_Position (a BuiltIn Position variable or block member)
// and after each emit, z back as it was (as the translator does).
// Types the module already declares are reused (SPIR-V forbids duplicate non-aggregate types); the rest is added.

using System;
using System.Collections.Generic;

namespace ShaderXlate
{
    static class DepthRemap
    {
        public const uint SpecId = 1;  // runtime/gpu/include/nx/gpu/shader.hpp kDepthRemapSpecId

        const uint OpEntryPoint = 15, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypePointer = 32,
                   OpSpecConstantFalse = 49, OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61,
                   OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72, OpConstant = 43,
                   OpFAdd = 129, OpFMul = 133, OpSelect = 169, OpEmitVertex = 218, OpEmitStreamVertex = 220,
                   OpReturn = 253;
        const uint DecorationSpecId = 1, DecorationBuiltIn = 11, BuiltInPosition = 0, StorageOutput = 3;

        static uint Inst(uint op, int words) => ((uint)words << 16) | op;

        // The module with the remap added, or null when it has no gl_Position output (nothing to remap).
        public static byte[] Add(byte[] bytes)
        {
            uint[] w = new uint[bytes.Length / 4];
            Buffer.BlockCopy(bytes, 0, w, 0, w.Length * 4);
            uint bound = w[3];

            // ---- What the module declares ----
            uint entry = 0, boolType = 0, intType = 0, floatType = 0, ptrOutFloat = 0;
            uint positionVar = 0, positionStruct = 0, positionMember = 0;
            var positionVars = new HashSet<uint>();                 // variables decorated BuiltIn Position
            var positionMembers = new Dictionary<uint, uint>();      // block struct -> its Position member
            var pointerTarget = new Dictionary<uint, (uint storage, uint type)>();
            var outputVars = new List<(uint var, uint ptrType)>();
            int firstGlobal = -1, firstFunction = -1;
            for (int i = 5; i < w.Length; i += (int)(w[i] >> 16))
            {
                uint op = w[i] & 0xffff, n = w[i] >> 16;
                if (n == 0) return null;
                switch (op)
                {
                    case OpEntryPoint: entry = w[i + 2]; break;
                    case OpDecorate when n >= 4 && w[i + 2] == DecorationBuiltIn && w[i + 3] == BuiltInPosition:
                        positionVars.Add(w[i + 1]); break;
                    case OpMemberDecorate when n >= 5 && w[i + 3] == DecorationBuiltIn && w[i + 4] == BuiltInPosition:
                        positionMembers[w[i + 1]] = w[i + 2]; break;
                    case OpTypeBool: boolType = w[i + 1]; break;
                    case OpTypeInt when w[i + 2] == 32 && intType == 0: intType = w[i + 1]; break;
                    case OpTypeFloat when w[i + 2] == 32: floatType = w[i + 1]; break;
                    case OpTypePointer:
                        pointerTarget[w[i + 1]] = (w[i + 2], w[i + 3]);
                        break;
                    case OpVariable when w[i + 3] == StorageOutput: outputVars.Add((w[i + 2], w[i + 1])); break;
                }
                bool global = op >= 19 && op <= 39 || op >= 41 && op <= 52 || op == OpVariable && firstFunction < 0;
                if (global && firstGlobal < 0) firstGlobal = i;
                if (op == OpFunction && firstFunction < 0) firstFunction = i;
            }
            if (entry == 0 || firstGlobal < 0 || firstFunction < 0) return null;
            // The output gl_Position: a plain vec4 Output variable, or the Output block (not an array: the stages
            // done here write one vertex at a time) with a Position member. Inputs (geometry's gl_in) are left alone.
            foreach (var (v, ptr) in outputVars)
            {
                if (positionVars.Contains(v)) { positionVar = v; positionStruct = 0; break; }
                if (pointerTarget.TryGetValue(ptr, out var t) && positionMembers.TryGetValue(t.type, out uint m))
                {
                    positionVar = v; positionStruct = t.type; positionMember = m;
                }
            }
            if (positionVar == 0) return null;
            foreach (var (ptr, t) in pointerTarget)
                if (t.storage == StorageOutput && t.type == floatType && floatType != 0) ptrOutFloat = ptr;

            // ---- Declarations: decoration, then types and constants at the end of the global section ----
            var decorations = new List<uint>();
            var globals = new List<uint>();
            uint Next() => bound++;
            if (floatType == 0) { floatType = Next(); globals.AddRange([Inst(OpTypeFloat, 3), floatType, 32]); }
            if (boolType == 0) { boolType = Next(); globals.AddRange([Inst(OpTypeBool, 2), boolType]); }
            if (intType == 0) { intType = Next(); globals.AddRange([Inst(OpTypeInt, 4), intType, 32, 1]); }
            if (ptrOutFloat == 0) { ptrOutFloat = Next(); globals.AddRange([Inst(OpTypePointer, 4), ptrOutFloat, StorageOutput, floatType]); }
            uint spec = Next(), half = Next(), two = Next(), three = Next(), member = Next();
            globals.AddRange([Inst(OpSpecConstantFalse, 3), boolType, spec]);
            globals.AddRange([Inst(OpConstant, 4), floatType, half, BitConverter.SingleToUInt32Bits(0.5f)]);
            globals.AddRange([Inst(OpConstant, 4), intType, two, 2]);
            globals.AddRange([Inst(OpConstant, 4), intType, three, 3]);
            globals.AddRange([Inst(OpConstant, 4), intType, member, positionMember]);
            decorations.AddRange([Inst(OpDecorate, 4), spec, DecorationSpecId, SpecId]);

            // The remap, and the store that puts the original z back (after an emit: Maxwell outputs keep their values
            // from one emitted vertex to the next, and the translator's own DepthMode restores z the same way).
            (List<uint> code, uint[] restore) Remap()
            {
                uint pz = Next(), pw = Next(), z = Next(), wv = Next(), a = Next(), b = Next(), c = Next(), s = Next();
                var code = new List<uint>();
                if (positionStruct != 0)
                {
                    code.AddRange([Inst(OpAccessChain, 6), ptrOutFloat, pz, positionVar, member, two]);
                    code.AddRange([Inst(OpAccessChain, 6), ptrOutFloat, pw, positionVar, member, three]);
                }
                else
                {
                    code.AddRange([Inst(OpAccessChain, 5), ptrOutFloat, pz, positionVar, two]);
                    code.AddRange([Inst(OpAccessChain, 5), ptrOutFloat, pw, positionVar, three]);
                }
                code.AddRange([Inst(OpLoad, 4), floatType, z, pz]);
                code.AddRange([Inst(OpLoad, 4), floatType, wv, pw]);
                code.AddRange([Inst(OpFMul, 5), floatType, a, z, half]);
                code.AddRange([Inst(OpFMul, 5), floatType, b, wv, half]);
                code.AddRange([Inst(OpFAdd, 5), floatType, c, a, b]);
                code.AddRange([Inst(OpSelect, 6), floatType, s, spec, c, z]);
                code.AddRange([Inst(OpStore, 3), pz, s]);
                return (code, [Inst(OpStore, 3), pz, z]);
            }

            // ---- The module again, with the additions ----
            var result = new List<uint>(w.Length + 256);
            for (int i = 0; i < 5; i++) result.Add(w[i]);
            uint function = 0;
            int sites = 0;
            for (int i = 5; i < w.Length; i += (int)(w[i] >> 16))
            {
                uint op = w[i] & 0xffff, n = w[i] >> 16;
                if (i == firstGlobal) result.AddRange(decorations);
                if (i == firstFunction) result.AddRange(globals);
                if (op == OpFunction) function = w[i + 2];
                bool emit = op == OpEmitVertex || op == OpEmitStreamVertex;
                uint[] restore = null;
                if (emit || op == OpReturn && function == entry)
                {
                    var (code, back) = Remap();
                    result.AddRange(code);
                    if (emit) restore = back;
                    sites++;
                }
                for (int k = 0; k < n; k++) result.Add(w[i + k]);
                if (restore != null) result.AddRange(restore);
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
