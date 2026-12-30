#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// djultra64. The water surfaces of the maps, following the formula observed in
// the game's ocean effect. Blend with source alpha, test depth, do not write it.
//
// Not proven by that effect alone:
//  - The sky colour is the effect's default. The engine binds no such name.
//  - The view vector is in view space while the normal is in world space. The
//    engine names "worldview" apart from "world", so this takes it at its word.
//  - What the reflection target holds, alpha included, is ours until compared.

layout(location = 0) centroid in vec2 st;
layout(location = 1) in vec3 world;
layout(location = 4) in vec3 glow;  // From scene.vert: x noise power, y water speed.
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform sampler2D maps[7];     // 0: diffuse, 1: waves.
layout(set = 1, binding = 1) uniform sampler2D backdrop;    // The opaque world.
layout(set = 1, binding = 2) uniform sampler2D reflection;  // Same screen coordinates.

const vec3 sky_color = vec3(.7, .8, .9);
// The distortion grows without bound towards the near plane, where depth is
// zero. This limit is a porting choice: it only acts closer than about two
// near-plane distances, and caps the factor at eight.
const float min_depth = .5;

// One moving layer of the waves. Mirrored addressing repeats every two units,
// so the drift wraps there without a seam and stays small.
vec3 wave(float tiling, vec2 speed, float time) {
    return textureLod(maps[1], tiling * world.xz + mod(speed * time, 2.), 0.).rgb;
}

void main() {
    // Water only moves in Y, so world XZ is still the authored base plane.
    float time = frame.eye_time.w * glow.y;
    vec3 a = wave(.0001305, vec2(.0325, .023), time);
    vec3 b = wave(.0000315, vec2(.0185, .0325), time);
    vec3 c = wave(.000915, vec2(.023, .040), time);
    vec3 d = wave(.0001305, vec2(.023, .0185), time);
    // With samples in [0, 1], y stays at 14 or more: N cannot degenerate.
    vec3 N = normalize(.66 * (a + b + c).rbg + vec3(-1., 14., -1.));

    // Surface to eye, along the view's right, up and forward axes.
    vec3 away = frame.eye_time.xyz - world;
    vec3 E = away * inversesqrt(max(dot(away, away), 1e-8));
    vec3 forward = cross(frame.right.xyz, frame.up.xyz);
    vec3 V = vec3(dot(E, frame.right.xyz), dot(E, frame.up.xyz), dot(E, forward));
    // Equals the original's dot(reflect(V, N), N), clamped.
    float facing = clamp(-dot(V, N), 0., 1.);
    float edge = 1. - facing;
    float edge2 = edge * edge;
    float fresnel = .45 * edge2 * edge2 * edge;

    // The original divides by the cube of clip depth over w. Both samples use
    // the same coordinates, with no extra vertical flip.
    float depth = max(gl_FragCoord.z, min_depth);
    vec2 screen = gl_FragCoord.xy / vec2(textureSize(backdrop, 0));
    screen -= glow.x * N.xz / (depth * depth * depth);

    vec4 surface_color = texture(maps[0], st);
    vec3 body = .7 * textureLod(backdrop, screen, 0.).rgb + .3 * surface_color.rgb;
    vec4 mirrored = textureLod(reflection, screen, 0.);
    vec3 shine = mix(sky_color, mirrored.rgb, .7 + .3 * (1. - mirrored.a));
    // No sun, shadow or fog: the original effect has none.
    float gain = .577 * .5 * dot(a + d, vec3(1.));
    color = vec4(mix(body, .8 * shine, fresnel) * gain, surface_color.a);
}
