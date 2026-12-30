#include "view.h"
#include "motion.h"

#include <algorithm>
#include <cmath>

namespace n3::vk_scene {
namespace {

struct V {
    float x, y, z;
    V operator+(V b) const { return {x+b.x, y+b.y, z+b.z}; }
    V operator-(V b) const { return {x-b.x, y-b.y, z-b.z}; }
    V operator*(float s) const { return {x*s, y*s, z*s}; }
    Vec4 vec(float w = 0.f) const { return {x, y, z, w}; }
};

float dot(V a, V b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
V unit(V v) { return v * (1.f / std::sqrt(dot(v, v))); }
V cross(V a, V b) {
    return {a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x};
}

// +Z forward, +Y up in the world. Map +Y to the top of the Vulkan viewport.
// Clip-space depth is in [0, w].
Mat4 perspective(V eye, V right, V up, V forward, float near = 3.f, float far = 64000.f,
                 float aspect = 16.f/9.f, float focal = 1.85f) {
    V x = right * (focal / aspect);
    V y = up * -focal;
    V z = forward * (far / (far - near));
    return {x.x, y.x, z.x, forward.x,
            x.y, y.y, z.y, forward.y,
            x.z, y.z, z.z, forward.z,
            -dot(x, eye), -dot(y, eye), -dot(z, eye)-near*far/(far-near), -dot(forward, eye)};
}

Mat4 shadow_matrix(V center, V sunlight, float span = 3000.f, V reference = {0, 1, 0}) {
    // The game clamps only the shadow camera's downward axis before
    // normalization. Shading still uses the map's own sun, even in PH_KL.
    if (sunlight.y < .7f) sunlight = unit({sunlight.x, .7f, sunlight.z});
    const auto direction = sunlight * -1.f;
    // A few levels have the sun directly overhead.
    if (std::abs(dot(direction, reference)) > .9999f) reference = std::abs(direction.y) > .9f ? V{0,0,1} : V{0,1,0};
    const auto right = unit(cross(reference, direction));
    const auto up = cross(direction, right);
    auto x = right * (2.f/span);
    auto y = up * (-2.f/span);
    auto z = direction * (1.f/13000.f);
    // Avoid sub-texel shadow crawling during camera movement.
    auto snap = [](float t) { return std::round(t * 1536.f) / 1536.f; };
    return {x.x, y.x, z.x, 0, x.y, y.y, z.y, 0, x.z, y.z, z.z, 0,
            -snap(dot(x, center)), -snap(dot(y, center)), .5f - dot(z, center), 1};
}

// First point of a ray under the ground, or its end. Outside of the map the
// game takes a height of zero.
V march(const Ground& ground, V p, V direction, float step, int steps) {
    for (; steps; --steps) {
        const bool inside = p.x > 0.f && p.z > 0.f && p.x < ground.width * Ground::step &&
                            p.z < ground.height * Ground::step;
        const float height = inside ? ground.at(p.x, p.z) : 0.f;
        if (p.y < height) return {p.x, height, p.z};
        p = p + direction * step;
    }
    return p;
}

}  // namespace

// 0x822AD4E8. The map covers the ground between the bottom and the top of the
// view, up to 4000 units of it, and turns with the camera.
Mat4 shadow_camera(const Scene& scene, const std::array<float, 3>& from, const std::array<float, 3>& ahead,
                   float fov, const std::array<float, 3>& sun) {
    const V eye{from[0], from[1], from[2]}, forward{ahead[0], ahead[1], ahead[2]}, light{sun[0], sun[1], sun[2]};
    const float level = std::hypot(forward.x, forward.z);
    if (scene.ground.heights.empty() || !(level > 1e-4f)) return shadow_matrix(eye + forward * 1000.f, light);
    const V flat{forward.x / level, 0.f, forward.z / level};
    // The camera's own up, without roll.
    const V up{-flat.x * forward.y, level, -flat.z * forward.y};
    const float c = std::cos(fov * .5f), s = std::sin(fov * .5f);
    const auto near = march(scene.ground, eye, forward * c - up * s, 100.f, 10);
    const auto far = march(scene.ground, eye, forward * c + up * s, 200.f, 25);
    const auto along = far - near;
    const float length = std::min(std::sqrt(dot(along, along)), 4000.f);
    return shadow_matrix(near + flat * (length * .5f), light, length + 200.f, forward);
}

void Camera::move(float forward, float lateral, float vertical) {
    x += std::sin(yaw) * forward + std::cos(yaw) * lateral;
    z += std::cos(yaw) * forward - std::sin(yaw) * lateral;
    y += vertical;
}

void Camera::turn(float horizontal, float vertical, float zoom) {
    yaw = std::remainder(yaw + horizontal, 6.2831853f);
    pitch = std::clamp(pitch + vertical, -.45f, 1.46f);
    radius = std::clamp(radius * std::exp(zoom), 95.f, 4800.f);
}

Frame sample(const Scene& scene, const Camera& camera, double seconds, const Motion* motion,
             bool follow, double pose_seconds, const std::array<float, 3>* sun, DrawDistance distance) {
    const V origin{scene.origin[0], scene.origin[1], scene.origin[2]};
    const auto target = origin + V{camera.x, camera.y + 91.f, camera.z};
    const V forward{std::sin(camera.yaw) * std::cos(camera.pitch), -std::sin(camera.pitch),
                    std::cos(camera.yaw) * std::cos(camera.pitch)};
    const V right{std::cos(camera.yaw), 0, -std::sin(camera.yaw)};
    const auto up = cross(forward, right);
    const auto eye = target - forward * camera.radius;
    // A movie may turn the light of the map.
    const auto light = sun ? unit({(*sun)[0], (*sun)[1], (*sun)[2]})
                           : unit({scene.sun[0], scene.sun[1], scene.sun[2]});
    Frame frame{};
    frame.camera = perspective(eye, right, up, forward);
    frame.light = shadow_matrix(target, light);
    frame.eye_time = eye.vec(static_cast<float>(seconds));
    frame.right = right.vec();
    frame.up = up.vec();
    frame.sun = light.vec();
    frame.direct = scene.direct;
    frame.ambient = scene.ambient;
    frame.specular = scene.specular;
    frame.fog = scene.fog;
    frame.fog_depth = scene.fog_depth;
    const double time = seconds * scene.sample_rate;
    const auto tick = static_cast<std::uint64_t>(time);
    const float fraction = static_cast<float>(time - tick);
    const auto player_pose = motion ? motion->at(pose_seconds < 0. ? seconds : pose_seconds) : PlayerPose{};
    auto* next = frame.bones.data();
    for (const Rig& rig : scene.rigs) {
        if (player_pose.body == Body::absent && &rig == scene.rigs.data()) {
            next += std::size_t(rig.size) * rig.phases;
            continue;
        }
        for (std::uint32_t i = 0; i < rig.phases; ++i) {
            const auto pose = (tick + i * rig.frames / rig.phases) % rig.frames;
            const auto* a = rig.poses.data() + pose * rig.size;
            const auto* b = rig.poses.data() + (pose + 1) % rig.frames * rig.size;
            // Continuous skeletal motion on outputs whose refresh does not
            // divide 120 Hz. Only neighbouring transforms, never screen pixels.
            for (std::uint32_t j = 0; j < rig.size; ++j, ++next)
                for (int k = 0; k < 16; ++k) (*next)[k] = a[j][k] + (b[j][k] - a[j][k]) * fraction;
        }
    }
    if (motion) {
        const auto& player = player_pose.player;
        motion->pose(scene, player_pose, frame);
        if (follow && (player.flags & mission::kCameraValid)) {
            const auto& m = player.camera;
            const V position{m[12], m[13], m[14]};
            const auto ahead = unit({m[8], m[9], m[10]});
            const auto x = unit(cross({m[4], m[5], m[6]}, ahead));
            const auto y = cross(ahead, x);
            frame.eye_time = position.vec(static_cast<float>(seconds));
            frame.right = x.vec();
            frame.up = y.vec();
            frame.camera = perspective(position, x, y, ahead, player.near_z, distance.far_plane(player.far_z),
                                       player.aspect, 1.f/std::tan(player.fov*.5f));
            frame.light = shadow_camera(scene, {position.x, position.y, position.z}, {ahead.x, ahead.y, ahead.z},
                                        player.fov, {light.x, light.y, light.z});
        } else if (follow) {
            const V p{player.root[12], player.root[13], player.root[14]};
            const V position = eye + (p - origin);
            frame.eye_time = position.vec(static_cast<float>(seconds));
            frame.camera = perspective(position, right, up, forward);
            frame.light = shadow_matrix(p, light);
        }
    }
    return frame;
}

}  // namespace n3::vk_scene
