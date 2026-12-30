#pragma once

#include "scene.h"
#include "draw_distance.h"

namespace n3::vk_scene {

struct Camera {
    float yaw = -.36f;
    float pitch = .16f;
    float radius = 430.f;
    float x{}, y{}, z{};  // Offset from the actor, in world units.

    void move(float forward, float lateral, float vertical);
    void turn(float horizontal, float vertical, float zoom);
};

struct Motion;
Frame sample(const Scene& scene, const Camera& camera, double seconds,
             const Motion* motion = nullptr, bool follow = false, double pose_seconds = -1.,
             const std::array<float, 3>* sun = nullptr, DrawDistance distance = {});

// World to shadow map for one camera, given its unit axes, the vertical field of
// view in radians and the direction to the sun.
Mat4 shadow_camera(const Scene& scene, const std::array<float, 3>& eye, const std::array<float, 3>& ahead,
                   float fov, const std::array<float, 3>& sun);

}  // namespace n3::vk_scene
