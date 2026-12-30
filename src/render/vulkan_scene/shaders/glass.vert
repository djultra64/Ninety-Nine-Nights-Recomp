#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "mesh.glsl"

layout(location = 0) centroid out vec2 through;
layout(location = 1) centroid out vec3 towardEye;
layout(location = 2) centroid out vec3 outward;

// Ripple the silhouette in the unit sphere's own space. The second wave
// across Y takes its phase from X, so the pattern is not rotationally symmetric.
float ripple(vec3 p, float t) {
    vec3 phase = p * vec3(10., 6., 4.) + t * vec3(4.2, 7.2, 5.2);
    vec3 overtone = 2. * phase;
    overtone.y = 12. * p.x + 14.4 * t;
    return dot(sin(phase), vec3(.03)) + dot(sin(overtone), vec3(.01));
}

void main() {
    mat4 model = placement();
    vec3 center = model[3].xyz;
    mat3 axes = mat3(model);
    vec3 radial = axes * position;
    // Project the opposite point on the original surface for refraction.
    // The Vulkan projection already flips Y for the attachment.
    vec4 back = frame.camera * vec4(center - radial, 1.);
    float divisor = back.w < 0. ? min(back.w, -1e-4) : max(back.w, 1e-4);
    through = .5 + .5 * back.xy / divisor;
    towardEye = frame.eye_time.xyz - center - radial;
    outward = axes * normalize(normal);
    vec3 crest = axes * (normal * ripple(position, frame.eye_time.w));
    gl_Position = frame.camera * vec4(center + radial + crest, 1.);
}
