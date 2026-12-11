#version 450
layout(push_constant) uniform Push { vec4 color; } push;
layout(location = 0) out uvec4 color;
void main() { color = uvec4(max(push.color, vec4(0.0))); }
