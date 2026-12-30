#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D scene;  // Native, resolved.
layout(set = 0, binding = 1) uniform sampler2D hud;    // rgb premultiplied, a = world let through.
layout(std430, set = 0, binding = 2) readonly buffer Ramp { uint ramp[256]; };
layout(push_constant) uniform Inputs {
    uint has_hud;
    uint has_ramp;
    uint cinematic;
};

// The display looks up each channel on its own, with the 8 bit value the game would have stored.
// An entry holds 10 bits per channel: blue lowest, then green, then red.
vec3 through_ramp(vec3 value) {
    uvec3 index = uvec3(value * 255.0 + 0.5);
    uvec3 entry = uvec3(ramp[index.r] >> 20, ramp[index.g] >> 10, ramp[index.b]);
    return vec3(entry & 1023u) / 1023.0;
}

void main() {
    vec3 rgb = texture(scene, uv).rgb;
    if (has_hud != 0u) {
        vec4 layer = texture(hud, uv);
        // The original UI can rasterize the top/left of a black band half
        // a logical pixel inwards. Only extend a uniform black overlay into
        // uncovered edge samples. Never shift scene UVs or coloured HUD art.
        if (cinematic != 0u) {
            ivec2 size = textureSize(hud, 0);
            vec2 p = uv * vec2(size);
            ivec2 inset = (size / ivec2(1280, 720) + 1) / 2;
            ivec2 at = ivec2(p);
            ivec2 inner = max(at, inset);
            if (any(notEqual(inner, at)) && all(equal(layer.rgb, vec3(0.)))) {
                vec4 fill = texelFetch(hud, inner, 0);
                ivec2 stepIn = ivec2(lessThan(at, inset));
                if (fill.a < layer.a && all(equal(fill.rgb, vec3(0.))) &&
                    all(equal(fill, texelFetch(hud, inner + stepIn, 0)))) layer = fill;
            }
        }
        rgb = layer.rgb + layer.a * rgb;
    }
    rgb = clamp(rgb, 0.0, 1.0);
    if (has_ramp != 0u) rgb = through_ramp(rgb);
    color = vec4(rgb, 1.0);
}
