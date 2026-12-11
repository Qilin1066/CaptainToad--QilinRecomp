// The shader pack runtime/gpu reads (runtime/gpu/src/shader_pack.cpp is the reader; the layout is described in
// runtime/gpu/include/nx/gpu/shader.hpp). All numbers little endian.
//
//   file:   "TOADSPV1", u32 version (1), u32 count, u64 index offset, then the records, then the index:
//           count x { u8 key[16], u64 record offset, u32 record bytes, u32 0 }, sorted by key.
//   record: u32 words. Header (RecordHeaderWords): stage (nn::gfx order), flags, local size x/y/z, shared memory,
//           fragment output map, clip distances, input location mask, output location mask, input types (2 words,
//           2 bits per location), output types (2 words), constant data offset, constant data size, uniform buffer
//           count, storage buffer count, texture count, image count, SPIR-V word count. Then uniform buffers (set,
//           binding, slot, flags), storage buffers (set, binding, slot, address bank, address offset, flags),
//           textures and images (set, binding, sampler type, format, handle bank, handle word, array length,
//           flags), then the SPIR-V.

using Ryujinx.Graphics.Shader;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;

namespace ShaderXlate
{
    static class Pack
    {
        const uint Version = 1;
        const int RecordHeaderWords = 21;

        static uint StageNumber(ShaderStage s) => s switch
        {
            ShaderStage.Vertex => 0,
            ShaderStage.TessellationControl => 1,
            ShaderStage.TessellationEvaluation => 2,
            ShaderStage.Geometry => 3,
            ShaderStage.Fragment => 4,
            _ => 5,
        };

        public static byte[] Record(ShaderProgramInfo info, byte[] spv, byte[] ctrl, bool debugMode, bool depthRemap = false, bool alphaTest = false)
        {
            List<uint> w = new();
            uint flags = (info.UsesFragCoord ? 1u : 0) | (info.UsesInstanceId ? 2u : 0) | (info.UsesDrawParameters ? 4u : 0) |
                         (info.UsesRtLayer ? 8u : 0) | (debugMode ? 16u : 0) | (depthRemap ? 32u : 0) |
                         (alphaTest ? 64u : 0);
            uint[] words = new uint[spv.Length / 4];
            Buffer.BlockCopy(spv, 0, words, 0, words.Length * 4);
            (uint inMask, ulong inTypes, uint outMask, ulong outTypes) = InterfaceOf(words);
            bool compute = info.Stage == ShaderStage.Compute;
            w.Add(StageNumber(info.Stage));
            w.Add(flags);
            w.Add(compute ? (uint)Math.Max(1, BitConverter.ToInt32(ctrl, 0x748)) : 0);
            w.Add(compute ? (uint)Math.Max(1, BitConverter.ToInt32(ctrl, 0x74c)) : 0);
            w.Add(compute ? (uint)Math.Max(1, BitConverter.ToInt32(ctrl, 0x750)) : 0);
            w.Add(compute ? BitConverter.ToUInt32(ctrl, 0x754) : 0);
            w.Add((uint)info.FragmentOutputMap);
            w.Add(info.ClipDistancesWritten);
            w.Add(inMask);
            w.Add(outMask);
            w.Add((uint)inTypes);
            w.Add((uint)(inTypes >> 32));
            w.Add((uint)outTypes);
            w.Add((uint)(outTypes >> 32));
            w.Add(BitConverter.ToUInt32(ctrl, 0x700));
            w.Add(BitConverter.ToUInt32(ctrl, 0x6fc));
            w.Add((uint)info.CBuffers.Count);
            w.Add((uint)info.SBuffers.Count);
            w.Add((uint)info.Textures.Count);
            w.Add((uint)info.Images.Count);
            w.Add((uint)words.Length);
            foreach (BufferDescriptor b in info.CBuffers)
                w.AddRange([(uint)b.Set, (uint)b.Binding, b.Slot, (uint)b.Flags]);
            foreach (BufferDescriptor b in info.SBuffers)
                w.AddRange([(uint)b.Set, (uint)b.Binding, b.Slot, b.SbCbSlot, b.SbCbOffset, (uint)b.Flags]);
            foreach (TextureDescriptor t in info.Textures.Concat(info.Images))
                w.AddRange([(uint)t.Set, (uint)t.Binding, (uint)t.Type, (uint)t.Format, (uint)t.CbufSlot, (uint)t.HandleIndex,
                            (uint)t.ArrayLength, (t.Separate ? 1u : 0) | ((uint)t.Flags << 8)]);
            w.AddRange(words);
            byte[] record = new byte[w.Count * 4];
            Buffer.BlockCopy(w.ToArray(), 0, record, 0, record.Length);
            return record;
        }

