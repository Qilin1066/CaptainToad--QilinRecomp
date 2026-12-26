#version 450
// Test fragment shader: a texture (set 2, binding 2 * 128) read where the pixel is, a little beside it if the uniforms say so.
layout(location = 0) noperspective in vec2 place;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 22, std140) uniform Moved { vec4 words[2]; };
layout(set = 2, binding = 256) uniform sampler2D tex;
void main() { color = vec4(texture(tex, vec2(place.x + words[1].x, place.y + words[1].y)).x, 0.25, 0.5, 0.5); }
