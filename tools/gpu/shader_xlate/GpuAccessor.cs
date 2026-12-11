// What the Ryubing shader translator asks of "the GPU", answered from the program file alone.
// Adapted from StaticGpuAccessor.cs of a SPIR-V harness (MIT, see THIRD-PARTY-NOTICES.md); changes: every
// stage's binding range (geometry and tessellation too), the host answered as a portable Vulkan 1.2 desktop GPU
// rather than one driver, and the draw-time defaults collected in one place.
//
// In an emulator these queries read live Maxwell state (bound constant buffers, the texture pool, the 3D engine
// registers). Ahead of time there is only the code block and its NVN control section, so each answer is read from
// those or is a fixed default. The defaults that stand in for draw-time state are what a runtime variant key would
// hold; runtime/gpu/README.md lists them.

using Ryujinx.Graphics.Shader;
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace ShaderXlate
{
    sealed class GpuAccessor : IGpuAccessor
    {
        // The descriptor layout of the translator's Vulkan back end: one set per resource kind, a fixed binding
        // range per stage inside each set. runtime/gpu/include/nx/gpu/shader.hpp repeats these numbers.
        public const int UniformSet = 0, StorageSet = 1, TextureSet = 2, ImageSet = 3;
        public const int MaxUniformBuffersPerStage = 18;  // c[0]..c[17]
        public const int MaxStorageBuffersPerStage = 16;
        public const int MaxTexturesPerStage = 64;
        public const int MaxImagesPerStage = 16;
        const int ShaderStages = 5;                        // vertex/compute, fragment, geometry, tess control, tess eval
        const int ReservedUniformBuffers = 1;              // binding 0 of each stage range: the support buffer

        readonly byte[] _code;
        readonly int _constOff, _constSize;
        readonly int _stageSlot;
        readonly int _localX, _localY, _localZ, _sharedSize;
        int _staticTextures, _staticImages, _arrayTextures, _arrayImages;

        public readonly List<string> Messages = new();
        public readonly SortedSet<string> DrawTimeQueries = new();

        public static int StageSlot(ShaderStage stage) => stage switch
        {
            ShaderStage.Fragment => 1,
            ShaderStage.Geometry => 2,
            ShaderStage.TessellationControl => 3,
            ShaderStage.TessellationEvaluation => 4,
            _ => 0,
        };

        public GpuAccessor(byte[] code, int constOff, int constSize, ShaderStage stage, byte[] ctrl)
        {
            // Padded so the decoder may read past the program end without bounds errors.
            _code = new byte[(code.Length + 0x1000 + 7) & ~7];
            code.CopyTo(_code, 0);
            _constOff = constOff;
            _constSize = constSize;
            _stageSlot = StageSlot(stage);
            _localX = _localY = _localZ = 1;
            if (ctrl.Length >= 0x758)
            {
                _localX = Math.Max(1, BitConverter.ToInt32(ctrl, 0x748));
                _localY = Math.Max(1, BitConverter.ToInt32(ctrl, 0x74c));
                _localZ = Math.Max(1, BitConverter.ToInt32(ctrl, 0x750));
                _sharedSize = BitConverter.ToInt32(ctrl, 0x754);
            }
        }

        public void Log(string message)
        {
            lock (Messages) Messages.Add(message);
        }

        // "GPU addresses" are offsets in the code block; the caller passes the program start.
        public ReadOnlySpan<ulong> GetCode(ulong address, int minimumSize)
        {
            return MemoryMarshal.Cast<byte, ulong>(new ReadOnlySpan<byte>(_code, (int)address, _code.Length - (int)address));
        }

        // The constant data the compiler appended to the block is what NVN binds as c[1]; the translator reads it to
        // follow indirect branch (BRX) tables.
        public uint ConstantBuffer1Read(int offset)
        {
            return offset >= 0 && offset + 4 <= _constSize ? BitConverter.ToUInt32(_code, _constOff + offset) : 0;
        }

        public SetBindingPair CreateConstantBufferBinding(int index)
        {
            return new(UniformSet, _stageSlot * MaxUniformBuffersPerStage + index + ReservedUniformBuffers);
        }

        public SetBindingPair CreateStorageBufferBinding(int index)
        {
            return new(StorageSet, _stageSlot * MaxStorageBuffersPerStage + index);
        }

        // Single textures: per stage, 2 x max slots (plain textures first, buffer textures in the upper half).
        // Arrays (bindless turned into an array of textures): after every stage's range.
        public SetBindingPair CreateTextureBinding(int count, bool isBuffer)
        {
            int binding = count == 1
                ? _stageSlot * MaxTexturesPerStage * 2 + (_staticTextures++) + (isBuffer ? MaxTexturesPerStage : 0)
                : MaxTexturesPerStage * ShaderStages * 2 + _arrayTextures++;
            return new(TextureSet, binding);
        }

        public SetBindingPair CreateImageBinding(int count, bool isBuffer)
        {
            int binding = count == 1
                ? _stageSlot * MaxImagesPerStage * 2 + (_staticImages++) + (isBuffer ? MaxImagesPerStage : 0)
                : MaxImagesPerStage * ShaderStages * 2 + _arrayImages++;
            return new(ImageSet, binding);
        }

        // Per-texture state of the texture/sampler descriptors at draw time. Defaults: 2D, normalized coordinates,
        // RGBA8 (the format only matters for typed image access).
        public SamplerType QuerySamplerType(int handle, int cbufSlot = -1)
        {
            DrawTimeQueries.Add("samplerType");
            return SamplerType.Texture2D;
        }

        public bool QueryTextureCoordNormalized(int handle, int cbufSlot = -1)
        {
            DrawTimeQueries.Add("coordNormalized");
            return true;
        }

        public TextureFormat QueryTextureFormat(int handle, int cbufSlot = -1)
        {
            DrawTimeQueries.Add("textureFormat");
            return TextureFormat.R8G8B8A8Unorm;
        }

        public bool QueryHasUnalignedStorageBuffer()
        {
            DrawTimeQueries.Add("unalignedStorage");
            return false;
        }

        public bool QueryHasConstantBufferDrawParameters()
        {
            DrawTimeQueries.Add("drawParameters");
            return false;
        }

        public int QueryComputeLocalSizeX() => _localX;
        public int QueryComputeLocalSizeY() => _localY;
        public int QueryComputeLocalSizeZ() => _localZ;
        public int QueryComputeSharedMemorySize() => _sharedSize;

        public int QuerySamplerArrayLengthFromPool() { DrawTimeQueries.Add("poolSize"); return 4096; }
        public int QueryTextureArrayLengthFromPool() { DrawTimeQueries.Add("poolSize"); return 4096; }
        public int QueryTextureArrayLengthFromBuffer(int slot) { DrawTimeQueries.Add("cbufSize"); return 32; }

        // Default graphics state: triangles, no alpha test, float vertex attributes and render targets, depth 0..1,
        // origin upper left (what the translator's Vulkan back end is given). All of it is draw-time state.
        public GpuGraphicsState QueryGraphicsState()
        {
            DrawTimeQueries.Add("graphicsState");
            return new GpuGraphicsState(
                earlyZForce: false,
                topology: InputTopology.Triangles,
                tessCw: false,
                tessPatchType: TessPatchType.Triangles,
                tessSpacing: TessSpacing.EqualSpacing,
                alphaToCoverageEnable: false,
                alphaToCoverageDitherEnable: false,
                viewportTransformDisable: false,
                depthMode: false,
                programPointSizeEnable: false,
                pointSize: 1f,
                alphaTestCompare: AlphaTestOp.Always,
                alphaTestReference: 0f,
                attributeTypes: default,
                hasConstantBufferDrawParameters: false,
                fragmentOutputTypes: default,
                dualSourceBlendEnable: false,
                yNegateEnabled: false,
                originUpperLeft: true,
                halvePrimitiveId: false);
        }

        // The host: what every Vulkan 1.2 desktop driver the port targets has (and MoltenVK, except geometry
        // shaders, which only the fin-fur program uses). No float64 (lowered), no ballot extension, no transform
        // feedback, subgroups of 32.
        public bool QueryHostReducedPrecision() => false;
        public bool QueryHostSupportsGeometryShader() => true;
        public bool QueryHostSupportsGeometryShaderPassthrough() => false;
        public bool QueryHostSupportsTransformFeedback() => false;
        public bool QueryHostSupportsShaderFloat64() => false;
        public bool QueryHostSupportsShaderBallot() => false;
        public bool QueryHostSupportsViewportMask() => false;
        public bool QueryHostSupportsNonConstantTextureOffset() => false;
        public bool QueryHostSupportsTextureShadowLod() => false;
        public bool QueryHostSupportsFragmentShaderInterlock() => false;
        public bool QueryHostSupportsShaderNonUniformIndexing() => true;
        public int QueryHostSubgroupSize() => 32;
    }
}
