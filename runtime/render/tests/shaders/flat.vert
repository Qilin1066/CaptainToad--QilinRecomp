#version 450
// Test vertex shader: position and colour from the vertex buffer (locations 0 and 1).
layout(location = 0) in vec4 position;
layout(location = 1) in vec4 color;
layout(location = 0) out vec4 v_color;
void main() {
    gl_Position = position;
    v_color = color;
    gl_PointSize = 1.0;  // (polygon mode POINT)
}
