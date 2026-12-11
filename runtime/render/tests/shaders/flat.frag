#version 450
// Test fragment shader: the vertex colour times a tint from the game's uniform buffer 0 (c[3]: fragment binding
// 18 + 1 + 3).
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 22, std140) uniform Bank3 { vec4 tint; };
void main() { color = v_color * tint; }
