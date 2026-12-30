#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// VolumeTexMeshDistortion.fx and VolumeTexMeshDistortion2.fx, which only differ in
// how much they take of the volume, the cube, the scene behind and the light.
layout(location = 0) centroid in vec2 through;
layout(location = 1) centroid in vec3 towardEye;
layout(location = 2) centroid in vec3 outward;
layout(location = 3) centroid in vec2 st;
layout(location = 4) flat in float fade;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform samplerCube environment;
layout(set = 1, binding = 1) uniform sampler2D backdrop;
layout(set = 1, binding = 2) uniform sampler3D swirl;

void main() {
    vec3 V = normalize(towardEye);
    vec3 N = normalize(outward);
    float light = .3 * max(dot(N, frame.sun.xyz), 0.) + pow(max(dot(reflect(-V, N), frame.sun.xyz), 0.), 8.);
    vec4 scene = vec4(textureLod(backdrop, through + .2 * N.xy, 0.).rgb, 1.);
    color = mat_ambient.x * texture(swirl, vec3(st, fract(.01 * frame.eye_time.w))) +
            mat_ambient.y * texture(environment, N) + mat_ambient.z * scene + mat_ambient.w * vec4(light);
    color = clamp(color, 0., 1.);
    color.a *= fade;
}
