#version 450
// Alpha test check: the translator's interface (the support buffer at set 0 binding 0, its member 0 the alpha test
// word; colour target 0 a float vec4), white with alpha 0, 1/8, .. 7/8 along x. The alpha test pass
// (tools/gpu/shader_xlate/AlphaTest.cs) is added by tools/gpu/gen_alpha_test_spv.py.
layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    uint alpha_test;
} support_buffer;
layout(location = 0) out vec4 color;
void main() {
    color = vec4(1.0, 1.0, 1.0, floor(gl_FragCoord.x) * 0.125);
}
