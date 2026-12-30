#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// fx_cloud.fx: a square over every vertex of ORBSPARKCLOUD, which arrives here once per
// instance. The pass block is ExtraPush, with the size and the opacity of the points.
layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 tile;  // One of the 2x2 puffs of each slice.
layout(location = 5) in uvec4 joints;
layout(location = 6) in vec4 weights;

layout(location = 0) out vec3 coord;

void main() {
    vec2 corner = vec2[](vec2(0, 0), vec2(1, 1), vec2(1, 0), vec2(0, 0), vec2(0, 1), vec2(1, 1))[gl_VertexIndex];
    uvec4 j = joints + placed_flags + 2u;  // The palette follows the two roots.
    mat4 model = frame.bones[placed_flags] *
        (weights.x * frame.bones[j.x] + weights.y * frame.bones[j.y] +
         weights.z * frame.bones[j.z] + weights.w * frame.bones[j.w]);
    vec3 N = mat3(model) * normal;
    float size = length(N);
    // The slices go from the shade to the light.
    coord = vec3(tile + .5 * corner, size > 1e-6 ? max(dot(N / size, frame.sun.xyz), 0.) : 0.);
    vec4 clip = frame.camera * (model * vec4(position, 1.));
    // Pixels of a 720 line image, up to the largest point of the console.
    float side = min(mat_ambient.x / max(clip.w, 1e-4), 255.) / 720.;
    mat3 lens = transpose(mat3(frame.camera));
    gl_Position = clip + vec4((corner * 2. - 1.) * vec2(length(lens[0]) / length(lens[1]), 1.) * (side * clip.w), 0., 0.);
}