        // Locations of the module's Input and Output variables (built-ins have none) and their numeric type:
        // 0 float, 1 signed int, 2 unsigned int (2 bits per location).
        static (uint, ulong, uint, ulong) InterfaceOf(uint[] spv)
        {
            const int OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28, OpTypePointer = 32,
                      OpVariable = 59, OpDecorate = 71, DecorationLocation = 30;
            Dictionary<uint, uint> location = new(), kind = new(), element = new(), pointee = new();
            List<(uint type, uint id, uint storage)> vars = new();
            for (int i = 5; i < spv.Length;)
            {
                int n = (int)(spv[i] >> 16), op = (int)(spv[i] & 0xffff);
                if (n == 0) break;
                switch (op)
                {
                    case OpDecorate when spv[i + 2] == DecorationLocation: location[spv[i + 1]] = spv[i + 3]; break;
                    case OpTypeInt: kind[spv[i + 1]] = spv[i + 3] != 0 ? 1u : 2u; break;
                    case OpTypeFloat: kind[spv[i + 1]] = 0; break;
                    case OpTypeVector: case OpTypeArray: element[spv[i + 1]] = spv[i + 2]; break;
                    case OpTypePointer: pointee[spv[i + 1]] = spv[i + 3]; break;
                    case OpVariable: vars.Add((spv[i + 1], spv[i + 2], spv[i + 3])); break;
                }
                i += n;
            }
            uint inMask = 0, outMask = 0;
            ulong inTypes = 0, outTypes = 0;
            foreach ((uint type, uint id, uint storage) in vars)
            {
                if ((storage != 1 && storage != 3) || !location.TryGetValue(id, out uint loc) || loc >= 32) continue;
                uint t = pointee.GetValueOrDefault(type);
                for (int depth = 0; depth < 4 && !kind.ContainsKey(t) && element.ContainsKey(t); depth++) t = element[t];
                ulong k = kind.GetValueOrDefault(t);
                if (storage == 1) { inMask |= 1u << (int)loc; inTypes |= k << (int)(2 * loc); }
                else { outMask |= 1u << (int)loc; outTypes |= k << (int)(2 * loc); }
            }
            return (inMask, inTypes, outMask, outTypes);
        }

        public static int Write(string path, IEnumerable<(string key, byte[] record)> entries)
        {
            List<(byte[] key, long offset, int size)> index = new();
            using FileStream f = new(path, FileMode.Create, FileAccess.Write);
            using BinaryWriter w = new(f);
            w.Write("TOADSPV1"u8.ToArray());
            w.Write(Version);
            w.Write(0u);   // count, patched below
            w.Write(0ul);  // index offset, patched below
            foreach ((string key, byte[] record) in entries)
            {
                while (f.Position % 8 != 0) w.Write((byte)0);
                index.Add((Convert.FromHexString(key), f.Position, record.Length));
                w.Write(record);
            }
            while (f.Position % 8 != 0) w.Write((byte)0);
            long indexOffset = f.Position;
            foreach ((byte[] key, long offset, int size) in index.OrderBy(e => Convert.ToHexString(e.key), StringComparer.Ordinal))
            {
                w.Write(key);
                w.Write(offset);
                w.Write(size);
                w.Write(0u);
            }
            f.Position = 12;
            w.Write((uint)index.Count);
            w.Write(indexOffset);
            return index.Count;
        }
    }
}
