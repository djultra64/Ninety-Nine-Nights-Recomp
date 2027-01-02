// When the guest may leave out its world draws, and that no incomplete image can be shown.
// No GPU required. CTest uses the patched SDK's private header from N3_SDK_SOURCE.

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "guest_omission.h"

using namespace rex::gpu::vulkan::hud;
using namespace std::chrono_literals;

#define CHECK(value)                                             \
  do {                                                           \
    if (!(value)) {                                              \
      std::fprintf(stderr, "line %d: %s\n", __LINE__, #value);   \
      std::exit(1);                                              \
    }                                                            \
  } while (false)

namespace {

using Time = Coverage::Clock::time_point;
using Action = PartialHold::Action;

constexpr Time kStart = Time{} + 10s;
constexpr u32 kMain = 1, kShadow = 2, kGlow = 3, kMinimap = 4;
constexpr MemoryRange kFront = MakeRange(0x1F6D8000, 0x384000);
constexpr MemoryRange kWorldCopy = MakeRange(0x1A02D000, 0x384000);
constexpr MemoryRange kMinimapCopy = MakeRange(0x195F1000, 0x40000);
constexpr Omission::Draw kWorld{.world = true};
constexpr Area kAll{0, 0, 1280, 720};

Omission::Doubt GetDoubt(const Omission& omission, MemoryRange range) {
  return omission.Reads(range, [](MemoryRange) { return true; });
}
bool Reads(const Omission& omission, MemoryRange range) {
  return static_cast<bool>(GetDoubt(omission, range));
}

/** The two threads, 40 guest frames and 120 paints per second. */
struct Game {
  Coverage coverage;
  Omission omission;
  PartialHold hold;
  Time now = kStart;
  u64 epoch = 7;
  bool allowed = true;
  bool newest_partial = false;
  /** No paint has seen the newest guest image. */
  bool fresh = false;

  void Paint(u32 count = 1) {
    for (u32 i = 0; i < count; ++i) {
      now += 8ms;
      coverage.Presented(epoch, now);
      hold.Reset();
    }
  }
  /**
   * A paint that cannot have the scene, either from its start or because the visit ended before the
   * scene was asked. Both look at the guest image last, and keep the swapchain image with kKeep.
   */
  Action PaintGuest() {
    coverage.Lost();
    return hold.Decide(newest_partial, std::exchange(fresh, false), now);
  }
  /**
   * One draw over the surface, of whatever the memory has, as HudCapture does it.
   *
   * @return True when it was recorded.
   */
  bool Sample(u32 surface, MemoryRange range, bool ui = false) {
    if (ui) omission.ObserveUiRead(range);
    const auto doubt = GetDoubt(omission, range);
    if (!doubt) return true;
    const bool given_up = omission.GiveUp(doubt, ui);
    if (ui) omission.SampledByUi(given_up, doubt);
    if (given_up) return false;
    omission.Sampled();
    omission.Mark(surface, kAll, doubt);
    return true;
  }
  /** @return True when the draw was recorded. */
  bool Draw(u32 surface, Omission::Draw draw = kWorld, Area area = kAll) {
    omission.Confirm(coverage, now);
    if (!omission.Omit(draw, surface, area)) return true;
    omission.Mark(surface, area);
    return false;
  }
  /** The usual frame: the world, its copy that a later draw samples, the HUD and the final copy. */
  void World() {
    omission.Clear(kMain, kAll);
    Draw(kMain);
    omission.Copied(kMain, kAll, kWorldCopy);
    if (Draw(kMain)) Sample(kMain, kWorldCopy);
    CHECK(Draw(kMain, {}));
    omission.Copied(kMain, kAll, kFront);
  }
  Omission::End End(u64 next) {
    const auto end = omission.EndFrame(kFront, next, allowed, coverage, now);
    newest_partial = end.frame.partial;
    fresh = true;
    if (!newest_partial && !omission.IsSettling()) coverage.Settle();
    return end;
  }
  Omission::End End() { return End(epoch); }
  /** The next visit, with its scene on the display. */
  Omission::End NextVisit() {
    ++epoch;
    Paint(Coverage::kImages);
    return End();
  }
  /** Until draws are left out. */
  void Cover() {
    Paint(Coverage::kImages);
    End();
    CHECK(omission.IsActive());
  }
};

// For a full-screen movie the decoder replaces the guest draw before it
// reaches the command stream. The empty frame behind it needs no pixel copy.
void TestMovieOutput() {
  Game g;
  g.epoch = (u64{1} << 63) | 4;
  CHECK(!g.End().frame.partial);
  g.Paint(Coverage::kImages);
  CHECK(g.End().frame.partial);
  CHECK(!g.omission.HasCopies());
  g.coverage.Lost();
  CHECK(!g.End().frame.partial);
  g.Paint(Coverage::kImages);
  CHECK(g.End().frame.partial);
  CHECK(!g.End(0).frame.partial);
  g.epoch = 7;
  g.Cover();
  CHECK(!g.End().frame.partial);
}

// The movie may close while the coverage of its last paint is still fresh. The draws that follow
// belong to the menu and nothing would ever repeat them.
void TestDrawAfterMovie() {
  Game g;
  g.epoch = (u64{1} << 63) | 5;
  g.Paint(Coverage::kImages);
  g.End();
  g.Paint();
  CHECK(g.End().frame.partial);
  CHECK(!g.omission.IsActive());
  CHECK(g.Draw(kMain));
  CHECK(!g.End(0).frame.partial);
}

void TestCoverage() {
  Coverage coverage;
  Time now = kStart;
  for (u32 i = 0; i < Coverage::kImages; ++i) {
    CHECK(!coverage.Covers(7, now));
    coverage.Presented(7, now += 8ms);
  }
  CHECK(coverage.Covers(7, now) && !coverage.Covers(8, now) && !coverage.Covers(0, now));
  CHECK(coverage.Covers(7, now + 99ms) && !coverage.Covers(7, now + 100ms));
  // Asking is not enough for the guard.
  CHECK(!coverage.Guarded() && !coverage.Grant(8, now) && !coverage.Guarded());
  CHECK(coverage.Grant(7, now) && coverage.Guarded());
  // Losing it does not lower the guard, as an incomplete image may be on its way.
  coverage.Lost();
  CHECK(!coverage.Covers(7, now) && !coverage.Grant(7, now) && coverage.Guarded());
  coverage.Settle();
  CHECK(!coverage.Guarded());
  // A pause between two images starts the count again, and so does another visit.
  for (u32 i = 0; i < Coverage::kImages; ++i) coverage.Presented(7, now += 8ms);
  coverage.Presented(7, now += 100ms);
  CHECK(!coverage.Covers(7, now));
  for (u32 i = 0; i < Coverage::kImages; ++i) coverage.Presented(7, now += 8ms);
  coverage.Presented(8, now += 8ms);
  CHECK(!coverage.Covers(7, now) && !coverage.Covers(8, now));
  for (u32 i = 0; i < 2 * Coverage::kImages; ++i) coverage.Presented(0, now += 8ms);
  CHECK(!coverage.Covers(0, now));
  coverage.Withheld();
  coverage.Withheld();
  CHECK(coverage.TakeWithheld() == 2 && coverage.TakeWithheld() == 0);
}

void TestCampaignDraw() {
  Game game;
  for (auto epoch : {0u, 7u, 8u}) {
    game.coverage.Lost();
    game.omission.CampaignDraw(game.coverage);
    CHECK(game.coverage.Guarded());
    CHECK(game.omission.Omit(kWorld, kMain, kAll));
    CHECK(!game.omission.Omit({}, kMain, kAll));
    CHECK(!game.omission.Omit({.world = true, .clear = true}, kMain, kAll));
    auto end = game.omission.EndFrame(kFront, epoch, false, game.coverage, game.now);
    CHECK(end.frame.partial && end.frame.omitted == 1);
    game.now += 1s;
  }
}

void TestOmit() {
  Game game;
  Omission& omission = game.omission;
  CHECK(!omission.Omit(kWorld, kMain, kAll) && !omission.IsFollowing());
  game.Cover();
  CHECK(omission.Omit(kWorld, kMain, kAll));
  CHECK(!omission.Omit({}, kMain, kAll));  // HUD, and whatever looks like it.
  CHECK(!omission.Omit({.world = true, .clear = true}, kMain, kAll));
  CHECK(!omission.Omit({.world = true, .memexport = true}, kMain, kAll));
  CHECK(!omission.Omit({.world = true, .query = true}, kMain, kAll));
  const auto end = game.End();
  CHECK(end.frame.partial && end.frame.omitted == 1 && !end.frame.layer_lost);
  // Permission goes for whole frames, and something else may need every draw.
  game.allowed = false;
  CHECK(omission.Omit(kWorld, kMain, kAll));
  game.End();
  CHECK(!omission.IsActive() && !omission.Omit(kWorld, kMain, kAll));
  CHECK(omission.GetVisit().draws == 2 && omission.GetVisit().frames == 2);
}

void TestRanges() {
  CHECK(MakeRange(0xBF6D8000, 0x1000) == MakeRange(0x1F6D8000, 0x1000));
  CHECK((MakeRange(0x1FFFF000, 0x8000) == MemoryRange{0x1FFFF000, 0x20000000}));
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  game.Draw(kShadow);
  omission.Copied(kShadow, kAll, {0x1000, 0x5000});
  // Any overlap counts, not only the same base.
  CHECK(Reads(omission, {0x1000, 0x1001}) && Reads(omission, {0x4FFF, 0x9000}));
  CHECK(Reads(omission, {0x0000, 0x9000}) && Reads(omission, {0x2000, 0x3000}));
  CHECK(!Reads(omission, {0x0000, 0x1000}) && !Reads(omission, {0x5000, 0x9000}));
  CHECK(!Reads(omission, {0x2000, 0x2000}));
  // A complete copy only repairs what it covers.
  omission.Copied(kMinimap, kAll, {0x0000, 0x2000});
  CHECK(!Reads(omission, {0x1000, 0x2000}) && Reads(omission, {0x2000, 0x2001}));
  omission.Copied(kMinimap, kAll, {0x4000, 0x6000});
  CHECK(!Reads(omission, {0x4000, 0x5000}) && Reads(omission, {0x3FFF, 0x4000}));
  omission.Copied(kMinimap, kAll, {0x2800, 0x3000});
  CHECK(!Reads(omission, {0x2800, 0x3000}));
  CHECK(Reads(omission, {0x2000, 0x2800}) && Reads(omission, {0x3000, 0x3001}));
  omission.Copied(kMinimap, kAll, {0x2000, 0x4000});
  CHECK(!Reads(omission, {0x0000, 0x20000000}));
  // One over two others replaces what it covers.
  omission.Copied(kShadow, kAll, {0x1000, 0x2000});
  omission.Copied(kShadow, kAll, {0x3000, 0x4000});
  CHECK(!Reads(omission, {0x2000, 0x3000}));
  omission.Copied(kShadow, kAll, {0x1800, 0x3800});
  CHECK(Reads(omission, {0x1000, 0x1001}) && Reads(omission, {0x2000, 0x3000}));
  CHECK(Reads(omission, {0x3FFF, 0x4000}));
  // A clear makes the surface good again, not its old copies.
  omission.Clear(kShadow, kAll);
  CHECK(!omission.IsMarked(kShadow, kAll) && Reads(omission, {0x1000, 0x1001}));
  omission.Copied(kShadow, kAll, {0x1000, 0x4000});
  CHECK(!Reads(omission, {0x0000, 0x20000000}));
}

void TestFullLists() {
  {
    Game game;
    game.Cover();
    for (u32 i = 0; i <= Omission::kMaxCopies; ++i) {
      CHECK(game.omission.GetVisit().stop == OmitStop::kNone);
      game.Draw(kMain);
      game.omission.Copied(kMain, kAll, {i * 0x2000, i * 0x2000 + 0x1000});
    }
    CHECK(game.omission.GetVisit().stop == OmitStop::kCopies);
    for (u32 i = 0; i <= Omission::kMaxCopies; ++i) {
      CHECK(Reads(game.omission, {i * 0x2000, i * 0x2000 + 1}));
    }
    game.Paint();
    game.End();
    CHECK(!game.omission.IsActive());
  }
  {
    // The closest copies lie around the displayed memory, so one more joins them over it.
    Game game;
    Omission& omission = game.omission;
    game.Cover();
    const auto range = [](u32 i) -> MemoryRange {
      constexpr MemoryRange kAround[] = {{kFront.begin - 0x1000, kFront.begin},
                                         {kFront.end, kFront.end + 0x1000}};
      if (i < 2) return kAround[i];
      return {i * 0x700000, i * 0x700000 + 0x10000};
    };
    for (u32 i = 0; i <= Omission::kMaxCopies; ++i) {
      game.Draw(kGlow);
      omission.Copied(kGlow, kAll, range(i));
    }
    CHECK(omission.GetVisit().stop == OmitStop::kCopies && Reads(omission, kFront));
    game.End(0);
    // Written again it is good, and the rest is as incomplete as before.
    for (u32 i = 0; i < 20; ++i) {
      omission.Copied(kMain, kAll, kFront);
      CHECK(!Reads(omission, kFront) && !game.End(0).frame.partial);
      for (u32 k = 0; k <= Omission::kMaxCopies; ++k) CHECK(Reads(omission, range(k)));
    }
  }
  {
    // A copy that nobody makes again ends the omission for good, also after another reason.
    constexpr MemoryRange kOnce = MakeRange(0x18000000, 0x40000);
    Game game;
    game.Cover();
    game.Draw(kGlow);
    game.omission.Copied(kGlow, kAll, kOnce);
    for (u32 i = 0; i <= Omission::kMaxSurfaces; ++i) game.Draw(100 + i);
    CHECK(game.omission.GetVisit().stop == OmitStop::kSurfaces);
    for (u32 i = 0; i < 10; ++i) game.End();
    CHECK(game.omission.GetVisit().stop == OmitStop::kSurfaces);
    CHECK(!game.Sample(kMain, kOnce, true));
    CHECK(game.omission.GetVisit().stop == OmitStop::kLostCopy);
    game.NextVisit();
    CHECK(!game.omission.IsActive());
  }
  Game game;
  game.Cover();
  for (u32 i = 0; i <= Omission::kMaxSurfaces; ++i) {
    CHECK(game.omission.GetVisit().stop == OmitStop::kNone);
    game.Draw(100 + i);
  }
  CHECK(game.omission.GetVisit().stop == OmitStop::kSurfaces);
  // The one that did not fit still spoils its copy, and so does any other.
  game.omission.Copied(100 + Omission::kMaxSurfaces, kAll, kWorldCopy);
  CHECK(Reads(game.omission, kWorldCopy));
}

void TestStatusPortrait() {
  Game game;
  game.Cover();
  constexpr u32 surface = 560u << 12;
  constexpr Area portrait{0, 0, 512, 560};
  constexpr Area square{0, 0, 512, 512};
  // Status draws its model before the battlefield reuses the same EDRAM.
  // The UI samples the resolved portrait, not the later square pass.
  for (u32 address : {0x08000000u, 0x12000000u}) {
    const auto texture = MakeRange(address, 0x120000);
    game.omission.CampaignDraw(game.coverage);
    game.omission.Clear(surface, portrait);
    CHECK(game.Draw(surface, kWorld, portrait));
    game.omission.Copied(surface, portrait, texture);
    game.omission.Clear(surface, portrait);
    CHECK(!game.Draw(surface, kWorld, square));
    CHECK(!game.Draw(surface + 1, kWorld, portrait));
    CHECK(!game.Draw(kMain));
    CHECK(game.Sample(kMain, texture, true));
    auto end = game.End();
    CHECK(end.frame.partial && !end.frame.layer_lost && end.frame.omitted == 3);
    CHECK(game.omission.GetVisit().stop == OmitStop::kNone);
    game.Paint();
  }
}

void TestUiReadsTheWorld() {
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  // The minimap clears a surface that the reflection used before.
  game.Draw(kMinimap);
  omission.Clear(kMinimap, kAll);
  CHECK(game.Draw(kMinimap, {}));
  omission.Copied(kMinimap, kAll, kMinimapCopy);
  CHECK(!Reads(omission, kMinimapCopy));
  game.World();
  CHECK(!game.End().frame.layer_lost && omission.IsActive());
  // A portrait inside the copy of the world, at another base.
  game.World();
  CHECK(Reads(omission, MakeRange(0xBA030000, 0x10000)));
  CHECK(GetDoubt(omission, kWorldCopy).age == 0);
  CHECK(game.Sample(kMain, kWorldCopy, true));
  // The rest of the frame is lost anyway.
  CHECK(omission.IsActive() && omission.Omit(kWorld, kMain, kAll));
  game.Paint(Coverage::kImages);
  auto end = game.End();
  CHECK(end.frame.partial && end.frame.layer_lost);
  CHECK(omission.GetVisit().stop == OmitStop::kUiRead && !omission.IsActive());
  // Not again in this visit.
  for (u32 i = 0; i < 10; ++i) {
    game.World();
    game.Paint(3);
    end = game.End();
    CHECK(!omission.IsActive() && !end.frame.layer_lost && !end.visit.epoch);
  }
  CHECK(!end.frame.partial && !game.coverage.Guarded());
  // The world was drawn again and the HUD was fine, so the next visit starts anew.
  end = game.NextVisit();
  CHECK(end.visit.epoch == 7 && end.visit.stop == OmitStop::kUiRead && end.visit.frames == 2);
  CHECK(omission.IsActive() && omission.GetVisit().stop == OmitStop::kNone);
  CHECK(std::string_view(GetName(OmitStop::kUiRead)) != GetName(OmitStop::kNone));
  CHECK(std::string_view(GetName(OmitStop::kUiRead)) != GetName(OmitStop::kLostCopy));
}

void TestTransientUiReadRecovery() {
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  game.World();
  CHECK(game.Sample(kMain, kWorldCopy, true));
  CHECK(game.End().frame.layer_lost);

  for (u32 i = 0; i < 40; ++i) {
    CHECK(!omission.IsActive());
    game.World();
    game.Paint(3);
    CHECK(!game.End().frame.layer_lost);
  }
  CHECK(omission.IsActive());

  game.World();
  CHECK(game.Sample(kMain, kWorldCopy, true));
  CHECK(game.End().frame.layer_lost);
  for (u32 i = 0; i < 80; ++i) {
    CHECK(!omission.IsActive());
    game.World();
    game.Paint(3);
    CHECK(!game.End().frame.layer_lost);
  }
  CHECK(!omission.IsActive());
}

void TestUiRecoveryRequiresCleanCoveredFrames() {
  for (const bool read_again : {false, true}) {
    Game game;
    Omission& omission = game.omission;
    game.Cover();
    game.World();
    CHECK(game.Sample(kMain, kWorldCopy, true));
    CHECK(game.End().frame.layer_lost);

    // The bytes are repaired, but the same HUD read keeps failing the clean interval.
    for (u32 i = 0; i < 80; ++i) {
      CHECK(!omission.IsActive());
      game.World();
      if (read_again) {
        CHECK(!Reads(omission, kWorldCopy));
        CHECK(game.Sample(kMain, MakeRange(kWorldCopy.begin + 4096, 4096), true));
        game.Paint(3);
      } else {
        game.coverage.Lost();
        game.Paint();
        game.coverage.Lost();
        game.Paint();
      }
      CHECK(!game.End().frame.partial);
    }
    CHECK(!omission.IsActive());
    for (u32 i = 0; i < 40; ++i) {
      CHECK(!omission.IsActive());
      game.World();
      game.Paint(3);
      CHECK(!game.End().frame.partial);
    }
    CHECK(omission.IsActive());
  }
}

void TestUiRecoveryWindowExpires() {
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  game.World();
  CHECK(game.Sample(kMain, kWorldCopy, true));
  CHECK(game.End().frame.layer_lost);

  for (u32 i = 0; i < 160; ++i) {
    CHECK(!omission.IsActive());
    game.World();
    CHECK(game.Sample(kMain, kWorldCopy, true));
    game.Paint(3);
    CHECK(!game.End().frame.partial);
  }
  CHECK(!omission.IsWatchingUiRead());
  for (u32 i = 0; i < 40; ++i) {
    CHECK(!omission.IsActive());
    game.World();
    game.Paint(3);
    CHECK(!game.End().frame.partial);
  }
  CHECK(!omission.IsActive());
}

void TestExitToTitle() {
  // Measured at the end of a mission: the guest swaps, loads for 0.3 s and draws the title. Its
  // first HUD draw samples a copy of the background, which is made in the same frame.
  constexpr MemoryRange kTitleCopy = MakeRange(0x1C03F000, 0x384000);
  // The title may start before the omission can end, and it may draw over what it never clears.
  for (const bool early : {false, true}) {
    for (const bool clears : {true, false}) {
      Game game;
      Omission& omission = game.omission;
      const auto title = [&] {
        if (clears) omission.Clear(kMain, kAll);
        game.Draw(kMain);
        omission.Copied(kMain, kAll, kTitleCopy);
        game.Draw(kMain);
        game.Sample(kMain, kTitleCopy, true);
        omission.Copied(kMain, kAll, kFront);
      };
      game.Cover();
      for (u32 visit = 0; visit < 4; ++visit) {
        for (u32 i = 0; i < 40; ++i) {
          game.World();
          game.Paint(3);
          CHECK(game.End().frame.partial && omission.IsActive());
        }
        // The CP decided about the first frame of the title when the visit was still open.
        if (!early) {
          CHECK(game.PaintGuest() == Action::kKeep);
          game.now += 300ms;
        }
        title();
        const auto end = game.End(0);
        CHECK(!omission.IsActive() && end.frame.partial == (early || !clears));
        CHECK(omission.GetVisit().stop ==
              (end.frame.partial ? OmitStop::kUiRead : OmitStop::kNone));
        // Only a complete image follows the last one of the scene.
        u32 kept = 0;
        for (; game.PaintGuest() == Action::kKeep; ++kept) {
          game.now += 25ms;
          title();
          game.End(0);
        }
        CHECK(!game.newest_partial && kept == u32{early} + u32{!clears});
        for (u32 i = 0; i < 100; ++i) {
          title();
          game.now += 25ms;
          CHECK(!game.End(0).frame.partial && game.PaintGuest() == Action::kShow);
        }
        CHECK(!game.coverage.Guarded());
        // And the next visit leaves draws out again.
        game.NextVisit();
        CHECK(omission.IsActive() && omission.GetVisit().stop == OmitStop::kNone);
      }
    }
  }
}

void TestLostCopy() {
  // A portrait that the game draws once, while its draws were left out. No good one ever comes.
  constexpr MemoryRange kOnce = MakeRange(0x18000000, 0x40000);
  for (const u32 complete : {Omission::kSettleFrames - 1, Omission::kSettleFrames}) {
    Game game;
    Omission& omission = game.omission;
    game.Cover();
    game.Draw(kGlow);
    omission.Copied(kGlow, kAll, kOnce);
    const auto frame = [&] {
      game.World();
      game.Paint(3);
      return game.End().frame;
    };
    for (u32 i = 0; i < 10; ++i) frame();
    CHECK(omission.IsActive());
    // It is old by now, but no complete frame had the chance to make it again.
    CHECK(!game.Sample(kMain, kOnce, true));
    CHECK(!frame().layer_lost && !omission.IsActive());
    CHECK(omission.GetVisit().stop == OmitStop::kUiRead);
    for (u32 i = 0; i < complete; ++i) frame();
    CHECK(!game.Sample(kMain, kOnce, true) && !frame().layer_lost);
    const bool lost = complete == Omission::kSettleFrames;
    CHECK(omission.GetVisit().stop == (lost ? OmitStop::kLostCopy : OmitStop::kUiRead));
    for (u32 visit = 0; visit < 3; ++visit) {
      game.NextVisit();
      CHECK(omission.IsActive() == !lost);
      CHECK(omission.GetVisit().stop == (lost ? OmitStop::kLostCopy : OmitStop::kNone));
      for (u32 i = 0; i < 40; ++i) CHECK(!frame().layer_lost && omission.IsActive() == !lost);
    }
  }
}

void TestVisits() {
  Game game;
  // Loading: the UI is wanted, and there is no visit yet.
  for (u32 i = 0; i < 60; ++i) {
    game.World();
    CHECK(!game.End(0).frame.partial && !game.omission.IsActive());
  }
  // At three paints per update the handoff completes on the first update.
  u32 frames = 0;
  do {
    game.Paint(3);
    game.World();
    game.End();
    ++frames;
  } while (!game.omission.IsActive());
  CHECK(frames == 1);
  // Straight into another visit: its images have to be earned again.
  game.World();
  game.epoch = 8;
  game.Paint();  // One new image plus those of visit 7 must not be enough.
  const auto end = game.End();
  CHECK(end.visit.epoch == 7 && end.visit.draws == 2 && end.visit.frames == 1);
  CHECK(!game.omission.IsActive() && game.omission.GetVisit().draws == 0);
}

void TestExit() {
  Game game;
  game.Cover();
  for (u32 i = 0; i < 40; ++i) {
    game.World();
    game.Paint(3);
    CHECK(game.End().frame.partial && game.omission.IsActive());
  }
  // The simulation ends the visit while the CP still draws an older frame, and even starts another.
  CHECK(!game.Draw(kMain));
  CHECK(game.PaintGuest() == Action::kKeep);
  game.World();
  CHECK(game.End(0).frame.partial && !game.omission.IsActive());
  u32 kept = 0;
  while (game.PaintGuest() == Action::kKeep) {
    game.World();
    game.now += 25ms;
    game.End(0);
    CHECK(++kept < 10);
  }
  // Every world here is cleared and copied before it is read, so the first complete frame is good.
  CHECK(kept == 1);
  for (u32 i = 0; i < 10; ++i) {
    game.World();
    CHECK(!game.End(0).frame.partial && game.PaintGuest() == Action::kShow);
  }
  CHECK(!game.coverage.Guarded() && !game.omission.IsFollowing());
}

void TestExitDuringPaint() {
  // The paint found the visit open and waited for the swapchain. The visit ends before the scene is
  // asked, which then refuses, and the newest guest image is incomplete.
  Game game;
  game.Cover();
  u32 shown = 0, kept = 0;
  for (u32 i = 0; i < 40; ++i) {
    game.World();
    game.Paint(2);
    game.End();
    CHECK(game.newest_partial);
  }
  game.now += 8ms;
  for (; !shown; ++kept) {
    const auto action = game.PaintGuest();
    // Nothing is presented until the complete image, so the scene stays and black never shows.
    CHECK(action != Action::kBlack);
    if (action == Action::kShow) {
      CHECK(!game.newest_partial);
      ++shown;
      break;
    }
    game.now += 25ms;
    game.World();
    game.End(0);
  }
  // The next frame knows that the scene is gone before it leaves anything out.
  CHECK(kept == 1);
}

void TestCopyMadeOnce() {
  // A frozen background or a portrait, copied from the world while its draws were left out.
  constexpr MemoryRange kOnce = MakeRange(0x18000000, 0x384000);
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  game.Draw(kGlow);
  omission.Copied(kGlow, kAll, kOnce);
  game.allowed = false;
  game.World();
  game.End();
  // Time does not repair it. After a few frames no good one is coming either.
  for (u32 i = 0; i < 200; ++i) {
    game.World();
    game.now += 25ms;
    CHECK(!game.End().frame.partial || i < Omission::kSettleFrames);
    const auto doubt = GetDoubt(omission, kOnce);
    CHECK(doubt && doubt.depth == 1 && doubt.age == i + 2);
  }
  CHECK(!game.coverage.Guarded());
  // The HUD of a visit goes on without it. The guest image would lack it, but nobody sees that one.
  game.World();
  CHECK(!game.Sample(kMain, kOnce, true) && !omission.IsMarked(kMain, kAll));
  omission.Copied(kMain, kAll, kFront);
  auto end = game.End();
  CHECK(end.frame.partial && !end.frame.layer_lost);
  CHECK(omission.GetVisit().stop == OmitStop::kLostCopy);
  CHECK(game.PaintGuest() == Action::kKeep);
  // A draw of the world has to be recorded there, as the HUD may use what it draws.
  CHECK(game.Sample(kMain, kOnce) && omission.IsMarked(kMain, kAll));
  omission.Copied(kMain, kAll, kFront);
  // It counts for as long as the front buffer is not drawn again.
  for (u32 i = 0; i < 20; ++i) CHECK(game.End(0).frame.partial);
  game.World();
  CHECK(!game.End(0).frame.partial && game.PaintGuest() == Action::kShow);
  // New data of the CPU over a part of it, and then over all.
  const auto intact = [&](MemoryRange range) { return range.begin >= kOnce.begin + 0x10000; };
  CHECK(!omission.Reads({kOnce.begin, kOnce.begin + 0x10000}, intact));
  CHECK(omission.Reads(MemoryRange{kOnce.begin + 0x10000, kOnce.end}, intact));
  omission.Prune([](MemoryRange) { return true; });
  CHECK(omission.HasCopies());
  omission.Prune([](MemoryRange) { return false; });
  CHECK(!omission.HasCopies() && !omission.IsFollowing());
}

void TestScreenAfterVisit() {
  // A menu or the results, over a background that was copied once while the world was left out.
  constexpr MemoryRange kOnce = MakeRange(0x18000000, 0x384000);
  for (const bool ui : {false, true}) {
    Game game;
    game.Cover();
    game.Draw(kGlow);
    game.omission.Copied(kGlow, kAll, kOnce);
    game.Draw(kMain);
    game.omission.Copied(kMain, kAll, kFront);
    game.End(0);
    u32 kept = 0;
    for (; game.PaintGuest() == Action::kKeep; ++kept) {
      CHECK(kept < PartialHold::kImages);
      game.omission.Clear(kMain, kAll);
      game.Sample(kMain, kOnce, ui);
      game.omission.Copied(kMain, kAll, kFront);
      game.now += 25ms;
      game.End(0);
    }
    // The last image stays for a second, and then the screen shows without the background.
    CHECK(!game.newest_partial && kept == Omission::kGoneFrames + 1);
    CHECK(game.omission.GetVisit().stop == OmitStop::kLostCopy);
    for (u32 i = 0; i < 200; ++i) {
      CHECK(!game.Sample(kMain, kOnce, ui) && !game.End(0).frame.partial);
      CHECK(game.PaintGuest() == Action::kShow);
    }
    CHECK(!game.coverage.Guarded());
  }
}

void TestOldPictureInTheHud() {
  // The minimap is made again in every frame, and one of its draws samples a copy that is not. That
  // draw is HUD, or belongs to a small world of its own.
  constexpr MemoryRange kOnce = MakeRange(0x18000000, 0x40000);
  for (const bool ui : {true, false}) {
    Game game;
    game.Cover();
    game.Draw(kGlow);
    game.omission.Copied(kGlow, kAll, kOnce);
    u32 lost = 0, minimaps = 0;
    for (u32 i = 0; i < 400; ++i) {
      game.omission.Clear(kMinimap, kAll);
      if (ui || game.Draw(kMinimap)) game.Sample(kMinimap, kOnce, ui);
      game.omission.Copied(kMinimap, kAll, kMinimapCopy);
      game.World();
      const bool minimap = game.Sample(kMain, kMinimapCopy, true);
      game.Paint(3);
      const auto end = game.End();
      CHECK(!lost || i == lost || !end.frame.layer_lost);
      if (end.frame.layer_lost) lost = i + 1;
      minimaps += minimap && !end.frame.layer_lost;
    }
    // A few frames, while a good copy may still come. Then all the rest of the HUD is there. What
    // the HUD draws itself is only missing that draw, and the other minimap cannot be shown.
    CHECK(lost == Omission::kSettleFrames + 1 && minimaps == (ui ? 400 - lost : 0));
  }
}

void TestAreas() {
  constexpr Area kLeft{0, 0, 640, 720}, kRight{640, 0, 1280, 720}, kSmall{0, 0, 512, 512};
  constexpr MemoryRange kOther = MakeRange(0x18000000, 0x40000);
  Game game;
  Omission& omission = game.omission;
  game.Cover();
  // A clear of a part leaves the rest, and what is copied from that part is good.
  game.Draw(kMain);
  omission.Clear(kMain, kSmall);
  CHECK(omission.IsMarked(kMain, kAll) && omission.IsMarked(kMain, kLeft));
  CHECK(!omission.IsMarked(kMain, kSmall));
  omission.Copied(kMain, kSmall, kMinimapCopy);
  CHECK(!Reads(omission, kMinimapCopy));
  game.Draw(kMain);
  CHECK(omission.IsMarked(kMain, kSmall));
  omission.Clear(kMain, kAll);
  CHECK(!omission.IsMarked(kMain, kAll));
  // Draws in one part do not spoil the other one, nor needs the clear to reach there.
  omission.Mark(kMain, kLeft);
  CHECK(!omission.IsMarked(kMain, kRight) && omission.IsMarked(kMain, kAll));
  omission.Mark(kMain, {});
  omission.Clear(kMain, {});
  CHECK(omission.IsMarked(kMain, kLeft));
  omission.Clear(kMain, kLeft);
  CHECK(!omission.IsMarked(kMain, kAll));
  // A copy with holes repairs only the same one of before, and is followed like any other.
  game.Draw(kShadow);
  omission.Copied(kShadow, kAll, kOther, false);
  omission.Copied(kMain, kSmall, {kOther.begin - 0x1000, kOther.end}, false);
  CHECK(Reads(omission, kOther));
  omission.Copied(kMain, kSmall, kOther, false);
  CHECK(!Reads(omission, kOther));
}

void TestLongLoad() {
  // The visit ends with an incomplete image, and then the guest swaps nothing for a long time. The
  // display is painted again every 100 ms all the same.
  Game game;
  game.Cover();
  game.World();
  game.End(0);
  for (u32 i = 0; i < 300; ++i) {
    CHECK(game.PaintGuest() == Action::kKeep);
    game.now += 100ms;
  }
  // Nor does the first new image that is still incomplete end it.
  game.fresh = true;
  CHECK(game.PaintGuest() == Action::kKeep);
  game.World();
  game.End(0);
  CHECK(game.PaintGuest() == Action::kShow);
}

void TestLeftovers() {
  // The glow is never cleared, and the water samples the frame before.
  Game game;
  const auto world = [&] {
    if (game.Draw(kMain)) {
      game.Sample(kMain, kWorldCopy);
      // Many passes in one frame do not use the doubt up.
      for (u32 i = 0; i < 10 && Reads(game.omission, kWorldCopy); ++i) {
        game.omission.Copied(kMain, kAll, kMinimapCopy);
        game.Sample(kGlow, kMinimapCopy);
        CHECK(game.omission.IsMarked(kGlow, kAll));
      }
    }
    game.Draw(kGlow);
    game.omission.Copied(kMain, kAll, kWorldCopy);
    game.omission.Copied(kMain, kAll, kFront);
  };
  game.Cover();
  world();
  game.coverage.Lost();
  CHECK(game.End(0).frame.partial);
  u32 partial = 0;
  for (; partial < 20; ++partial) {
    world();
    if (!game.End(0).frame.partial) break;
  }
  // The doubt would never end by itself.
  CHECK(partial == Omission::kSettleFrames);
  CHECK(!game.coverage.Guarded() && !game.omission.IsFollowing());

  // Nor is what such a surface lacks any older than the frame, while draws are left out.
  game.Cover();
  for (u32 i = 0; i < 20; ++i) {
    game.Draw(kGlow);
    game.Paint(3);
    game.End();
    CHECK(game.omission.IsActive());
  }
  game.omission.Copied(kGlow, kAll, kMinimapCopy);
  CHECK(Reads(game.omission, kMinimapCopy) && !GetDoubt(game.omission, kMinimapCopy).age);
  game.omission.Copied(kMain, kAll, kMinimapCopy);

  // Swaps without draws show the last front buffer again, however many there are.
  game.Cover();
  world();
  game.coverage.Lost();
  game.End(0);
  for (u32 i = 0; i < 20; ++i) CHECK(game.End(0).frame.partial && game.coverage.Guarded());
  game.omission.Copied(kMain, kAll, kFront);
  CHECK(!game.End(0).frame.partial && !game.coverage.Guarded());
}

void TestPause() {
  Game game;
  game.Cover();
  game.World();
  // A paused game goes on painting the scene.
  game.Paint(300);
  game.End();
  CHECK(game.omission.IsActive());
  // A hidden window, or a hitch: the visit goes on, and the scene does not reach the display. A
  // frame that has left something out goes on like that, and any other one is complete.
  game.Draw(kMain);
  game.now += 100ms;
  CHECK(!game.Draw(kMain));
  game.World();
  CHECK(game.End().frame.partial && !game.omission.IsActive());
  game.World();
  CHECK(!game.End().frame.partial);
  game.Cover();
  game.now += 100ms;
  game.World();
  CHECK(!game.End().frame.partial && !game.omission.IsActive());
  // Back again, after as many images as at the start.
  game.Paint(Coverage::kImages - 1);
  game.End();
  CHECK(!game.omission.IsActive());
  game.Paint();
  game.End();
  CHECK(game.omission.IsActive());
  // One paint that fails is enough.
  game.coverage.Lost();
  game.End();
  CHECK(!game.omission.IsActive());
}

// While leaving a visit, a skipped pipeline must not turn a one-off copy into valid pixels.
void TestPendingDrawAtExit() {
  Game game;
  auto& omission = game.omission;
  game.Cover();
  game.World();
  game.End(0);
  CHECK(!omission.IsActive() && omission.IsSettling());
  for (u32 i = 0; i < Omission::kSettleFrames; ++i) {
    omission.Clear(kMain, kAll);
    omission.PendingDraw(kMain, kAll);
    omission.Copied(kMain, kAll, kWorldCopy);
    CHECK(Reads(omission, kWorldCopy));
    CHECK(game.End(0).frame.partial);
    CHECK(omission.IsSettling());
  }
  omission.Clear(kMain, kAll);
  omission.Copied(kMain, kAll, kWorldCopy);
  CHECK(!Reads(omission, kWorldCopy));
  omission.Copied(kMain, kAll, kFront);
  for (u32 i = 0; i < Omission::kSettleFrames; ++i) game.End(0);
  CHECK(!omission.IsSettling() && !omission.IsFollowing());
  omission.PendingDraw(kMain, kAll);
  CHECK(!omission.IsMarked(kMain, kAll));
}

// Do not run a second renderer for half a second every time a movie or mission takes over.
void TestPromptHandoff() {
  Game game;
  game.Paint();
  game.End();
  CHECK(!game.omission.IsActive());
  game.Paint();
  game.End();
  CHECK(game.omission.IsActive() && game.coverage.Guarded());
  game.coverage.Lost();
  CHECK(game.Draw(kMain));
}

void TestPartialImage() {
  PartialHold hold;
  CHECK(hold.Decide(false, true, kStart) == Action::kShow);
  // It takes many images and a long time. Never the incomplete one, however long it takes.
  for (u32 i = 1; i < PartialHold::kImages; ++i) {
    CHECK(hold.Decide(true, true, kStart + 1min) == Action::kKeep);
  }
  CHECK(hold.Decide(true, false, kStart + 2min) == Action::kKeep);
  CHECK(hold.Decide(true, true, kStart + 2min) == Action::kBlack);
  CHECK(hold.Decide(true, false, kStart + 3min) == Action::kBlack);
  CHECK(hold.Decide(false, true, kStart + 3min) == Action::kShow);
  for (u32 i = 0; i < 2 * PartialHold::kImages; ++i) {
    CHECK(hold.Decide(true, true, kStart + 4min) == Action::kKeep);
  }
  CHECK(hold.Decide(true, false, kStart + 4min + PartialHold::kLimit) == Action::kBlack);
  hold.Reset();
  CHECK(hold.Decide(true, true, kStart + 5min) == Action::kKeep);
}

}  // namespace

int main() {
  TestCoverage();
  TestMovieOutput();
  TestDrawAfterMovie();
  TestCampaignDraw();
  TestOmit();
  TestRanges();
  TestFullLists();
  TestStatusPortrait();
  TestUiReadsTheWorld();
  TestTransientUiReadRecovery();
  TestUiRecoveryRequiresCleanCoveredFrames();
  TestUiRecoveryWindowExpires();
  TestExitToTitle();
  TestLostCopy();
  TestVisits();
  TestExit();
  TestExitDuringPaint();
  TestCopyMadeOnce();
  TestScreenAfterVisit();
  TestOldPictureInTheHud();
  TestAreas();
  TestLongLoad();
  TestLeftovers();
  TestPause();
  TestPromptHandoff();
  TestPendingDrawAtExit();
  TestPartialImage();
  std::puts("guest omission: ok");
}
