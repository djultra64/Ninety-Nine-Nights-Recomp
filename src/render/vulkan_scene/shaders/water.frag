#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// MeshDistortionLight2.fx over the scene before the effects.
layout(location = 0) centroid in vec3 world;
layout(location = 1) centroid in vec3 outward;
layout(location = 2) centroid in vec2 st;
layout(location = 3) centroid in vec2 through;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 4) uniform sampler2D settled;
layout(set = 1, binding = 0) uniform sampler2D maps[7];

void main() {
    float size = length(outward);
    vec3 N = size > 1e-6 ? outward / size : vec3(0.), V = normalize(frame.eye_time.xyz - world);
    float light = max(dot(N, frame.sun.xyz), 0.) + pow(max(dot(reflect(-V, N), frame.sun.xyz), 0.), 30.);
    color.rgb = .1 * textureLod(maps[0], st, 0.).rgb + .9 * textureLod(settled, through + .2 * N.xy, 0.).rgb +
                vec3(.18 * light);
    color.a = mat_ambient.y;
    color = clamp(color, 0., 1.);
}
