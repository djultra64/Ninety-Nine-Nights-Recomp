#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

const uint MARK = 0u, SHAFT = 3u, BLADE = 5u, RIPPLE = 6u;  // See extras.vert.

layout(location = 0) centroid in vec3 coord;
layout(location = 1) centroid in vec4 paint;
layout(location = 2) flat in uint slot;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 4) uniform sampler2D settled;  // The scene before the effects.
layout(set = 1, binding = 0) uniform sampler2D maps[7];

void main() {
    vec2 uv = coord.xy;
    if (kind == MARK && (any(lessThan(uv, vec2(0.))) || any(greaterThan(uv, vec2(1.))))) discard;
    if (kind == MARK || kind == SHAFT || kind == BLADE || kind == RIPPLE) {
        // The sampler repeats, and these stop at their edge.
        uint map = kind == SHAFT ? slot & 3u : 0u;
        vec2 edge = .5 / vec2(map == 0u ? textureSize(maps[0], 0) : map == 1u ? textureSize(maps[1], 0) :
                              map == 2u ? textureSize(maps[2], 0) : textureSize(maps[3], 0));
        uv = clamp(uv, edge, 1. - edge);
        color = map == 0u ? textureLod(maps[0], uv, 0.) : map == 1u ? textureLod(maps[1], uv, 0.) :
                map == 2u ? textureLod(maps[2], uv, 0.) : textureLod(maps[3], uv, 0.);
    } else {
        color = textureLod(maps[0], uv, 0.);
    }
    if (kind == BLADE) color.a = 1.;
    if (kind == RIPPLE) {
        // SimpleTrail.fx: a twentieth of the image at most, to each side.
        vec2 screen = gl_FragCoord.xy / vec2(textureSize(settled, 0));
        color = vec4(textureLod(settled, screen + .1 * (color.rg - .5), 0.).rgb, paint.a);
        if (color.a < 1. / 255.) discard;
        return;
    }
    color *= paint;
    if (color.a < 1. / 255.) discard;
    // One pipeline for the two blends of the shafts, over premultiplied colours.
    if (kind == SHAFT) color = vec4(color.rgb * color.a, slot >= 4u ? 0. : color.a);
}
