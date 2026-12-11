#version 450
// Test fragment shader: texture binding 0 of the fragment stage (set 2, binding 2 * 128) as a cube, sampled towards +x.
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 color;
layout(set = 2, binding = 256) uniform samplerCube tex;
void main() { color = texture(tex, vec3(1.0, 0.25, 0.25)); }
