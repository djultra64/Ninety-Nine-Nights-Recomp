#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// FakeLiquid.fx over the scene before the effects.
layout(location = 0) centroid in vec3 world;
layout(location = 1) centroid in vec3 outward;
layout(location = 2) centroid in vec2 st;
layout(location = 3) centroid in vec2 through;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 4) uniform sampler2D settled;
layout(set = 1, binding = 0) uniform sampler3D noise;

void main() {
    // The normal stays as interpolated, which softens the sheet where it folds.
    vec3 N = outward, V = normalize(frame.eye_time.xyz - world), sun = frame.sun.xyz;
    float wave = textureLod(noise, vec3(5. * through, .1), 0.).a;
    vec2 screen = through + .005 * vec2(cos(2. * wave), sin(5. * wave));
    float sparkle = textureLod(noise, vec3(st * vec2(20., 30.), .1), 0.).a;
    float facing = dot(V, N);
    vec3 light = vec3(.52, .57, .55) * facing * facing + vec3(.3, .35, .33) * frame.direct.rgb * max(dot(N, sun), 1.);
    vec3 shine = vec3(.9, 1., 1.) * frame.direct.rgb * pow(max(dot(N, normalize(V + sun)), 0.), 8.);
    color.rgb = clamp(1. - abs(N.y), .2, .8) * textureLod(settled, screen, 0.).rgb + .7 * light + 3. * sparkle * shine;
    color.a = .8 * mat_ambient.y;
    color = clamp(color, 0., 1.);
}
