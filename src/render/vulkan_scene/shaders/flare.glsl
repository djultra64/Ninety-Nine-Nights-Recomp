// Lens flare over the resolved scene. The records are those of ExtraDraws::flare().
// Positions are in halves of the screen width, with Y upwards.
layout(set = 1, binding = 0) uniform sampler2DMS depth;
layout(set = 1, binding = 1) uniform sampler2D maps[5];  // SUN and FLARE1 to FLARE4.

struct Flare {
    vec2 sun;
    float aspect, ratio, glare, cosine;  // Of the angle to the sun, squared.
    vec3 disc_colour;
    float disc;
};

Flare flare() {
    mat4 m = frame.bones[placed_flags];
    return Flare(m[0].xy, m[0].z, m[0].w, m[1].x, m[1].y, m[2].rgb, m[2].w);
}

// Whether the background shows at a point of the disc. Outside of the image it does not.
float open_at(Flare f, vec2 uv) {
    vec2 at = f.sun + vec2(uv.x - .5, .5 - uv.y) * f.disc;
    ivec2 size = textureSize(depth);
    ivec2 texel = ivec2(floor((vec2(at.x, -at.y * f.aspect) * .5 + .5) * vec2(size)));
    if (any(lessThan(texel, ivec2(0))) || any(greaterThanEqual(texel, size))) return 0.;
    return texelFetch(depth, texel, 0).r >= 1. ? 1. : 0.;
}
