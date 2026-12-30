#version 450

layout(location = 0) centroid in vec3 coord;
layout(location = 1) centroid in vec4 paint;
layout(location = 0) out vec4 color;

layout(set = 1, binding = 0) uniform sampler3D volume_map;

void main() {
    color = textureLod(volume_map, coord, 0.) * paint;
    if (color.a < 1. / 255.) discard;
}
