#pragma once

// The Vulkan campaign of the player's program. Linux builds with the mission
// renderer draw every mission with it, so its data is made before the game starts
// and the game does not go on without it.

#include "recomp/player_paths.h"

#include <optional>
#include <string>

namespace rex {
class CLIArgList;
}  // namespace rex

namespace n3::recomp {

// With the profile locked and before any driver loads: finds the campaign of this
// game or prepares it, and hands it to the scene. The exit code when the program
// must end here instead: the player left, it failed, or --n3.prepare_campaign asked
// for the data alone. `error` is what the player has not been told yet.
std::optional<int> StartVulkanCampaign(const PlayerPaths& paths, const rex::CLIArgList& line,
                                       std::string& error);

}  // namespace n3::recomp
