#version 450
// Test fragment shader: texture binding 0 of the fragment stage (set 2, binding 2 * 128), sampled across the
// 64x32 target.
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 color;
layout(set = 2, binding = 256) uniform sampler2D tex;
void main() { color = texture(tex, gl_FragCoord.xy / vec2(64.0, 32.0)); }
