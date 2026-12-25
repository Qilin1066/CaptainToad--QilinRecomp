#version 450
// Synthetic fragment fixture for the translated renderer's two generated uniform banks.
layout(location = 0) out vec4 color;
layout(set = 0, binding = 19, std140) uniform DriverBank { uvec4 storage_words[128]; };
layout(set = 0, binding = 21, std140) uniform TextureBank { uvec4 bound_words[32]; };
void main() {
    // Fragment storage slot 0 starts at 0x510. Its byte count is the third word.
    // The first bound texture handle starts at 0x20.
    color = vec4(float(storage_words[0x51].z) / 255.0, float(bound_words[2].x & 255u) / 255.0, 0.0, 1.0);
}
