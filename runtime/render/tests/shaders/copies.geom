#version 450
// Test geometry shader: each triangle emitted twice, as it is and moved right by half the target, its colour's red
// and blue swapped.
layout(triangles) in;
layout(triangle_strip, max_vertices = 6) out;
layout(location = 0) in vec4 v_color[];
layout(location = 0) out vec4 g_color;
void main() {
    for (int copy = 0; copy < 2; ++copy) {
        for (int i = 0; i < 3; ++i) {
            gl_Position = gl_in[i].gl_Position + vec4(float(copy), 0.0, 0.0, 0.0);
            g_color = v_color[i].bgra;
            EmitVertex();
        }
        EndPrimitive();
    }
}
