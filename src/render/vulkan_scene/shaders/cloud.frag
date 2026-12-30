#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

layout(location = 0) in vec3 coord;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform sampler2DMS scene_depth;
layout(set = 1, binding = 1) uniform sampler3D puffs;
layout(constant_id = 0) const float scene_x = 1.;  // Pixels of the scene in one of this image.
layout(constant_id = 1) const float scene_y = 1.;

void main() {
    ivec2 pixel = min(ivec2(gl_FragCoord.xy * vec2(scene_x, scene_y)), textureSize(scene_depth) - 1);
    if (gl_FragCoord.z > texelFetch(scene_depth, pixel, 0).r) discard;
    color = textureLod(puffs, coord, 0.);
    color.a *= .5 * mat_ambient.y;
}
