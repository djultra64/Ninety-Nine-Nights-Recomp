#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "mesh.glsl"

layout(constant_id = 0) const bool mirror = false;

layout(location = 0) centroid out vec2 st;
layout(location = 1) out vec3 world;
layout(location = 2) out vec3 surface;
layout(location = 3) out vec3 tint;
layout(location = 4) out vec3 glow;  // Sky and lava: xy is the UV of the second layer.
layout(location = 5) flat out uint features;

// UV offset of a scrolling layer. Speeds are UV units per second.
vec2 scroll(vec2 speed) {
    return fract(speed * frame.eye_time.w);
}

// Speed of the second layer of a sky or lava batch: two thousandths, each biased
// by 2048, packed in one exact float. See _animated() in environment.py.
vec2 second_speed(uint code) {
    return (vec2(code >> 12, code & 4095u) - 2048.0) / 1000.0;
}

// Actor and prop lights are evaluated at vertices. A source can be outside
// the first five entries in the world but first to reach this surface.
vec3 point_lighting(vec3 p, vec3 normal_world) {
    uint count = frame.lighting.y;
    if (count == 0u) return vec3(0.);
    vec3 N = normal_world * inversesqrt(max(dot(normal_world, normal_world), 1e-12));
    uint grid = frame.lighting.z;
    uint cell = 0u;
    if (grid != 0u) {
        vec4 span = frame.bones[grid - 1u][0];
        uvec2 tile = uvec2(clamp((p.xz - span.xy) * span.zw, vec2(0.), vec2(15.)));
        cell = grid + tile.y * 16u + tile.x;
    }
    vec3 light = vec3(0.);
    uint slots = 0u;
    uint words = grid == 0u ? 1u : frame.lighting.w;
    for (uint word = 0u; word < words; ++word) {
        uint mask = grid == 0u ? ((1u << count) - 1u) :
            floatBitsToUint(frame.bones[cell][word >> 2u][word & 3u]);
        while (mask != 0u) {
            uint i = 32u * word + uint(findLSB(mask));
            mask &= mask - 1u;
            uint record = frame.lighting.x + i / 2u;
            uint lane = 2u * (i & 1u);
            vec4 source = frame.bones[record][lane];
            vec3 ray = source.xyz - p;
            float d2 = dot(ray, ray);
            if (d2 >= source.w * source.w) continue;
            float incidence = max(dot(N, ray), 0.) * inversesqrt(max(d2, 1e-12));
            light += (1. - sqrt(d2) / source.w) * incidence * frame.bones[record][lane + 1u].rgb;
            if (++slots == 5u) return light;
        }
    }
    return light;
}

