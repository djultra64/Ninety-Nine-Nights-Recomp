#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"

// The sheets of extra_draws.h. Each instance is a cell between four points.
layout(location = 0) centroid out vec3 world;
layout(location = 1) centroid out vec3 outward;
layout(location = 2) centroid out vec2 st;
layout(location = 3) centroid out vec2 through;

vec3 point(ivec2 at) {  // Row and column.
    uint i = uint(at.x * int(mat_ambient.x) + at.y);
    return frame.bones[placed_flags + i / 4u][i % 4u].xyz;
}

vec3 facet(vec3 a, vec3 b, vec3 c) {
    vec3 n = cross(b - a, c - a);
    float size = length(n);
    return size > 0. ? n / size : n;
}

vec3 first(ivec2 cell) { return facet(point(cell), point(cell + ivec2(1, 0)), point(cell + ivec2(0, 1))); }
vec3 second(ivec2 cell) {
    return facet(point(cell + ivec2(0, 1)), point(cell + ivec2(1, 0)), point(cell + ivec2(1, 1)));
}

void main() {
    int side = int(mat_ambient.x), cells = side - 1;
    ivec2 cell = ivec2(gl_InstanceIndex / cells, gl_InstanceIndex % cells);
    ivec2 at = cell + ivec2[](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(0, 1), ivec2(1, 0), ivec2(1, 1))[gl_VertexIndex];
    // 8221BEB0 goes over the triangles in order, and halves what each point has so far.
    vec3 n = vec3(0.);
    bvec2 low = greaterThan(at, ivec2(0)), high = lessThan(at, ivec2(cells));
    if (low.x && low.y) n = (n + second(at - 1)) * .5;
    if (low.x && high.y) {
        n = (n + first(at - ivec2(1, 0))) * .5;
        n = (n + second(at - ivec2(1, 0))) * .5;
    }
    if (high.x && low.y) {
        n = (n + first(at - ivec2(0, 1))) * .5;
        n = (n + second(at - ivec2(0, 1))) * .5;
    }
    if (high.x && high.y) n = (n + first(at)) * .5;
    outward = n;
    world = point(at);
    st = vec2(at.yx) / float(side);
    gl_Position = frame.camera * vec4(world, 1.);
    float divisor = gl_Position.w < 0. ? min(gl_Position.w, -1e-4) : max(gl_Position.w, 1e-4);
    through = .5 + .5 * gl_Position.xy / divisor;
}
