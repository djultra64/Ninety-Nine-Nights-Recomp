#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "flare.glsl"

layout(location = 0) out vec2 uv;
layout(location = 1) flat out vec4 paint;
layout(location = 2) flat out uint piece;  // 0 disc, 1 streaks, then 1 + the texture.

void main() {
    Flare f = flare();
    uv = vec2[](vec2(0, 0), vec2(1, 1), vec2(1, 0), vec2(0, 0), vec2(0, 1), vec2(1, 1))[gl_VertexIndex];
    vec2 centre = f.sun;
    float size = f.disc;
    paint = vec4(f.disc_colour, 1.);
    piece = gl_InstanceIndex;
    if (gl_InstanceIndex > 0) {
        // The game counts the pixels of the disc that pass and waits for the answer.
        // Here a grid of the finished depth gives the same fraction in the same image.
        float visible = 0.;
        for (int i = 0; i < 256; ++i) {
            vec2 at = (vec2(i & 15, i >> 4) + .5) / 16.;
            if (textureLod(maps[0], at, 0.).a >= 1. / 255.) visible += open_at(f, at) / 256.;
        }
        if (gl_InstanceIndex == 1) {
            size = visible > 0. ? f.cosine : 0.;
        } else {
            uint i = 2u * (uint(gl_InstanceIndex) - 2u);
            mat4 m = frame.bones[placed_flags + 1u + i / 4u];
            vec4 place = m[i % 4u];
            float strength = f.ratio * visible - f.glare;
            centre = place.xy;
            size = visible > 0. && strength >= 1. / 255. ? place.z : 0.;
            piece = 1u + uint(place.w);
            paint = vec4(m[i % 4u + 1u].rgb, strength);
        }
    }
    vec2 at = centre + vec2(uv.x - .5, .5 - uv.y) * size;
    gl_Position = vec4(at.x, -at.y * f.aspect, 0., 1.);
}
