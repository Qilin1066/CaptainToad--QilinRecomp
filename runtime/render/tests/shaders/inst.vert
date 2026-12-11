#version 450
// Test vertex shader for instancing: the position offset per instance (location 2), the colour per instance or per
// n instances (location 1).
layout(location = 0) in vec4 position;
layout(location = 1) in vec4 color;
layout(location = 2) in vec4 offset;
layout(location = 0) out vec4 v_color;
void main() {
    gl_Position = position + vec4(offset.xy, 0.0, 0.0);
    v_color = color;
}
