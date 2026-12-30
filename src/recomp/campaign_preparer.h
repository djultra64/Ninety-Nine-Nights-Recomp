#pragma once

// The campaign data the Vulkan scene draws, made from the player's own game by
// the Python preparer beside the program. It is a cache: a folder per recipe
// under <profile>/cache/vulkan-campaign, complete or not used at all. Only the
// standard library; the process itself is run by whoever asks.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace n3::recomp {

inline constexpr int kCampaignMaps = 36;
inline constexpr int kCampaignTrails = 5;

struct CampaignSetup {
  std::filesystem::path preparer;  // the folder of run.py, beside the program
  std::filesystem::path data;      // the game's `data` folder, only read
  std::filesystem::path root;      // <profile>/cache/vulkan-campaign
  std::string recipe;              // SHA-256 of the preparer and the game it reads
  int jobs = 1;                    // maps at a time, each in its own process
  std::uintmax_t needed_bytes = 3'000'000'000;
};

// As many as the machine carries. The preparer takes no more than eight here:
// the largest maps decide the time beyond that.
int CampaignJobs(int cores, int memory_mib);

// Where the campaign of a recipe goes.
std::filesystem::path CampaignFolder(const CampaignSetup& setup);
// Whether that folder holds every file its preparation listed, for this recipe.
// Names and sizes only: the loader checks the contents of each map it opens.
bool CampaignReady(const std::filesystem::path& folder, std::string_view recipe);
// Lists the files of a finished preparation in it. False when any is missing.
bool SealCampaign(const std::filesystem::path& folder, std::string_view recipe);
// Makes the next start prepare a sealed folder again.
void UnsealCampaign(const std::filesystem::path& folder);
// Removes what other recipes and interrupted preparations left. Nothing when the
// root is a link: what it leads to is not a cache of this program.
void RemoveOtherCampaigns(const CampaignSetup& setup);

enum class CampaignFault {
  None,      // CampaignFolder holds it
  Stopped,   // by `stopping`
  Preparer,  // the program came without it, or with that of another build
  Python,    // none, or older than 3.11
  Space,
  Data,      // the game could not be read or the result written
};

// Runs a program without a shell and waits for it. Each line it prints goes to
// `line`. It must end soon after `stopping` returns true. Nothing when the
// program could not start.
using RunCampaignProcess = std::function<std::optional<int>(
    const std::vector<std::string>& arguments, const std::function<void(std::string_view)>& line,
    const std::function<bool()>& stopping)>;

struct CampaignWork {
  RunCampaignProcess run;
  std::function<void(int done)> progress;  // maps, of kCampaignMaps
  std::function<bool()> stopping;
  std::function<void(std::string_view)> log;
};

// Makes the folder of the recipe, or leaves nothing. All of it is called from
// this thread.
CampaignFault PrepareCampaign(const CampaignSetup& setup, const CampaignWork& work);

// RunCampaignProcess over SDL, for the program.
std::optional<int> RunSdlProcess(const std::vector<std::string>& arguments,
                                 const std::function<void(std::string_view)>& line,
                                 const std::function<bool()>& stopping);

}  // namespace n3::recomp
