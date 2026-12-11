#version 450
// Alpha test check: one triangle over the whole viewport.
void main() {
    const vec2 corner = vec2((gl_VertexIndex & 1) * 4.0 - 1.0, (gl_VertexIndex & 2) * 2.0 - 1.0);
    gl_Position = vec4(corner, 0.0, 1.0);
}
