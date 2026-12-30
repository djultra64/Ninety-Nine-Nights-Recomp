#version 450

// Depth of field: up to six half-weight copies of the lit image, each one blurred
// further and behind its own depth plane.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D lit;
layout(set = 0, binding = 1) uniform sampler2DMS depth;
// Matches FocusPush in renderer.cpp.
layout(push_constant) uniform Focus {
    vec4 far_planes;   // Clip depths. Two when the plane is outside of the volume.
    vec2 near_planes;  // Minus one when outside.
};

const vec2 pixel = 1. / vec2(1280., 720.);  // Of the original, whatever the size here.

vec3 ring(float r) {
    vec2 side = vec2(r * pixel.x, 0.), up = r * pixel.y * vec2(.5, .7), down = up * vec2(1., -1.);
    vec3 sum = textureLod(lit, uv + side, 0.).rgb + textureLod(lit, uv - side, 0.).rgb
             + textureLod(lit, uv + up, 0.).rgb + textureLod(lit, uv - up, 0.).rgb
             + textureLod(lit, uv + down, 0.).rgb + textureLod(lit, uv - down, 0.).rgb;
    return .15 * sum;
}

void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec4 z = vec4(texelFetch(depth, at, 0).r, texelFetch(depth, at, 1).r,
                  texelFetch(depth, at, 2).r, texelFetch(depth, at, 3).r);
    vec3 centre = texelFetch(lit, at, 0).rgb;
    // The game blends every layer per sample and resolves at the end, so weigh the
    // layers per sample from the last to the first. `left` is what they still show.
    vec4 left = vec4(1.);
    vec3 rgb = vec3(0.);
    for (int i = 1; i >= 0; --i) {
        vec4 share = .5 * left * vec4(lessThanEqual(z, vec4(near_planes[i])));
        if (share == vec4(0.)) continue;
        rgb += dot(share, vec4(.25)) * ring(1.7 + 1.2 * float(i));
        left -= share;
    }
    for (int i = 3; i >= 0; --i) {
        vec4 share = .5 * left * vec4(greaterThanEqual(z, vec4(far_planes[i])));
        if (share == vec4(0.)) continue;
        rgb += dot(share, vec4(.25)) * ring(.7 * float(i + 1));
        left -= share;
    }
    // Keep the focal plane sharp at native resolution. The old unconditional
    // half-ring softened even an in-focus face at 4K. Each depth-selected
    // ring contributes 90% of its weight, the centre supplies the balance.
    rgb += (.1 + .9 * dot(left, vec4(.25))) * centre;
    color = vec4(rgb, 1.);
}
