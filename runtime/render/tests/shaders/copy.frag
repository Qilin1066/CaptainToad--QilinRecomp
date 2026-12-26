#version 450
// Test fragment shader: texture binding 0 of the fragment stage (set 2, binding 2 * 128) at the place place.vert gives, as it is:
// the game's last draw, which enlarges its picture.
layout(location = 0) noperspective in vec2 place;
layout(location = 0) out vec4 color;
layout(set = 2, binding = 256) uniform sampler2D tex;
void main() {
    const vec4 found = texture(tex, place);
    color.x = found.x;
    color.y = found.y;
    color.z = found.z;
    color.w = found.w;
}
