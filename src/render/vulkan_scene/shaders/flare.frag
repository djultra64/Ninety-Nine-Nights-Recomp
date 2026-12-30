#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "flare.glsl"

layout(location = 0) in vec2 uv;
layout(location = 1) flat in vec4 paint;
layout(location = 2) flat in uint piece;
layout(location = 0) out vec4 color;  // Premultiplied. Only the disc covers what is behind it.

const float least = 1. / 255.;

void main() {
    if (piece == 0u) {
        ivec2 at = ivec2(gl_FragCoord.xy);
        float open = 0.;
        for (int i = 0; i < 4; ++i) open += texelFetch(depth, at, i).r >= 1. ? .25 : 0.;
        float a = textureLod(maps[0], uv, 0.).a;
        a = a < least ? 0. : a * open;
        color = vec4(paint.rgb * a, a);
        return;
    }
    if (piece > 1u) {
        float a = piece == 2u ? textureLod(maps[1], uv, 0.).a : piece == 3u ? textureLod(maps[2], uv, 0.).a :
                  piece == 4u ? textureLod(maps[3], uv, 0.).a : textureLod(maps[4], uv, 0.).a;
        a *= paint.a;
        color = vec4(a < least ? vec3(0.) : paint.rgb * a, 0.);
        return;
    }
    // Twenty copies of the visible disc, each one larger and fainter. The quad has the
    // size of the last one, so begin with the first that reaches this point.
    Flare f = flare();
    vec2 from = uv - .5;
    float reach = 2. * max(abs(from.x), abs(from.y)), sum = 0.;
    for (int i = max(0, int(ceil((reach - .1) / .045)) - 1); i < 20; ++i) {
        float strength = .06 * f.cosine * f.cosine * float(20 - i) / 20.;
        if (strength < least) break;
        vec2 at = from / (.1 + .045 * float(i + 1)) + .5;
        float a = strength * textureLod(maps[0], at, 0.).a;
        if (a >= least) sum += a * open_at(f, at);
    }
    color = vec4(paint.rgb * sum, 0.);
}
