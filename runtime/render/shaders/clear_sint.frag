#version 450
layout(push_constant) uniform Push { vec4 color; } push;
layout(location = 0) out ivec4 color;
void main() { color = ivec4(push.color); }
