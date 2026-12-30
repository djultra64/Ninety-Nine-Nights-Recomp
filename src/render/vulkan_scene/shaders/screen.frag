#version 450

// Passes over the resolved scene. All but the vignette blend the previous image
// of the scene over the current one, which leaves a trail that fades with time.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D previous;
layout(set = 0, binding = 1) uniform sampler2D noise;
// Matches ScreenPush in renderer.cpp.
layout(push_constant) uniform Effect {
    vec4 colour;   // Factor of the image that is read, and weight of one step.
    vec4 mask;
    vec2 shift;    // Added to uv. For the spiral, its centre in clip space, Y up.
    float scale;
    float steps;   // Elapsed since the previous image.
    float wobble;
    uint effect;   // Order of mission::ScreenPass.
};
const uint ZOOM = 0u, SPIRAL = 1u, VIGNETTE = 2u, ECHO_EDGE = 4u;

float vignette(vec2 at, float r2) {
    float y = abs(at.y) < 1e-4 ? (at.y < 0. ? -1e-4 : 1e-4) : at.y;
    float grain = textureLod(noise, vec2(at.x / y / mask.z + .2 * wobble, .1), 0.).r;
    float edge = 1. - mask.y;
    float s = clamp(.6 * wobble * r2 * (grain * mask.x + 1. - mask.x) - edge, 0., 1.);
    return min(1., mask.w * (.5 * s * s * (3. - 2. * s) + max(0., .6 * r2 - edge)));
}

vec3 spiral(vec2 at) {
    const float weights[7] = float[](.3, .2, .15, .1, .1, .1, .05);
    vec2 away = vec2(at.x - shift.x, shift.y - at.y);
    float reach = length(away);
    vec2 stride = reach < 1e-5 ? vec2(0.) :
        steps * min(abs(away), vec2(.14)) / 7. * away / reach;
    vec3 sum = vec3(0.);
    for (int i = 0; i < 7; ++i) sum += weights[i] * textureLod(previous, uv - float(i) * stride, 0.).rgb;
    return sum;
}

void main() {
    vec2 at = vec2(2. * uv.x - 1., 1. - 2. * uv.y);
    float r2 = dot(at, at);
    if (effect == VIGNETTE) {
        color = vec4(colour.rgb, colour.a * vignette(at, r2));
        return;
    }
    vec3 rgb = effect == SPIRAL ? spiral(at) :
        textureLod(previous, (uv - .5) * scale + .5 + shift, 0.).rgb;
    float weight = colour.a;
    if (effect == ZOOM) weight *= min(1., mask.w * max(0., .6 * r2 - (1. - mask.y)));
    if (effect == ECHO_EDGE) weight *= clamp(1.5 * sqrt(r2) - .3, 0., 1.);
    // The weight is that of one 25 ms step, whatever the refresh rate. pow(0, 0) is undefined.
    weight = weight <= 0. ? 0. : pow(min(weight, 1.), steps);
    color = vec4(rgb * colour.rgb, weight);
}
