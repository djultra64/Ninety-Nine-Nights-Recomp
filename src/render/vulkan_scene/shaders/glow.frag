#version 450

// Bloom source. The first pass averages the scene to 180 rows and marks the
// highlights in alpha. The next two blur all four channels, one axis each.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D image;
// Matches GlowPush in renderer.cpp.
layout(push_constant) uniform Glow {
    vec2 stride;      // Size of an output pixel when averaging, between taps when blurring.
    float threshold, slope;
    uint taps;        // Per axis of the average. Zero for a blur.
};

void main() {
    if (taps == 0u) {
        const float weights[7] = float[](.05, .1, .2, .3, .2, .1, .05);
        color = vec4(0.);
        for (int i = 0; i < 7; ++i) color += weights[i] * textureLod(image, uv + float(i - 3) * stride, 0.);
        return;
    }
    // Every tap falls between texels and filters four, so no small highlight is
    // missed at high resolutions, where it would flicker.
    vec3 sum = vec3(0.);
    for (uint y = 0u; y < taps; ++y)
        for (uint x = 0u; x < taps; ++x)
            sum += textureLod(image, uv + ((vec2(x, y) + .5) / float(taps) - .5) * stride, 0.).rgb;
    vec3 rgb = sum / float(taps * taps);
    float bright = clamp((dot(rgb, vec3(.3, .59, .11)) - threshold) * slope, 0., 1.);
    color = vec4(rgb, bright * bright * (3. - 2. * bright));
}
