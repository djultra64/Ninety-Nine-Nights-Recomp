// Standalone regression for the N3 HUD draw destination. Copyright 2026 djultra64.
#include "gpu/xenos/vulkan/hud_rules.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace rex;
using namespace rex::gpu::vulkan::hud;

namespace {

constexpr u32 kDisplay = 1280u << 12;
constexpr u32 kMinimap = 320u << 12;  // Same EDRAM base, different layout.
constexpr u32 kFront = 0x1C000000;
constexpr u32 kMapTexture = 0x09000000;

void Check(bool ok, const char* message) {
  if (ok) return;
  std::fprintf(stderr, "%s\n", message);
  std::exit(1);
}

Tracker::Result MissionHud() {
  Tracker tracker;
  Check(tracker.Draw(Kind::kUi, kMinimap, 0) == Tracker::Action::kRestart, "minimap draw");
  tracker.Drawn();
  tracker.Resolve(kMinimap, kMapTexture, true);

  Check(tracker.Draw(Kind::kUi, kDisplay, 0) == Tracker::Action::kRestart, "final HUD starts");
  tracker.Drawn();
  tracker.Resolve(kDisplay, kFront, false);
  return tracker.Swap(kFront | 0x20000000);
}

void OnlyTheSwapResolveIdentifiesTheFinalSurface() {
  const auto final = MissionHud();
  Check(final.direct_surface == kDisplay, "the front-buffer resolve must identify the final HUD");

  Tracker tracker;
  tracker.Draw(Kind::kUi, kDisplay, 0);
  tracker.Drawn();
  tracker.Resolve(kDisplay, kMapTexture, false);
  tracker.Draw(Kind::kUi, kDisplay, 0);
  tracker.Drawn();
  tracker.Resolve(kDisplay, kFront, false);
  const auto shared = tracker.Swap(kFront);
  Check(shared.status == LayerStatus::kReady, "the final HUD remains capturable by replay");
  Check(!shared.direct_surface, "a run used by an intermediate resolve cannot be redirected");
}

void EachDrawGoesToTheExpectedPass() {
  using Path = DirectHud::Path;
  using Action = Tracker::Action;
  constexpr u64 kVisit = 1;
  DirectHud route;
  route.BeginFrame(kVisit, kFront);
  route.Learned(kVisit, MissionHud());
  Check(route.IsIntermediate(kMinimap), "resolved-and-cleared minimap stays on the guest target");

  const auto select = [&](Kind kind, Action action, u32 surface, bool covered, bool intact = true,
                          xenos::reg::RB_DEPTHCONTROL depth = {}) {
    return route.Select(action, kind, surface, route.Active(covered), intact, depth);
  };
  const auto direct = select(Kind::kUi, Action::kDraw, kDisplay, true);
  const auto minimap = select(Kind::kUi, Action::kSkip, kMinimap, true);
  const auto uncovered = select(Kind::kUi, Action::kDraw, kDisplay, false);
  std::string commands;
  const auto guest = [&] { commands += 'G'; };
  const auto layer = [&] { commands += 'L'; return true; };
  DirectHud::Emit(minimap, guest, layer);
  DirectHud::Emit(direct, guest, layer);
  DirectHud::Emit(uncovered, guest, layer);
  Check(commands == "GLGL", "emit minimap on guest, final HUD in layer, and replay if uncovered");

  commands.clear();
  Check(!DirectHud::Emit(direct, guest, [] { return false; }) && commands == "G",
        "failed layer preparation preserves the guest draw once");

  xenos::reg::RB_DEPTHCONTROL depth{};
  depth.z_enable = depth.z_write_enable = 1;
  depth.zfunc = xenos::CompareFunction::kAlways;
  Check(select(Kind::kUi, Action::kDraw, kDisplay, true, true, depth) == Path::kBoth,
        "the guest pass still carries a depth write even with no depth rejection");
  Check(select(Kind::kUi, Action::kDraw, kDisplay, true, false) == Path::kBoth,
        "an incomplete texture keeps the existing guest and layer recovery paths");
  Check(select(Kind::kUnknown, Action::kDraw, kDisplay, true) == Path::kBoth,
        "an ambiguous draw is never removed from the guest target");

  for (const bool query : {false, true}) {
    HudDraw draw{};
    draw.blend.color_srcblend = xenos::BlendFactor::kOne;
    draw.blend.color_destblend = xenos::BlendFactor::kZero;
    draw.color_mask = 0xF;
    draw.query = query;
    draw.memexport = !query;
    Tracker tracker;
    const auto action = tracker.Draw(Kind::kUi, kDisplay, CheckDraw(draw));
    Check(select(Kind::kUi, action, kDisplay, true) == Path::kGuest,
          "query and memory-export draws stay solely on the guest path");
  }
}

void UnexpectedCopyRevokesTheRestOfTheVisit() {
  DirectHud route;
  route.BeginFrame(1, kFront);
  route.Learned(1, MissionHud());
  Check(route.Active(true), "validated visit is armed");
  route.Redirected({20, 20, 100, 100});
  Check(!route.ObserveCopy(kDisplay, {0, 0, 1280, 720}, kFront | 0x20000000),
        "the expected swap resolve is still allowed");
  Check(!route.ObserveCopy(kMinimap, {0, 0, 256, 256}, kMapTexture),
        "the minimap resolve is unrelated despite the shared EDRAM base");
  Check(!route.ObserveCopy(kDisplay, {0, 0, 20, 20}, kMapTexture),
        "a disjoint copy can still read its untouched region");
  Check(route.ObserveCopy(kDisplay, {80, 80, 110, 110}, kMapTexture) && !route.Active(true),
        "copying redirected pixels to an unexpected destination revokes direct HUD");
  route.BeginFrame(1, kFront);
  route.Learned(1, MissionHud());
  Check(!route.Active(true), "the same visit cannot immediately resume redirection");
  route.BeginFrame(2, kFront);
  route.Learned(1, MissionHud());
  Check(!route.Active(true), "surface proof cannot cross visits");
  route.Learned(2, MissionHud());
  Check(route.Active(true), "a new visit can establish its own proof");
}

}  // namespace

int main() {
  OnlyTheSwapResolveIdentifiesTheFinalSurface();
  EachDrawGoesToTheExpectedPass();
  UnexpectedCopyRevokesTheRestOfTheVisit();
}
