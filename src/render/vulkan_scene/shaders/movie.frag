#version 450

// A decoded movie picture under the guest's UI. Original work: djultra64.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D luma;
layout(set = 0, binding = 1) uniform sampler2D cr;
layout(set = 0, binding = 2) uniform sampler2D cb;
layout(set = 0, binding = 3) uniform sampler2D hud;  // rgb premultiplied, a = movie let through.
layout(std430, set = 0, binding = 4) readonly buffer Ramp { uint ramp[256]; };
layout(push_constant) uniform Inputs {
    vec4 rect;                // Of the movie on the game's screen: left, top, right, bottom.
    vec4 red, green, blue;    // The game's colour matrix over (Y, cR, cB, 1).
    uint has_hud;
    uint has_ramp;
};

// As in compose.frag.
vec3 through_ramp(vec3 value) {
    uvec3 index = uvec3(value * 255.0 + 0.5);
    uvec3 entry = uvec3(ramp[index.r] >> 20, ramp[index.g] >> 10, ramp[index.b]);
    return vec3(entry & 1023u) / 1023.0;
}

void main() {
    vec2 at = (uv - rect.xy) / (rect.zw - rect.xy);
    vec3 rgb = vec3(0.0);
    if (all(greaterThanEqual(at, vec2(0.0))) && all(lessThanEqual(at, vec2(1.0)))) {
        vec4 sampled = vec4(textureLod(luma, at, 0.0).r, textureLod(cr, at, 0.0).r, textureLod(cb, at, 0.0).r, 1.0);
        rgb = clamp(vec3(dot(red, sampled), dot(green, sampled), dot(blue, sampled)), 0.0, 1.0);
    }
    if (has_hud != 0u) {
        vec4 layer = texture(hud, uv);
        rgb = layer.rgb + layer.a * rgb;
    }
    rgb = clamp(rgb, 0.0, 1.0);
    if (has_ramp != 0u) rgb = through_ramp(rgb);
    color = vec4(rgb, 1.0);
}
