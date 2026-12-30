#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 2) uniform sampler2D cloud;

// The colour is already multiplied, and alpha is how much of the scene is left.
void main() {
    color = textureLod(cloud, min(uv * mat_ambient.xy, mat_ambient.zw), 0.);
    if (color.a >= 1.) discard;
}
