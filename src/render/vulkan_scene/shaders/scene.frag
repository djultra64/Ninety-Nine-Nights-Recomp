#version 450
#extension GL_GOOGLE_include_directive : require
#define PARTICLE_FRAGMENT
#include "frame.glsl"

layout(constant_id = 0) const bool mirror = false;
layout(constant_id = 1) const bool scale_for_max = false;

layout(location = 0) centroid in vec2 st;
layout(location = 1) in vec3 world;
layout(location = 2) in vec3 surface;
layout(location = 3) in vec3 tint;
layout(location = 4) in vec3 glow;
layout(location = 5) flat in uint features;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 1) uniform sampler2DShadow shadow;
layout(set = 0, binding = 2) uniform samplerCube environment_cube[2];
layout(set = 1, binding = 0) uniform sampler2D maps[7];
// See Finish in scene.h. 6 and 7 are the lava kinds.
const uint AMBIENT = 1u, SPECULAR = 3u, REFLECT = 5u;
const uint REFLECT_SPECULAR = 8u, BUMP_REFLECT = 9u;
const uint SPECULAR_MORPH = 11u, REFLECT_MORPH = 12u;
const uint SHELL = 1u, SOLID = 2u, VEILED = 4u;  // See shaded_vertices() in prepare.py.

float illumination() {
    vec3 light = (frame.light * vec4(world, 1)).xyz;
    vec2 coord = light.xy * .5 + .5;
    float edge = max(abs(light.x), abs(light.y));
    if (light.z < 0.0 || light.z > 1.0 || edge >= 1.0) return 1.0;
    float factor = texture(shadow, vec3(coord, light.z - .00005));
    return mix(factor, 1.0, smoothstep(.97, 1.0, edge));
}

vec3 hazed(vec3 rgb) {
    // In this projection clip W is the forward view-space distance.
    float z = 1. / gl_FragCoord.w;
    float visibility = clamp((frame.fog_depth.x * mat_params.w - z) * frame.fog_depth.y, 0., 1.);
    return mix(frame.fog.rgb, rgb, visibility);
}

// The part of the light that never depends on the baked map is .3.
vec3 baked(vec2 coord) {
    return .3 + .7 * texture(maps[6], coord).rgb;
}

vec3 detailNormal(vec3 N) {
    vec3 px = dFdx(world), py = dFdy(world);
    vec2 tx = dFdx(st), ty = dFdy(st);
    vec3 T = px * ty.y - py * tx.y;
    vec3 B = py * tx.x - px * ty.x;
    vec2 detail = texture(maps[2], st, frame.up.w).rg - .5;
    float turn = sign(tx.x * ty.y - tx.y * ty.x);
    T *= turn * inversesqrt(max(1e-20, dot(T, T)));
    B *= turn * inversesqrt(max(1e-20, dot(B, B)));
    return normalize(N + mat_diffuse.w * (T * detail.x + B * detail.y));  // W: bumppower.
}

vec4 land() {
    vec2 tiled = world.xz * .002;
    vec4 weights = texture(maps[5], st);
    vec4 tile = texture(maps[0], tiled, frame.up.w);
    tile = mix(tile, texture(maps[1], tiled, frame.up.w), weights.r);
    tile = mix(tile, texture(maps[2], tiled, frame.up.w), weights.g);
    tile = mix(tile, texture(maps[3], tiled, frame.up.w), weights.b);
    return mix(tile, texture(maps[4], tiled, frame.up.w), weights.a);
}

// The edge of each blade uses the last texel of its own atlas. The shared
// sampler repeats, and the heroes use different sizes and aspect ratios.
vec3 beam_color(sampler2D image, vec2 coord) {
    vec2 inset = .5 / vec2(textureSize(image, 0));
    return texture(image, clamp(coord, inset, 1.0 - inset)).rgb;
}

// Mirrored repeat, for an axis that then clamps to its edge.
vec2 folded(vec2 coord, uint axes) {
    return mix(coord, 1. - abs(1. - mod(coord, 2.)), bvec2((axes & 1u) != 0u, (axes & 2u) != 0u));
}

// Rigid effects inherit the sampler of the previous draw. Slots 0 to 3 hold
// the same image with U and V repeated or clamped. 4 and 5 add anisotropy.
vec4 mesh_texel(sampler2D image) {
    bool base = (placed_flags & 1u) != 0u, nearest = (placed_flags & 16u) != 0u;
    // The fold only flips the sign of a derivative, except across the seam.
    vec2 coord = folded(st, placed_flags >> 6);
    if (!base && !nearest && (placed_flags & 8u) == 0u)
        return textureGrad(image, coord, dFdx(st), dFdy(st));
    float level = base ? 0. : clamp(round(textureQueryLod(image, st).y), 0.,
                                    float(textureQueryLevels(image) - 1));
    vec2 size = vec2(textureSize(image, int(level)));
    return textureLod(image, nearest ? (floor(coord * size) + .5) / size : coord, level);
}

