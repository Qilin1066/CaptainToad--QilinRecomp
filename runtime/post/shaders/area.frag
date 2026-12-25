#version 450
// A downscale in linear light with a box (area) filter: each output pixel is the average of the source pixels its
// footprint covers, each weighted by the part of it covered (exact at whole ratios, and at any other ratio). The
// source holds sRGB-encoded values (a UNORM view of the game's frame buffer): decoded, averaged, encoded again.
layout(set = 0, binding = 0) uniform sampler2D src;
layout(push_constant) uniform Push {
    vec2 scale;     // source pixels per output pixel, each way (1 to 16)
    ivec2 size;     // the source's size
    uint whole;     // exact integer scale on both axes
} pc;
layout(location = 0) out vec4 colour;

vec3 to_linear(vec3 c) {
    return mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, lessThanEqual(c, vec3(0.04045)));
}
vec3 to_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, c * 12.92, lessThanEqual(c, vec3(0.0031308)));
}

vec4 linear_texel(ivec2 p) {
    const vec4 t = texelFetch(src, p, 0);
    return vec4(to_linear(t.rgb), t.a);
}

void main() {
    if (pc.whole != 0u) {
        const ivec2 steps = ivec2(pc.scale);
        const ivec2 first = ivec2(gl_FragCoord.xy) * steps;
        const ivec2 last = first + steps;
        vec4 sum = vec4(0.0);
        for (int y = first.y; y < last.y; ++y)
            for (int x = first.x; x < last.x; ++x)
                sum += linear_texel(ivec2(x, y));
        sum /= float(steps.x * steps.y);
        colour = vec4(to_srgb(sum.rgb), sum.a);
        return;
    }

    const vec2 lo = floor(gl_FragCoord.xy) * pc.scale;
    const vec2 hi = min(lo + pc.scale, vec2(pc.size));
    const ivec2 first = ivec2(floor(lo)), last = ivec2(ceil(hi));  // (last: one past)
    const vec2 covered = max(hi - lo, vec2(0.0));
    vec4 sum = vec4(0.0);
    for (int y = first.y; y < last.y; ++y) {
        const float wy = min(hi.y, float(y + 1)) - max(lo.y, float(y));
        for (int x = first.x; x < last.x; ++x) {
            const float w = wy * (min(hi.x, float(x + 1)) - max(lo.x, float(x)));
            sum += linear_texel(ivec2(x, y)) * w;
        }
    }
    sum /= max(covered.x * covered.y, 1e-6);
    colour = vec4(to_srgb(sum.rgb), sum.a);
}
