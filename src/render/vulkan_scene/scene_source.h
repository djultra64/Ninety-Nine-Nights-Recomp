#pragma once
// Which data the scene uses in this run, and whether anybody asked for one.

#include <string>
#include <string_view>

namespace n3::vk_scene {

struct SceneSource {
    std::string scene;     // One prepared .n3scene, only for development.
    std::string campaign;  // A folder with the whole prepared campaign.
    bool requested() const { return !scene.empty() || !campaign.empty(); }
};

// The development variables win over the folder the program bound.
inline SceneSource scene_source(const char* scene, const char* campaign, std::string_view bound) {
    SceneSource source{scene ? scene : "", campaign ? campaign : ""};
    if (!source.requested()) source.campaign = bound;
    return source;
}

}  // namespace n3::vk_scene
