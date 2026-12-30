#version 450

layout(location = 0) centroid in vec2 through;
layout(location = 1) centroid in vec3 towardEye;
layout(location = 2) centroid in vec3 outward;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform samplerCube environment;
layout(set = 1, binding = 1) uniform sampler2D backdrop;

void main() {
    vec3 V = normalize(towardEye);
    vec3 N = normalize(outward);
    vec3 background = textureLod(backdrop, through, 0.).rgb;
    vec3 edge = 1.3 * texture(environment, refract(V, N, .95)).rgb;
    // Blend the refracted world into a brighter rim. The result already
    // contains the background, so no additional source-alpha blend is needed.
    color = vec4(mix(edge, background, min(abs(dot(V, N)), 1.)), 1.);
}
