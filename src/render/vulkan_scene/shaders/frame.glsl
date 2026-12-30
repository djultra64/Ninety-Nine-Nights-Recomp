// Common frame snapshot and material IDs. See scene.h.
const uint TERRAIN = 0u, PROP = 1u, ACTOR = 2u, SKY = 3u, GRASS = 4u, TRAIL = 5u;
const uint WATER = 6u, LAVA = 7u, WATERGLASS = 8u, RYVIUS = 9u, PARTICLE = 10u, EFFECT = 11u;
const uint RAIN = 12u, SNOW = 13u, AREA_FOG = 14u, ORB = 15u;

layout(push_constant) uniform Pass {
    uint kind, placed_flags;  // Bit 0: blend, history (particles) or base LOD (effect mesh). Bit 1: normal map or repeat history.
                              // Effect meshes use all of mission::mesh_sampling.
    float material_opacity, specular_power;
    vec4 mat_ambient, mat_diffuse, mat_specular;
    vec4 mat_params;  // Light map scale XZ, effect strength, fog distance scale.
};
layout(set = 0, binding = 0, std430) readonly buffer Frame {
    mat4 camera;
    mat4 light;
    vec4 eye_time;
    vec4 right;
    vec4 up;
    vec4 sun;      // Direction towards the sun.
    vec4 direct;   // rgb: colour of the map's sun.
    vec4 ambient;  // rgb: ambient colour of the map.
    vec4 fog;
    vec4 fog_depth;  // Far, reciprocal range, alternate sky, reflection plane height.
    vec4 specular;   // RGB from the level or live light, W marks a known value.
    uvec4 lighting;
    uvec4 particles;
    uvec4 meta;
    mat4 bones[];
} frame;

#ifdef PARTICLE_FRAGMENT
layout(set = 0, binding = 3) uniform sampler2D previous_world[2];

vec4 particle_color(vec4 texel, vec4 paint, vec2 screen) {
    if ((placed_flags & 1u) == 0u) return texel * paint;
    // The displacement is in normalized screen coordinates. The history
    // binding forces alpha to one, even on surfaces with accumulated alpha.
    vec2 uv = screen + texel.rg - vec2(.5);
    vec3 background = (placed_flags & 2u) != 0u ?
        textureLod(previous_world[1], uv, 0.).rgb : textureLod(previous_world[0], uv, 0.).rgb;
    return clamp(vec4(background * paint.rgb + (texel.b - 1.), texel.a * paint.a), 0., 1.);
}
#endif
