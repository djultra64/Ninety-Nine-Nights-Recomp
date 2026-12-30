#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "mesh.glsl"

layout(location = 0) centroid out vec2 through;
layout(location = 1) centroid out vec3 towardEye;
layout(location = 2) centroid out vec3 outward;
layout(location = 3) centroid out vec3 coreCoord;
layout(location = 4) centroid out vec2 lightCoord;

float ripple(vec3 p, float t) {
    vec3 fundamental = p * vec3(10., 6., 4.) + t * vec3(4.2, 7.2, 5.2);
    vec3 harmonic = vec3(p.x, p.x, p.z) * vec3(20., 12., 8.)
                  + t * vec3(8.4, 14.4, 10.4);
    return .03 * dot(sin(fundamental), vec3(1.)) + .01 * dot(sin(harmonic), vec3(1.));
}

void main() {
    mat4 model = placement();
    mat3 axes = mat3(model);
    vec3 center = model[3].xyz;
    vec3 radial = axes * position;
    float t = frame.eye_time.w;

    // Use the opposite point on the undeformed sphere for the screen lookup.
    vec4 back = frame.camera * vec4(center - radial, 1.);
    float divisor = back.w < 0. ? min(back.w, -1e-4) : max(back.w, 1e-4);
    through = .5 + .5 * back.xy / divisor;
    towardEye = frame.eye_time.xyz - center - radial;
    outward = axes * normalize(normal);

    // Project the sphere's orientation into the view plane without its scale.
    vec3 axisLengths = vec3(length(axes[0]), length(axes[1]), length(axes[2]));
    vec3 unitOffset = axes * (position / max(axisLengths, vec3(1e-6)));
    vec2 viewOffset = vec2(dot(frame.right.xyz, unitOffset), -dot(frame.up.xyz, unitOffset));
    coreCoord = vec3(.5 + .7 * viewOffset, .5 + .5 * sin(.012 * t));
    lightCoord = .5 + .5 * viewOffset;

    vec3 crest = axes * (normal * ripple(position, t));
    gl_Position = frame.camera * vec4(center + radial + crest, 1.);
}