vec4 mesh_color() {
    uint edges = (placed_flags >> 1) & 3u;
    if ((placed_flags & 32u) != 0u) {
        if (edges == 0u) return mesh_texel(maps[4]);
        if (edges == 3u) return mesh_texel(maps[5]);
    }
    return edges == 0u ? mesh_texel(maps[0]) : edges == 1u ? mesh_texel(maps[1]) :
           edges == 2u ? mesh_texel(maps[2]) : mesh_texel(maps[3]);
}

void main() {
    // The borrowed device need not expose shaderClipDistance.
    if (mirror && world.y < frame.fog_depth.w) discard;
    if (kind == RAIN || kind == SNOW || kind == AREA_FOG) {
        // These BC3 images have a single level. The particle sampler repeats
        // both axes. Apply half-texel edge limits only to the clamped ones.
        uint edges = uint(specular_power);
        vec2 inset = .5 / vec2(textureSize(maps[0], 0));
        vec2 coord = folded(st, edges >> 2);
        coord = mix(coord, clamp(coord, inset, 1. - inset), bvec2((edges & 1u) != 0u, (edges & 2u) != 0u));
        color = textureLod(maps[0], coord, 0.) * mat_ambient;
        if (color.a < material_opacity) discard;
        return;
    }
    if (kind == PARTICLE || kind == EFFECT) {
        vec4 texel = kind == EFFECT ? mesh_color() : texture(maps[0], st);
        vec4 paint = vec4(tint, glow.r);
        color = kind == PARTICLE ? particle_color(texel, paint, world.xy) : texel * paint;
        if (kind == PARTICLE ? color.a < 1. / 255. : glow.g >= 0. && color.a < glow.g) discard;
        // Vulkan MAX ignores blend factors. Apply SRC_ALPHA to all four
        // channels only after testing the original alpha for coverage.
        if (scale_for_max && kind == PARTICLE) color *= color.a;
        return;
    }
    if (kind == TRAIL) {
        vec3 beam = features == 0u ? beam_color(maps[0], st) :
                    features == 1u ? beam_color(maps[1], st) :
                    features == 2u ? beam_color(maps[2], st) : beam_color(maps[3], st);
        // This pass uses the texture's color. Diffuse0 is unused for trails.
        color = vec4(beam, glow.r);
        return;
    }
    if (kind == SKY) {
        // Slot 2 holds the replacement sky in YW_IN. Older scenes repeat slot 0.
        color = frame.fog_depth.z > 0. ? texture(maps[2], st) : texture(maps[0], st);
        if (features != 0u) {
            // Two-layer sky: the second map is a cloud layer with its own opacity.
            vec4 cloud = texture(maps[1], glow.xy);
            color = vec4(mix(color.rgb, cloud.rgb, cloud.a), mix(color.a, 1., cloud.a));
        }
        return;
    }
    // Older lava scenes carry just the moving colour and mask.
    if (kind == LAVA && specular_power <= 0.) {
        vec3 flow = texture(maps[0], st).rgb;
        if (features != 0u) flow *= texture(maps[2], glow.xy).rgb;
        color = vec4(hazed(flow), 1.);
        return;
    }
    // The game culls the back faces of every material that is not two-sided. Some
    // cloth triangles are stored twice, with opposing normals and UVs.
    if ((kind == ACTOR || kind == PROP) && (features & SHELL) != 0u && !gl_FrontFacing) discard;
    uint finish = placed_flags >> 2;
    // Keep material detail at the extended viewing distance. Effect,
    // sky, alpha-tested grass and screen-space lookups keep their own LOD.
    float bias = kind == PROP || kind == ACTOR ? frame.up.w : 0.;
    vec4 sample_color = kind == TERRAIN ? land() : texture(maps[0], st, bias);
    vec3 base = sample_color.rgb;
    float coverage = 1.;
    if (kind != TERRAIN) {
        if (kind == GRASS) {
            // The game tests this alpha against 127. The slope only smooths the cut.
            float a = sample_color.a * glow.r;
            coverage = clamp((a - 127. / 255.) / max(fwidth(a), 1e-4) + .5, 0., 1.);
        } else if (kind == LAVA) {
            // The mask belongs to the sheet itself, not the flowing second layer.
            coverage = features != 0u ? texture(maps[2], tint.xy).a : sample_color.a * mat_ambient.a;
            coverage *= material_opacity;
        } else if ((placed_flags & 1u) != 0u) {
            coverage = sample_color.a * mat_ambient.a * material_opacity;
        } else {
            coverage = kind == ACTOR && glow.r > 0.
                     ? sample_color.a * glow.r : smoothstep(.19, .70, sample_color.a * mat_ambient.a);
        }
        if (kind == PROP) {
            // A layered blend first writes its texels of alpha one, with depth.
            // They hide the same texels of the two draws that follow.
            bool solid = sample_color.a * mat_ambient.a * material_opacity >= 1. - .5 / 255.;
            if ((features & SOLID) != 0u) coverage = solid ? 1. : 0.;
            else if (solid && (features & VEILED) != 0u) discard;
            if (glow.r > 0.) coverage *= glow.r;
        }
        if (coverage == 0. || (mirror && coverage < .5)) discard;
    }
    vec2 baked_uv = vec2(world.x * mat_params.x, 1. - world.z * mat_params.y);
    if (kind == GRASS) {
        // Billboard.fx has neither sun nor shadow.
        color = vec4(hazed(base * frame.ambient.rgb * baked(baked_uv)), mirror ? 1. : coverage);
        return;
    }
    vec3 N = surface * inversesqrt(max(1e-8, dot(surface, surface)));
    vec3 G = N;  // The reflections ignore the normal map.
    if ((placed_flags & 2u) != 0u) N = detailNormal(N);
    vec3 eye = frame.eye_time.xyz;
    if (mirror) eye.y = 2. * frame.fog_depth.w - eye.y;
    vec3 to_eye = eye - world;
    vec3 L = frame.sun.xyz;
    float diffuse = max(dot(N, L), 0.);
    vec3 V = to_eye * inversesqrt(max(1e-8, dot(to_eye, to_eye)));
    if (kind == LAVA) {
        vec3 d = mat_diffuse.rgb * frame.direct.rgb * diffuse + mat_ambient.rgb * frame.ambient.rgb;
        vec3 s = mat_specular.rgb * frame.specular.rgb * pow(clamp(dot(N, V), 0., 1.), specular_power);
        vec3 flow = base * d + texture(maps[1], glow.xy).rgb * s;
        color = vec4(hazed(flow * baked(baked_uv)), coverage);
        return;
    }
    vec3 H = L + V;
    H *= inversesqrt(max(1e-8, dot(H, H)));
    float highlight = clamp(dot(N, H), 0., 1.);
    if (kind == TERRAIN) {
        // Terrain.fx is the only one that reads the dynamic shadow map.
        float gloss = highlight * highlight * highlight;
        vec3 light = frame.ambient.rgb + .753 * frame.direct.rgb * diffuse +
                     frame.specular.rgb * (gloss * gloss * sample_color.a);
        float shade = mix(1., illumination(), clamp((5000. - 1. / gl_FragCoord.w) * .0005, 0., 1.));
        shade = .4 + .6 * shade;
        color = vec4(hazed((base * tint * light + glow) * (.3 + .7 * shade * texture(maps[6], st).rgb)), 1.);
        return;
    }
    // Neither morphed effect has local lights, and Specular_morph has no light map.
    bool mapped = finish != SPECULAR_MORPH;
    vec3 light = mat_ambient.rgb * frame.ambient.rgb;
    if (finish < SPECULAR_MORPH) light += 4. * tint;
    else finish = mapped ? REFLECT : SPECULAR;
    if (finish != AMBIENT) light += mat_diffuse.rgb * frame.direct.rgb * diffuse;
    vec3 rgb = base * light;
    if (finish >= SPECULAR) {
        vec4 gloss = texture(maps[1], st, bias);
        vec3 mask = gloss.rgb;
        if (finish == REFLECT || finish >= REFLECT_SPECULAR) {
            // The material names its cube. Some actors leave that name empty.
            vec3 R = reflect(-V, G), cube = vec3(0.);
            if (mat_specular.w < .5) cube = texture(environment_cube[0], R).rgb;
            else if (mat_specular.w < 1.5) cube = texture(environment_cube[1], R).rgb;
            cube *= mat_params.z;
            mask = finish == REFLECT || finish == BUMP_REFLECT ? mask * cube : mask + gloss.a * cube;
            // Only the two effects without a normal map repeat the sun's colour.
            if (finish == REFLECT || finish == REFLECT_SPECULAR) mask *= frame.direct.rgb;
        }
        rgb += mask * mat_specular.rgb * frame.specular.rgb * pow(highlight, specular_power);
    }
    if (mapped) rgb *= baked(baked_uv);
    color = vec4(hazed(rgb), mirror ? 1. : coverage);
}
