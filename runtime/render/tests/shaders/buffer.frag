#version 450
// Test fragment shader: buffer texture 0 of the fragment stage (set 2, binding 2 * 128 + 128), texel x / 16.
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 color;
layout(set = 2, binding = 384) uniform samplerBuffer texels;
void main() { color = texelFetch(texels, int(gl_FragCoord.x) / 16); }
