#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "mesh.glsl"

layout(location = 0) centroid out vec2 through;
layout(location = 1) centroid out vec3 towardEye;
layout(location = 2) centroid out vec3 outward;
layout(location = 3) centroid out vec2 st;
layout(location = 4) flat out float fade;

void main() {
    mat4 model = placement();
    vec4 world = model * vec4(position, 1.);
    gl_Position = frame.camera * world;
    float divisor = gl_Position.w < 0. ? min(gl_Position.w, -1e-4) : max(gl_Position.w, 1e-4);
    through = .5 + .5 * gl_Position.xy / divisor;
    towardEye = frame.eye_time.xyz - world.xyz;
    outward = mat3(model) * normal;
    st = uv;
    fade = instance[2].w > 0. ? instance[2].w : 1.;  // As in scene.vert.
}
