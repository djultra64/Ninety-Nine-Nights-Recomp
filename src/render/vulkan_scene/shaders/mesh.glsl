layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 uv;
layout(location = 3) in uint diffuse;
layout(location = 4) in uint emissive;
layout(location = 5) in uvec4 joints;
layout(location = 6) in vec4 weights;
layout(location = 7) in mat4 instance;

mat4 placement() {
    if (kind != ACTOR && kind != WATERGLASS && kind != RYVIUS && kind != ORB) return instance;
    mat4 model = instance;
    uint base = uint(model[0].w);
    uint unitRoot = uint(model[1].w);
    if (unitRoot != 0u && frame.meta.x != 0u) {
        // All pieces belonging to one unit share a root and joint palette.
        // Absent units collapse to an empty primitive, including their shadows.
        model = frame.bones[unitRoot];
        if (model[3].w == 0.) return mat4(0.);
        if (model[0].w > 0.) base = unitRoot + 1u;
    }
    uvec4 j = joints + base;
    model[0].w = 0.;
    model[1].w = 0.;
    mat4 skin = weights.x * frame.bones[j.x] + weights.y * frame.bones[j.y]
              + weights.z * frame.bones[j.z] + weights.w * frame.bones[j.w];
    return model * skin;
}
