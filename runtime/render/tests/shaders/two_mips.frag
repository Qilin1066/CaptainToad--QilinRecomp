#version 450
layout(location = 0) out vec4 color;
layout(set = 2, binding = 256) uniform sampler2D first_image;
layout(set = 2, binding = 257) uniform sampler2D second_image;
void main() {
    color = texture(first_image, vec2(0.5)) + texture(second_image, vec2(0.5));
}
