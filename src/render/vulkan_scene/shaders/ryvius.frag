#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

layout(location = 0) centroid in vec2 through;
layout(location = 1) centroid in vec3 towardEye;
layout(location = 2) centroid in vec3 outward;
layout(location = 3) centroid in vec3 coreCoord;
layout(location = 4) centroid in vec2 lightCoord;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform samplerCube environment;
layout(set = 1, binding = 1) uniform sampler2D backdrop;
layout(set = 1, binding = 2) uniform sampler3D core;
layout(set = 1, binding = 3) uniform sampler3D light;

void main() {
    vec3 V = normalize(towardEye);
    vec3 N = normalize(outward);
    vec3 sceneColor = textureLod(backdrop, through, 0.).rgb;
    vec3 cubeColor = texture(environment, refract(V, N, .95)).rgb;
    vec3 glassColor = .5 * mix(cubeColor, sceneColor, 1.2 * abs(dot(N, V)));

    vec4 nucleus = texture(core, coreCoord);
    // Both light contributions sample the same coordinates with the same state.
    vec4 glow = texture(light, vec3(lightCoord, fract(.6 * frame.eye_time.w)));

    vec3 rgb = glassColor + .4 * nucleus.rgb * nucleus.a + .8 * glow.rgb * glow.a;
    float alpha = .5 + .4 * nucleus.a + .8 * glow.a;
    color = vec4(rgb, alpha);
}
