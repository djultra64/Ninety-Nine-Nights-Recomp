#version 450

// Exposure and bloom of the mission, then the blur of the special mode.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D scene;
layout(set = 0, binding = 1) uniform sampler2D glow;
layout(set = 0, binding = 2) uniform sampler2D waves;
// Matches OutputPush in renderer.cpp.
layout(push_constant) uniform Output {
    vec4 exposure;      // Sum in rgb, scene gain in a.
    vec2 glow_gain;     // Whole glow and highlights only.
    vec2 centre;        // Clip space, Y up.
    float phase;
    uint blur;          // Zero, 8 for the red vignette or 9 for the white one.
};

vec3 exposed(vec3 rgb, vec2 at) {
    vec4 halo = textureLod(glow, at, 0.);
    return clamp((rgb + exposure.rgb) * exposure.a + halo.rgb * (glow_gain.y * halo.a + glow_gain.x), 0., 1.);
}

vec3 shown(vec2 at) { return exposed(textureLod(scene, at, 0.).rgb, at); }

float ease(float value) {
    value = clamp(value, 0., 1.);
    return value * value * (3. - 2. * value);
}

void main() {
    if (blur == 0u) {
        color = vec4(exposed(texelFetch(scene, ivec2(gl_FragCoord.xy), 0).rgb, uv), 1.);
        return;
    }
    vec2 at = vec2(2. * uv.x - 1., 1. - 2. * uv.y);
    vec2 away = vec2(at.x - centre.x, centre.y - at.y);
    float reach = length(away);
    vec2 stride = reach < 1e-5 ? vec2(0.) : min(abs(away), vec2(.05)) * .2 * away / reach;
    const float weights[5] = float[](.3, .25, .2, .15, .1);
    vec3 streak = vec3(0.);
    for (int i = 0; i < 5; ++i) streak += weights[i] * shown(uv - float(i) * stride);

    vec2 wave = .5 * (textureLod(waves, uv + vec2(-phase, phase), 0.).xy +
                      textureLod(waves, uv + vec2(phase, phase), 0.).xy) - .5;
    float r2 = dot(at, at);
    vec3 bent = shown(uv + .16 * ease((r2 + .1) / 1.3) * wave);
    vec3 rim = blur == 8u ? vec3(.4, .05, .05) : vec3(.5);
    color = vec4(.7 * streak + .3 * bent + rim * ease((r2 - .5) / 1.5), 1.);
}
