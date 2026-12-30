#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "mesh.glsl"

void main() {
    // The spare W of a placement can hold an opacity.
    gl_Position = frame.light * vec4((placement() * vec4(position, 1)).xyz, 1);
}
