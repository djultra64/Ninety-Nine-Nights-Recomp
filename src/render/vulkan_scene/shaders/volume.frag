#version 450
#extension GL_GOOGLE_include_directive : require
#define PARTICLE_FRAGMENT
#include "frame.glsl"

layout(constant_id = 1) const bool scale_for_max = false;

layout(location = 0) centroid in vec2 st;
layout(location = 1) in vec3 world;
layout(location = 3) in vec3 tint;
layout(location = 4) in vec3 glow;
layout(location = 0) out vec4 color;

// Element 0 of the existing material binding. This pass samples one volume.
layout(set = 1, binding = 0) uniform sampler3D volume_map;

void main() {
    color = particle_color(texture(volume_map, vec3(st, glow.g)), vec4(tint, glow.r), world.xy);
    if (color.a < 1. / 255.) discard;
    if (scale_for_max) color *= color.a;
}