void main() {
    st = uv;
    tint = vec3(1.0);
    glow = vec3(0.0);
    surface = vec3(0, 1, 0);
    features = kind == ACTOR || kind == PROP ? emissive : 0u;
    if (kind == RAIN || kind == SNOW || kind == AREA_FOG) {
        uint at = placed_flags + 2u * uint(gl_InstanceIndex);
        int corner = int(uv.x) + 2 * int(uv.y);
        vec4 point = frame.bones[at][corner];
        vec4 extra = frame.bones[at + 1u][corner];
        st = vec2(point.w, extra.z);
        world = point.xyz;
        if (kind == AREA_FOG) {
            // ParticleInfo.yzw is the live vertical offset, sine and cosine.
            vec2 p = extra.xy * mat_params.w + vec2(-extra.y, extra.x) * mat_params.z;
            world.y += mat_params.y;
            world += frame.right.xyz * p.x + frame.up.xyz * p.y;
        }
        // The blizzard already covers clip space. A positive-height Vulkan
        // viewport needs exactly one Y flip here, as in the camera matrix.
        gl_Position = kind == SNOW ? vec4(point.x, -point.y, 0., 1.) : frame.camera * vec4(world, 1.);
        return;
    }
    if (kind == EFFECT) {
        // The rigid draw binds an FP16 pair even though the BM stores floats.
        st = unpackHalf2x16(packHalf2x16(uv));
        uint at = frame.particles.z + 2u * uint(gl_InstanceIndex);
        world = (frame.bones[at] * vec4(position, 1.)).xyz;
        vec4 rgba = frame.bones[at + 1u][0];
        tint = rgba.rgb;
        glow.r = rgba.a;
        glow.g = frame.bones[at + 1u][1].x;
        gl_Position = frame.camera * vec4(world, 1.);
        return;
    }
    if (kind == PARTICLE) {
        uint at = frame.particles.x + 2u * uint(gl_InstanceIndex);
        int corner = int(uv.x) + 2 * int(uv.y);
        vec4 offset_st = frame.bones[at + 1u][corner];
        world = frame.bones[at][0].xyz + frame.right.xyz * offset_st.x + frame.up.xyz * offset_st.y;
        st = offset_st.zw;
        tint = frame.bones[at][1].rgb;
        glow.r = frame.bones[at][1].a;
        glow.g = frame.bones[at][0].w;
        gl_Position = frame.camera * vec4(world, 1.);
        // Billboards have constant clip W. The projection already accounts
        // for the positive-height Vulkan viewport. Reuse the unused varying.
        if ((placed_flags & 1u) != 0u && gl_Position.w != 0.)
            world.xy = .5 + .5 * gl_Position.xy / gl_Position.w;
        return;
    }
    if (kind == TRAIL) {
        uint at = frame.meta.y + 2u * uint(gl_InstanceIndex);
        int edge = int(uv.x);
        vec4 point = frame.bones[at][2 * edge + int(uv.y)];
        vec4 style = frame.bones[at + 1u][0];
        world = point.xyz;
        st = vec2(point.w, uv.y);
        features = uint(style.x);
        glow.r = style.y;
        gl_Position = frame.camera * vec4(world, 1);
        return;
    }
    if (kind == SKY) {
        // Sky and lava placements carry their animation in the three zeros of the
        // affine matrix: first layer speed u, v and the code of the second layer.
        st += scroll(vec2(instance[0].w, instance[1].w));
        uint second = uint(instance[2].w);
        if (second != 0u) {
            features = 1u;
            glow.xy = uv + scroll(second_speed(second));
        }
        world = frame.eye_time.xyz + position;
        vec4 p = frame.camera * vec4(world, 1);
        gl_Position = p.xyww;
        return;
    }

    if (kind == GRASS) {
        // GPU billboards. The base follows the authored anchor, only the tip sways.
        vec4 pivot = instance[0], rect = instance[1], wind = instance[2];
        // The game drops whole cells of 2000 by 2000 from their centre. The
        // loader leaves the mean height of the cell in wind.w.
        vec3 cell = vec3((floor(pivot.x / 2000.) + .5) * 2000., wind.w, (floor(pivot.z / 2000.) + .5) * 2000.);
        cell -= frame.eye_time.xyz;
        // The extended views fade individual anchors before the cut instead
        // of removing a whole cell while its nearest blades are still opaque.
        float scale = 1. + frame.right.w;
        vec3 delta = frame.right.w > 0. ? pivot.xyz - frame.eye_time.xyz : cell;
        float radius = 5000. * scale;
        float dist2 = dot(delta, delta);
        if (dist2 > radius * radius) {
            gl_Position = vec4(0, 0, -1, 1);
            world = pivot.xyz;
            return;
        }
        glow.r = frame.right.w > 0. ? 1. - smoothstep(.64, 1., dist2 / (radius * radius)) : 1.;
        float tip = (1.0 - uv.y) * wind.x;
        float phase = frame.eye_time.w * 4. / 3. + wind.y;
        vec3 bend = vec3(sin(phase), 0, -cos(phase)) * (0.1 * wind.z);
        world = pivot.xyz + (uv.x * 2.0 - 1.0) * pivot.w * frame.right.xyz
              + tip * (frame.up.xyz + bend);
        // The quad's normal.xy holds half a texel of this map's atlas.
        // Stay inside the selected billboard.
        st = mix(rect.xy + normal.xy, rect.zw - normal.xy, uv);
    } else {
        mat4 model = placement();
        if (kind == LAVA) model[0].w = model[1].w = model[2].w = 0.0;
        world = (model * vec4(position, 1)).xyz;
        // Prop columns can have nonuniform scale. Skin matrices are near rigid.
        mat3 linear = mat3(model);
        if (kind == PROP) {
            vec3 scale2 = vec3(dot(linear[0], linear[0]), dot(linear[1], linear[1]),
                               dot(linear[2], linear[2]));
            surface = linear * (normal / max(scale2, vec3(1e-6)));
        } else {
            surface = linear * normal;
        }
        if (kind == WATER) {
            // No vertex colours here: the two words are noise power and speed.
            glow.xy = vec2(uintBitsToFloat(diffuse), uintBitsToFloat(emissive));
            // Ocean's phase uses the base X and Y even on horizontal patches.
            float time = glow.y * frame.eye_time.w;
            float phase = fract(.003 * (position.x + position.y) + .3 * time);
            float crest = phase * phase * (3. - 2. * phase);
            world.y += 10. * sin(3.14159265 * crest);
        } else if (kind == LAVA) {
            // Here they are the authored UV scale of each layer, as half floats.
            st = uv * unpackHalf2x16(diffuse) + scroll(vec2(instance[0].w, instance[1].w));
            uint second = uint(instance[2].w);
            if (second != 0u) {
                features = 1u;
                tint.xy = uv;
                glow.xy = uv * unpackHalf2x16(emissive) + scroll(second_speed(second));
                // The swaying sheet moves along the local, unmodified normal.
                float q = fract(.001 * (position.x + position.y + position.z) + .6 * frame.eye_time.w);
                float weight = mat_params.z * sin(3.14159265 * q * q * (3. - 2. * q));
                world += surface * weight;
            } else {
                glow.xy = st + scroll(vec2(.1));
            }
        } else if (kind == ACTOR) {
            // The third spare placement component is a positive fade factor
            // only on throws in the secondary color pass.
            glow.r = instance[2].w;
        } else {
            tint = unpackUnorm4x8(diffuse).bgr;
            // Props keep flags in that word, and the same fade factor as actors.
            glow = kind == PROP ? vec3(instance[2].w, 0., 0.) : unpackUnorm4x8(emissive).bgr;
        }
    }
    // Terrain uses tint for its baked vertex colour. The other receivers
    // reuse the same interpolant for point light, without another varying.
    if (kind == PROP || kind == ACTOR) {
        vec3 receiver = (placed_flags >> 2) == 1u ? frame.up.xyz : surface;
        tint = point_lighting(world, receiver);
    }
    // Keep lighting, texture coordinates and shadow tests in world space.
    vec3 projected = world;
    if (mirror) projected.y = 2. * frame.fog_depth.w - world.y;
    gl_Position = frame.camera * vec4(projected, 1);
    // The billboards fade by raising their alpha test, not by shrinking.
    if (kind == GRASS) glow.r *= min(1., 3000. * (1. + frame.right.w) / max(gl_Position.z, 1.));
}
