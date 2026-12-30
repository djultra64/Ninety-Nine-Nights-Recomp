#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// Quads of extra_draws.h, without vertex buffers. The pass block of frame.glsl is
// ExtraPush here: shape, first record and four vectors of values.
const uint MARK = 0u, RIBBON = 1u, SPRITE = 2u, SHAFT = 3u, STONES = 4u, BLADE = 5u, RIPPLE = 6u;

layout(location = 0) centroid out vec3 coord;
layout(location = 1) centroid out vec4 paint;
layout(location = 2) flat out uint slot;  // Texture and blend of a shaft.

vec4 record(uint i) { return frame.bones[placed_flags + i / 4u][i % 4u]; }

// The way that a quad of this width turns towards the eye. Nothing if it cannot.
vec3 aside(vec3 v) {
    float size = length(v);
    return size > 1e-6 ? v / size : vec3(0.);
}

float random(inout uint state) {
    state = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return float((word >> 22u) ^ word) * (1. / 4294967296.);
}

void main() {
    vec2 corner = vec2[](vec2(0, 0), vec2(1, 1), vec2(1, 0), vec2(0, 0), vec2(0, 1), vec2(1, 1))[gl_VertexIndex];
    vec3 eye = frame.eye_time.xyz, world;
    coord = vec3(corner, 0.);
    paint = vec4(1.);
    slot = 0u;
    if (kind == MARK) {
        // One cell of the terrain, split by the same diagonal.
        mat4 cell = frame.bones[placed_flags + gl_InstanceIndex];
        world.xz = cell[0].xy + corner * cell[0].z;
        world.y = cell[1][int(corner.x) + 2 * int(corner.y)] + 2.;
        coord.xy = (world.xz - cell[2].xy) * cell[0].w + .5;
        paint.rgb = cell[3].rgb;
    } else if (kind == RIBBON) {
        float width = mat_ambient.x, life = mat_ambient.y, rate = mat_ambient.z;
        // Corner X runs along the strip, from one section to the next.
        uint section = 2u * (gl_InstanceIndex + uint(corner.x));
        vec4 at = record(section);
        world = at.xyz + aside(cross(eye - at.xyz, record(section + 1u).xyz)) * ((corner.y - .5) * width);
        coord = vec3(clamp(at.w, 0., life) * rate, corner.y, mat_diffuse.x);
        paint.a = mat_ambient.w;
        if (mat_diffuse.y == 0.) paint *= at.w >= 0. && at.w <= life ? 1. : 0.;
    } else if (kind == BLADE || kind == RIPPLE) {
        // Two sections hold the base and the tip, and three bands join them. The game
        // adds the texture alone, scaled by the opacity of the swing.
        uint section = 2u * (gl_InstanceIndex / 3u + uint(corner.x));
        vec4 base = record(section);
        coord.xy = vec2(base.w, (float(gl_InstanceIndex % 3) + corner.y) / 3.);
        world = mix(base.xyz, record(section + 1u).xyz, coord.y);
        paint = vec4(mat_ambient.w);
        if (kind == RIPPLE) coord.x = coord.x * mat_ambient.x + mat_ambient.y;
    } else if (kind == SPRITE) {
        vec3 centre = record(gl_InstanceIndex).xyz;
        vec2 side = (corner * 2. - 1.) * mat_ambient.x;
        world = centre + frame.right.xyz * side.x - frame.up.xyz * side.y;
        coord.z = cos(centre.x);  // The game spreads the slices by position, in radians.
        paint.a = mat_ambient.y;
    } else if (kind == SHAFT) {
        vec4 from = record(2u * gl_InstanceIndex), along = record(2u * gl_InstanceIndex + 1u);
        vec3 direction = aside(along.xyz), toward = eye - from.xyz;
        vec3 side = aside(cross(direction, toward - direction * dot(toward, direction)));
        world = from.xyz + along.xyz * corner.x + side * (from.w * (corner.y * 2. - 1.));
        coord.xy = vec2(1. - corner.y, corner.x);
        slot = uint(along.w);
    } else {
        // Two grids of points, scattered once. The game does not publish its draw,
        // so any that stays the same between images will do.
        int count = int(mat_ambient.w);
        ivec2 cell = ivec2(gl_InstanceIndex / count, gl_InstanceIndex % count);
        uint state = placed_flags * 65537u + gl_InstanceIndex;
        random(state);
        float spacing = mat_params.x / (float(count) * .5);
        world.xz = mat_ambient.xz + vec2(count / 2 - cell) * spacing;
        vec2 jitter = floor(mat_specular.xy / 10.);
        world.y = mat_ambient.y + 10. * floor(mix(jitter.x, jitter.y + 1., random(state))) + mat_params.y;
        coord.z = (1. + floor(random(state) * 16.)) * .0625 - .032;
        float size = 5. * mix(mat_specular.z, mat_specular.w, random(state));
        size /= clamp(distance(eye, world) * .01, 1., 20.);
        vec4 clip = mix(frame.camera * vec4(world, 1.), frame.camera * vec4(mat_diffuse.xyz, 1.), mat_diffuse.w);
        // The side is in pixels of a 720 line image. The two rows give the aspect.
        mat3 lens = transpose(mat3(frame.camera));
        vec2 side = vec2(length(lens[0]) / length(lens[1]), 1.) * (size / 720.);
        gl_Position = clip + vec4((corner * 2. - 1.) * side * clip.w, 0., 0.);
        return;
    }
    gl_Position = frame.camera * vec4(world, 1.);
}
