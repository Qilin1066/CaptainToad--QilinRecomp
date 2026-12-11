#version 450
// FXAA: fast approximate anti-aliasing at the image's own size, after Timothy Lottes' algorithm (NVIDIA, 2009-2011),
// written here. A pixel whose four neighbours' luma differs little from its own is kept exactly. On an edge: the
// edge's direction from the luma's second differences, the side it lies on from the steeper gradient, both ends
// searched along it; the pixel is resampled across the edge by how near it is to the end where the edge comes
// closest, and at least by the sub-pixel blend that thin features and single-pixel noise get.
layout(set = 0, binding = 0) uniform sampler2D src;  // bilinear, clamped at the edges
layout(push_constant) uniform Push {
    vec2 texel;  // 1 / the image's size
} pc;
layout(location = 0) out vec4 colour;

const float kEdgeThreshold = 1.0 / 8.0;     // contrast below this fraction of the brightest neighbour: no edge
const float kEdgeThresholdMin = 1.0 / 16.0; // ... or below this at all (dark areas)
const float kSubpixel = 0.75;               // the sub-pixel blend's strength
const int kSteps = 12;
const float kStep[kSteps] = float[](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);

// Luma of the stored (gamma-encoded) values: perceptual, as the edge thresholds expect.
float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
float luma_at(vec2 uv) { return luma(textureLod(src, uv, 0.0).rgb); }
float luma_off(vec2 uv, ivec2 o) { return luma_at(uv + vec2(o) * pc.texel); }

void main() {
    const vec2 uv = gl_FragCoord.xy * pc.texel;  // the pixel's centre
    const vec4 centre = textureLod(src, uv, 0.0);
    const float m = luma(centre.rgb);
    const float n = luma_off(uv, ivec2(0, -1)), s = luma_off(uv, ivec2(0, 1));
    const float w = luma_off(uv, ivec2(-1, 0)), e = luma_off(uv, ivec2(1, 0));
    const float lo = min(m, min(min(n, s), min(w, e))), hi = max(m, max(max(n, s), max(w, e)));
    const float range = hi - lo;
    if (range < max(kEdgeThresholdMin, hi * kEdgeThreshold)) {
        colour = centre;
        return;
    }
    const float nw = luma_off(uv, ivec2(-1, -1)), ne = luma_off(uv, ivec2(1, -1));
    const float sw = luma_off(uv, ivec2(-1, 1)), se = luma_off(uv, ivec2(1, 1));

    // Sub-pixel: how far the pixel stands out from its neighbourhood's average.
    const float average = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;
    float sub = smoothstep(0.0, 1.0, clamp(abs(average - m) / range, 0.0, 1.0));
    sub = sub * sub * kSubpixel;

    // The edge's direction: horizontal (it runs along x) when luma changes more down the columns.
    const float horizontal = abs(nw - 2.0 * w + sw) + 2.0 * abs(n - 2.0 * m + s) + abs(ne - 2.0 * e + se);
    const float vertical = abs(nw - 2.0 * n + ne) + 2.0 * abs(w - 2.0 * m + e) + abs(sw - 2.0 * s + se);
    const bool along_x = horizontal >= vertical;
    const float l1 = along_x ? n : w, l2 = along_x ? s : e;  // the two sides across it
    const float g1 = abs(l1 - m), g2 = abs(l2 - m);
    const bool side1 = g1 >= g2;
    const float gradient = 0.25 * max(g1, g2);
    float across = along_x ? pc.texel.y : pc.texel.x;
    float edge_luma;
    if (side1) {
        across = -across;
        edge_luma = 0.5 * (l1 + m);
    } else {
        edge_luma = 0.5 * (l2 + m);
    }

    // Both ends of the edge, from half a pixel towards that side.
    const vec2 along = along_x ? vec2(pc.texel.x, 0.0) : vec2(0.0, pc.texel.y);
    vec2 start = uv;
    if (along_x) start.y += 0.5 * across; else start.x += 0.5 * across;
    vec2 p1 = start - along, p2 = start + along;
    float d1 = luma_at(p1) - edge_luma, d2 = luma_at(p2) - edge_luma;
    bool end1 = abs(d1) >= gradient, end2 = abs(d2) >= gradient;
    for (int i = 1; i < kSteps && !(end1 && end2); ++i) {
        if (!end1) {
            p1 -= along * kStep[i];
            d1 = luma_at(p1) - edge_luma;
            end1 = abs(d1) >= gradient;
        }
        if (!end2) {
            p2 += along * kStep[i];
            d2 = luma_at(p2) - edge_luma;
            end2 = abs(d2) >= gradient;
        }
    }
    const float dist1 = along_x ? uv.x - p1.x : uv.y - p1.y, dist2 = along_x ? p2.x - uv.x : p2.y - uv.y;
    const bool nearer1 = dist1 < dist2;
    const float offset = 0.5 - min(dist1, dist2) / (dist1 + dist2);
    // Only where the nearer end's luma variation agrees with the centre's (else the pixel is on the edge's far side).
    const bool darker = m < edge_luma;
    const bool agrees = ((nearer1 ? d1 : d2) < 0.0) != darker;
    const float shift = max(agrees ? offset : 0.0, sub);
    vec2 at = uv;
    if (along_x) at.y += shift * across; else at.x += shift * across;
    colour = vec4(textureLod(src, at, 0.0).rgb, centre.a);
}
