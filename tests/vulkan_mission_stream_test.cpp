#include "fps60/mission_stream.h"
#include "fps60/mission_billboard.h"
#include "fps60/mission_effect_classes.h"
#include "fps60/mission_atmosphere.h"
#include "fps60/mission_ground.h"
#include "fps60/mission_screen_history.h"
#include "../src/render/vulkan_scene/extras.h"
#include "../src/render/vulkan_scene/scene_queue.h"

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace n3::mission;

namespace {
// Guest words by address. Physical memory is the identity.
struct Words : std::map<std::uint64_t, std::uint32_t> {
    bool Word(std::uint64_t address, std::uint32_t& out) const {
        const auto it = find(address);
        if (it == end()) return false;
        out = it->second;
        return true;
    }
    std::uint32_t Physical(std::uint32_t address) const { return address; }
    std::uint32_t put(std::uint32_t last, std::initializer_list<std::uint32_t> words) {
        for (auto word : words) (*this)[last += 4] = word;
        return last;
    }
};

// The ring segment may close anywhere between the packets of a world resolve.
bool history_commits() {
    namespace history = screen_history;
    constexpr std::uint32_t device = 0x1000, old = 0x20000, next = 0x20800, bin_end = old + 256;
    constexpr history::PushWindow before{old, old + 512};
    const auto draw = {0x00054800u, 3u, 0x1000001Au, 0u, 0u, 0u, 0u, 0x00025000u, 0u, 0u, 0u, 0xC0003601u, 0x00030088u};
    const auto result = [&](Words& words, std::uint32_t cursor, std::uint32_t segment) {
        words[device] = cursor;
        words[device + 8] = segment + 512;
        words[device + 14028] = segment;
        return history::CommittedDraw(words, device, bin_end, before);
    };
    using enum history::Fault;
    bool ok = true;
    for (const bool extra : {false, true}) {
        Words same;
        auto last = extra ? same.put(bin_end, {0x2003u, 7u}) : bin_end;
        last = same.put(last, draw);
        ok &= result(same, last, old) == none;                  // One segment.
        ok &= result(same, next - 4, next) == none;             // Closed after the draw.
        ok &= result(same, last, last - 3) != none;             // Reopened over the draw.
        same[last] = 0;
        ok &= result(same, next - 4, next) != none;             // Another initiator.
        Words split;
        if (extra) split.put(bin_end, {0x2003u, 7u});
        last = split.put(next - 4, draw);
        ok &= result(split, last, next) == none;                // Closed before the draw.
        ok &= result(split, split.put(last, draw), next) != none;
        ok &= result(split, next - 4, next) != none;            // No draw anywhere.
    }
    return ok;
}

// Guest memory for the readers of mission_extras.h, filled word by word.
struct Guest {
    std::map<std::uint64_t, std::uint32_t> words;

    bool Word(std::uint64_t address, std::uint32_t& out) const {
        const auto it = words.find(address);
        if (it == words.end()) return false;
        out = it->second;
        return true;
    }
    bool Copy(std::uint64_t address, void* out, std::size_t size) const {
        auto* bytes = static_cast<std::uint8_t*>(out);
        for (std::size_t i = 0; i < size; ++i) {
            std::uint32_t word;
            if (!Word((address + i) & ~3ull, word)) return false;
            bytes[i] = static_cast<std::uint8_t>(word >> (24 - 8 * ((address + i) & 3)));
        }
        return true;
    }
    void zero(std::uint32_t address, std::uint32_t size) {
        for (std::uint32_t i = 0; i < size; i += 4) words[address + i] = 0;
    }
    void put(std::uint32_t address, std::initializer_list<std::uint32_t> list) {
        for (const auto word : list) words[address] = word, address += 4;
    }
    void real(std::uint32_t address, std::initializer_list<float> list) {
        for (const auto value : list) words[address] = std::bit_cast<std::uint32_t>(value), address += 4;
    }
    void text(std::uint32_t address, std::string_view text) {
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const auto c = i < text.size() ? static_cast<std::uint8_t>(text[i]) : 0u;
            words[(address + i) & ~3ull] |= std::uint32_t{c} << (24 - 8 * ((address + i) & 3));
        }
    }
};

void check(bool ok, int line = __builtin_LINE()) {
    if (ok) return;
    std::fprintf(stderr, "failed at line %d\n", line);
    std::abort();
}
bool near(float a, float b, float slack = 1e-3f) { return std::abs(a - b) <= slack; }

// The light of the map turns in some movies. Its third row points away from it.
void movie_light() {
    namespace air = detail::atmosphere_detail;
    constexpr std::uint32_t table = 0x9000, light = 0xA000, id = 12;
    Guest guest;
    UnitStep step{};
    step.objects = {.table = table, .count = id + 1};
    step.step.bank = 1;
    guest.zero(light, 280);
    guest.put(air::kMissionLight, {id});
    guest.put(table + 4 * id, {light});
    guest.put(light + 8, {id, air::kLightType});
    guest.real(light + 16 + 64 + 32, {-.6f, -.8f, 0.f});
    const auto read = air::ReadLight(guest, step);
    check(read && read->axis);
    Atmosphere now{}, held{};
    air::AcceptSun(*read->axis, now);
    check(now.sun_valid && near(now.sun[0], .6f) && near(now.sun[1], .8f) && near(now.sun[2], 0.f));
    air::AcceptSun({}, held);
    air::AcceptSun({0x7FC00000u, 0, 0}, held);
    check(!held.sun_valid);
    detail::HoldAtmosphere(now, held);
    check(held.sun_valid && held.sun == now.sun);
}

struct Battlefield {
    static constexpr std::uint32_t manager = 0x10000, guide = 0x11000, layer = 0x12000, arrow = 0x13000,
                                   graphic = 0x14000, objects = 0x15000, squads = 0x16000, actors = 0x18000,
                                   lists = 0x40000, data = 0x50000, kTargetArrow = 7;
    Guest guest;
    detail::Scene scene{.map = 1, .manager = manager, .simulation = 1, .loaded = 1};
    std::unique_ptr<UnitStep> units = std::make_unique<UnitStep>();
    std::unique_ptr<Extras> extras = std::make_unique<Extras>();
    std::uint32_t members{};

    static constexpr std::uint32_t actor(std::uint32_t i) { return 0x20000 + 0x800 * i; }
    static constexpr std::uint32_t squad(std::uint32_t i) { return 0x60000 + 0x200 * i; }

    Battlefield() {
        guest.put(detail::ground_detail::kLayers + 36, {2});
        guest.put(detail::ground_detail::kLayers + 60 + 8, {layer});
        guest.zero(layer, 32);
        guest.put(layer, {detail::ground_detail::kLayerVtable, 0, 0x01000000});
        guest.put(layer + 20, {arrow});
        phase(3, 0);
        guest.put(manager + 108, {guide});
        guest.zero(guide, 48);
        guest.put(detail::kActorTable + 12, {actors, actors + 12 * 32});
        guest.put(detail::kSquadTable + 12, {squads, squads + 12 * 8});
        guest.zero(actors, 12 * 32);
        guest.zero(squads, 12 * 8);
        guest.zero(data, 512);
        guest.put(data + 340, {38});
        for (std::uint32_t i = 0; i < 5; ++i) {
            guest.zero(squad(i), 512);
            guest.put(squads + 12 * i, {0x70000 + i, squad(i)});
            guest.put(squad(i) + 44, {0x01000000});
        }
        // Three living soldiers and a dead one in each guard, two in the enemy squad.
        fill(0, 4);
        fill(1, 4);
        fill(2, 2);
        guest.put(actor(3) + 716, {0x01000000});
        guest.put(actor(7) + 716, {0x01000000});
        select(0, 0);
        select(1, 1);

        guest.zero(arrow, 256);
        guest.put(arrow, {detail::ground_detail::kArrowVtable});
        guest.put(arrow + 28, {kTargetArrow});
        guest.put(arrow + 112, {0x01000000});
        guest.zero(objects, 64);
        guest.put(objects + 4 * kTargetArrow, {graphic});
        guest.zero(graphic, 512);
        guest.put(graphic + 8, {kTargetArrow});
        guest.real(graphic + 16 + 64, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 500, 340, -20, 1});
        units->ready = true;
        units->step.bank = 1;
        units->objects = {objects, 16};
        units->published.Add(kTargetArrow);
    }
    void phase(std::uint32_t phase, std::uint32_t mode) {
        guest.put(detail::ground_detail::kPhase, {phase});
        guest.put(detail::ground_detail::kPhase + 40, {mode});
    }
    void fill(std::uint32_t i, std::uint32_t count) {
        guest.put(squad(i) + 280, {count, lists + 0x100 * i});
        for (std::uint32_t k = 0; k < count; ++k, ++members) {
            const auto handle = 0x50000 + members;
            guest.zero(actor(members), 0x800);
            guest.put(actor(members), {0x8000});
            guest.put(0x8000 + 116, {0x8209E590});
            guest.put(actor(members) + 160, {0x01000000});
            guest.put(actor(members) + 308, {data});
            guest.real(actor(members) + 664, {100.f});
            guest.real(actor(members) + 80, {100.f * float(members), 0, 7.f});
            guest.put(actors + 12 * members, {handle, actor(members), 1});
            guest.put(lists + 0x100 * i + 12 * k, {handle, actor(members), 0});
        }
    }
    void select(std::uint32_t entry, std::uint32_t i) {
        guest.put(guide + 12 * entry, {0x70000 + i, squad(i)});
    }
    const Extras& read() {
        extras->clear();
        detail::ReadGround(guest, *units, scene, *extras);
        return *extras;
    }
};

void ground_marks() {
    Battlefield field;
    const auto rings = [&] { return field.read().marks.count; };
    const auto& out = *field.extras;
    check(rings() == 6 && !out.marks.targets && !out.faults.ground);
    check(out.marks.list[1].x == 100.f && out.marks.list[1].z == 7.f && out.marks.list[1].radius == 38.f &&
          out.marks.list[1].handle == 0x50001);
    check(out.arrow.on && out.arrow.root[12] == 500.f && out.arrow.root[13] == 340.f);
    // The squad under the sight goes first, and never when it is a guard.
    field.select(2, 2);
    check(rings() == 8 && out.marks.targets == 2 && out.marks.list[0].x == 800.f);
    field.select(2, 1);
    check(rings() == 6 && !out.marks.targets);
    field.guest.put(Battlefield::squad(0) + 44, {0});
    check(rings() == 3);
    // A guard whose soldiers have no health left has no rings either.
    for (std::uint32_t i = 4; i < 7; ++i) field.guest.real(Battlefield::actor(i) + 664, {.5f});
    check(rings() == 0 && !out.faults.ground);
    field.guest.put(Battlefield::squad(0) + 44, {0x01000000});
    check(rings() == 3);
    field.guest.put(Battlefield::actor(1) + 160, {0});
    check(rings() == 2);
    // A reused handle is another soldier.
    field.guest.put(Battlefield::actors, {0x90000});
    check(rings() == 1);
    for (const auto& [phase, mode] : {std::pair{5u, 0u}, std::pair{6u, 0u}, std::pair{0u, 14u}}) {
        field.phase(phase, mode);
        check(rings() == 0 && !out.arrow.on && !out.faults.ground);
    }
    field.phase(0, 13);
    check(rings() == 1);
    // Nobody submitted the arrow in this step, or its bank cannot be read.
    field.units->published = {};
    check(!field.read().arrow.on && !out.faults.arrow);
    field.units->published.Add(Battlefield::kTargetArrow);
    field.guest.words.erase(Battlefield::graphic + 16 + 64);
    check(!field.read().arrow.on && out.faults.arrow == 1 && out.marks.count == 1);
    field.guest.words.erase(Battlefield::squad(1) + 280);
    check(rings() == 0 && out.faults.ground == 1);
}

struct Effects {
    static constexpr std::uint32_t manager = 0x10000, table = 0x11000, now = 1000;
    Guest guest;
    std::uint32_t slots{};
    std::unique_ptr<UnitStep> units = std::make_unique<UnitStep>();
    std::unique_ptr<World> world = std::make_unique<World>(), last = std::make_unique<World>();

    static constexpr std::uint32_t object(std::uint32_t i) { return 0x100000 + 0x1000 * i; }

    Effects() {
        guest.put(detail::screen_detail::kEffectManager, {manager});
        guest.put(detail::screen_detail::kEffectTick, {now});
        guest.put(manager + 4, {table});
        guest.put(manager + 136, {0});
        world->extras.clear();
        last->extras.clear();
    }
    std::uint32_t add(std::uint32_t vtable, std::uint32_t priority = 1) {
        const auto at = object(slots);
        guest.zero(at, 0x1000);
        guest.put(at, {vtable, priority, 1, 2});
        guest.put(table + 4 * slots, {at});
        guest.put(manager + 136, {++slots});
        return at;
    }
    // As 820C43B8 leaves it after `count` steps along X.
    std::uint32_t trail(std::uint32_t count, std::uint32_t capacity, std::uint32_t oldest, float from = 0.f) {
        const auto at = add(0x8204F410);
        const auto places = at + 0x400, ways = at + 0x800;
        guest.real(at + 24, {8.f, 25.f});
        guest.put(at + 44, {now - count});
        guest.put(at + 64, {count, ways, places});
        guest.text(at + 80, "effect\\arrowline.dds");
        guest.put(at + 208, {0, 6, 7});
        guest.real(at + 220, {30.f, 1.f});
        guest.real(at + 292, {static_cast<float>(capacity)});
        guest.put(at + 300, {oldest, (oldest + count - 1) % count, now});
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto slot = 12 * ((oldest + i) % count);
            guest.real(places + slot, {from + 20.f * float(i), 50.f, 0.f});
            guest.real(ways + slot, {20.f, 0.f, 0.f});
        }
        return at;
    }
    const Extras& read() {
        world->extras.clear();
        detail::ReadEffectClasses(guest, *units, detail::Step{1, 1, 1, 1, 1}, last.get(), world->extras);
        return world->extras;
    }
};

void line_trails() {
    Effects effects;
    const auto at = effects.trail(20, 20, 3);
    const auto& out = effects.read();
    const auto& line = out.lines.list[0];
    check(out.lines.count == 1 && out.lines.used == 20 && !out.faults.lines && !out.unknown_classes);
    check(line.kind == LineKind::trail && name_of(line.texture) == "ARROWLINE.DDS" && line.width == 8.f &&
          line.step == 25.f && line.blend == StripBlend{} && line.stamp == Effects::now);
    for (std::uint32_t i = 0; i < 20; ++i) check(out.lines.points[i].position[0] == 20.f * float(i));
    // It was born 20 steps ago and has room for as many.
    check(line.life == 20.f);
    // Left alone for five steps it has lost as many.
    effects.guest.put(at + 308, {Effects::now - 5});
    check(effects.read().lines.list[0].life == 15.f && line.pushed == Effects::now - 5);
    effects.guest.put(at + 308, {Effects::now - 20});
    check(!effects.read().lines.count && !out.faults.lines);
    effects.guest.put(at + 308, {Effects::now});

    // Another ribbon whose points cannot be read leaves the first one alone.
    const auto broken = effects.trail(4, 40, 0);
    effects.guest.words.erase(broken + 0x400);
    check(effects.read().lines.count == 1 && out.faults.lines == 1);
    effects.guest.put(broken + 8, {3});  // Retired.
    check(effects.read().lines.count == 1 && !out.faults.lines);

    // The orb: a volume, additive.
    const auto orb = effects.trail(2, 40, 0);
    effects.guest.put(orb + 48, {0x01000000});
    effects.guest.put(orb + 216, {1});
    effects.guest.real(orb + 220, {60.f});
    check(effects.read().lines.count == 2 && out.lines.list[1].animated && out.lines.list[1].period == 60.f &&
          out.lines.list[1].blend.target == 1 && out.lines.list[1].first == 20);

    // Class 13 keeps the last strip that was queued in the bank of the step.
    const auto batch = effects.add(0x8204F3EC, 2);
    effects.guest.put(batch + 16, {12});
    effects.guest.real(batch + 24, {30.f, 50.f});
    effects.guest.put(batch + 48, {0x00000100});
    effects.guest.text(batch + 80, "Trail.dds");
    effects.guest.put(batch + 212, {6, 7});
    effects.guest.real(batch + 224, {1.f});
    effects.guest.put(batch + 280, {batch + 0x400, batch + 0x408});
    effects.guest.put(batch + 0x400, {batch + 0x500, batch + 0x510});
    effects.guest.put(batch + 0x510, {3, batch + 0x600});
    effects.guest.real(batch + 0x600, {0, 0, 0, 0, 10, 0, 0, 20, 0});
    check(effects.read().lines.count == 3);
    const auto& strip = out.lines.list[2];
    check(strip.kind == LineKind::batch && strip.normalized && strip.count == 3 && strip.capacity == 12 &&
          strip.priority == 2 && out.lines.points[strip.first + 2].position[1] == 20.f && !out.faults.lines);

    // The table itself is gone: no element, one fault, and the world goes on.
    effects.guest.words.erase(Effects::manager + 136);
    check(!effects.read().lines.count && out.faults.lines == 1);
}

// 8209C788 on a swing of any actor, and 82217CA8 with 82216D18 on the other side.
void blade_trails() {
    constexpr std::uint32_t far = 0x900000, queue = far + 144500 + 16, points = 0x980000;
    Effects effects;
    auto& guest = effects.guest;
    guest.put(Effects::table, {far});
    guest.put(Effects::manager + 136, {1});
    guest.put(far, {0x8204FA48, 1, 0, 2});  // Nobody has drawn its first point yet.
    guest.real(far + 388, {10});
    guest.put(far + 392, {0, UINT32_MAX, UINT32_MAX, 0, 0, 0});
    guest.real(far + 416, {1000});
    guest.put(far + 464, {7, 8});
    guest.put(far + 0x20000 + 13412, {0, 1, 1});
    guest.put(1 + detail::kTrailTextureOffset + 28, {0x970000});
    guest.put(0x970008, {0x970100});
    guest.zero(0x970100, 64);
    guest.text(0x970100, "effect\\FX0080_SwordTrail_X_01.dds");
    guest.put(1 + detail::kTrailTextureOffset + 32, {0x970010});
    guest.put(0x970018, {0x970200});
    guest.zero(0x970200, 64);
    guest.text(0x970200, "effect\\FX0080_SwordTrail_X_Normals.dds");
    const auto swing = [&](std::uint32_t tick, bool emits) {
        guest.put(detail::screen_detail::kEffectTick, {tick});
        const float x = 20.f * float(tick - 1000);
        guest.real(points, {x, 0, 0, x, 50, 0, x + 20, 0, 0, x + 20, 50, 0});
        guest.put(queue, {points, emits ? points + 48 : points});
        std::swap(effects.world, effects.last);
        return effects.read();
    };
    auto out = std::make_unique<Extras>(swing(1000, true));
    check(out->blades.count == 1 && out->blades.list[0].count == 1 && !out->unknown_classes && !out->faults.blades);
    *out = swing(1001, true);
    const auto& blade = out->blades.list[0];
    check(blade.count == 2 && blade.start == 1000 && blade.life == 10.f && blade.blend == StripBlend{0, 1, 1} &&
          name_of(blade.texture) == "FX0080_SWORDTRAIL_X_01.DDS" &&
          name_of(blade.normals) == "FX0080_SWORDTRAIL_X_NORMALS.DDS" && blade.points[1].tick == 1001 &&
          blade.points[1].tip[0] == 20.f && blade.points[1].next_tip[0] == 40.f);
    *out = swing(1002, true);

    // Halfway to the third point, and once it stops emitting.
    const auto drawn = [&](std::uint32_t part) {
        auto extras = std::make_unique<n3::vk_scene::Extras>();
        extras->assemble(*effects.last, *effects.world, {.numerator = part, .denominator = 4}, {1, 0, 0}, {0, 1, 0}, 1.f);
        return extras;
    };
    const auto half = drawn(2);
    check(half->ribbons().size() == 1 && half->ribbons()[0].blade);
    const auto& run = half->ribbons()[0];
    const auto& oldest = half->sections()[run.first];
    const auto& head = half->sections()[run.first + run.count - 1];
    check(near(head.position[0], 30.f, .3f) && head.age == 0.f && near(head.tangent[1], 50.f) &&
          near(oldest.position[0], 0.f) && near(oldest.age, 1.f) && near(run.alpha, .5f) &&
          near(run.ripple[0], 1.f) && near(run.ripple[1], 0.f));
    for (std::uint32_t tick = 1003; tick <= 1010; ++tick) *out = swing(tick, false);
    check(out->blades.count == 1 && blade.count == 3);
    check(near(drawn(0)->ribbons()[0].alpha, 2.f / 3));
    *out = swing(1011, false);
    const auto fading = drawn(4);
    // One step of the ten is left: the piece next to the last point.
    check(fading->ribbons().size() == 1 && near(fading->sections()[0].position[0], 20.f, .3f) &&
          near(fading->ribbons()[0].alpha, 1.f / 3));
    *out = swing(1013, false);
    check(!out->blades.count && !out->faults.blades);

    // Another swing never joins the previous one.
    *out = swing(1014, true);
    guest.real(far + 416, {1015});
    *out = swing(1015, true);
    check(out->blades.count == 1 && blade.count == 1);
    guest.put(queue, {points, points + 20});
    check(effects.read().faults.blades == 1);
}

void other_effects() {
    Effects effects;
    const auto sprites = effects.add(0x8204F434);
    effects.guest.text(sprites + 20, "Soultwinkle.dds");
    effects.guest.put(sprites + 172, {0, 6, 1});
    effects.guest.real(sprites + 188, {40.f, 1.f});
    effects.guest.real(sprites + 1400, {.5f});
    effects.guest.put(sprites + 1456, {sprites + 0x800, sprites + 0x818});
    effects.guest.real(sprites + 0x800, {1, 2, 3, 4, 5, 6});

    const auto flare = effects.add(0x8204F2A4, 2);
    effects.guest.real(flare + 28, {0, 3, 4});
    effects.guest.put(flare + 48, {9});

    const auto stones = effects.add(0x8204F024);
    effects.guest.real(stones + 16, {100, 20, 300, 1, 0, 0, 0, 1});
    effects.guest.put(stones + 48, {1});
    effects.guest.real(stones + 52, {500, 5000});
    effects.guest.put(stones + 60, {50, 100});
    effects.guest.real(stones + 80, {-60, -70});
    for (const auto at : {stones + 112, stones + 140}) {
        effects.guest.put(at, {10, static_cast<std::uint32_t>(-50)});
        effects.guest.real(at + 8, {20, 4});
    }

    const auto sparks = effects.add(0x8204FB30);
    effects.guest.put(sparks + 16, {5, 6});
    effects.guest.real(sparks + 36, {221});
    // Its two graphic objects, and the pose that the camera asked of the first one.
    constexpr std::uint32_t objects = 0x180000, points = 0x181000, solid = 0x182000, palette = 0x183000;
    effects.guest.put(objects + 20, {points, solid});
    for (const auto graphic : {points, solid}) {
        effects.guest.zero(graphic, 0x200);
        effects.guest.put(graphic + 8, {graphic == points ? 5u : 6u});
        effects.guest.real(graphic + 80, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 10, 20, graphic == points ? 380.f : 30.f, 1});
    }
    effects.guest.put(points + 220, {0x186000});
    effects.guest.put(0x18600C, {SparkCloud::kJoints});
    effects.guest.put(points + 380, {palette});
    for (std::uint32_t j = 0; j < SparkCloud::kJoints; ++j)
        effects.guest.real(palette + 64 * j, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, float(j), 0, 0, 1});
    effects.units->ready = true;
    effects.units->step.bank = 1;
    effects.units->objects = {.table = objects, .count = 7};
    for (const auto id : {5u, 6u}) effects.units->published.Add(id);
    effects.units->posed.Add(5);

    // The two liquids: a sheet of 3 x 3 points, and one that is not drawn.
    const auto liquid = effects.add(0x8204FB0C, 2);
    effects.guest.put(liquid + 16, {0x01000000});
    effects.guest.put(liquid + 96, {liquid + 0x400});
    effects.guest.put(liquid + 256, {0x01000000});
    effects.guest.real(liquid + 268, {50, 12});
    effects.guest.put(liquid + 300, {3, 3, 9, 8});
    for (std::uint32_t i = 0; i < 9; ++i) effects.guest.real(liquid + 0x400 + 48 * i, {float(i % 3), 7, float(i / 3)});
    effects.add(0x8204FB0C);

    const auto shafts = effects.add(0x8204F344);
    effects.guest.put(shafts + 60, {shafts + 0x400, shafts + 0x400 + 2 * 1104});
    for (std::uint32_t tree = 0; tree < 2; ++tree) {
        const auto at = shafts + 0x400 + 1104 * tree;
        effects.guest.put(at, {1, 3});
        effects.guest.real(at + 96, {900, 1, 60});
        effects.guest.real(at + 416, {0, -1, 0});
        effects.guest.real(at + 736, {7, 8, 9});
        effects.guest.put(at + 1088, {tree ? 0 : 0x01000000u});
    }
    effects.guest.put(0x825DB614, {0x01000000});
    effects.guest.real(0x825DB610, {.04f});
    effects.guest.zero(0x82B48570, 32 * LightShafts::kRays);
    effects.guest.zero(0x82B613F8, 4 * LightShafts::kRays);
    effects.add(0x8204F738);  // Class 5.
    effects.add(0x1234);

    const auto& out = effects.read();
    check(out.sprites.count == 1 && out.sprites.used == 2 && out.sprites.list[0].radius == 40.f &&
          out.sprites.list[0].alpha == .5f && out.sprites.points[1][2] == 6.f && !out.faults.sprites);
    check(out.flare.on && out.flare.priority == 2 && near(out.flare.sun[1], .6f) && near(out.flare.sun[2], .8f));
    check(out.stones.count == 1 && out.stones.list[0].centre[2] == 300.f && out.stones.list[0].layers[1].count == 100 &&
          out.stones.list[0].layers[0].jitter[0] == -500.f && out.stones.list[0].layers[0].lift == -60.f);
    check(out.sparks.count == 1 && out.sparks.list[0].cursor == 220.f && near(out.sparks.list[0].fade, .5f) &&
          out.sparks.list[0].solid[14] == 30.f && out.sparks.list[0].points[14] == 380.f &&
          out.sparks.list[0].palette[86][12] == 86.f && !out.faults.sparks);
    check(out.liquids.count == 1 && out.liquids.used == 9 && out.liquids.list[0].flat && out.liquids.list[0].side == 3 &&
          out.liquids.list[0].elapsed == 12.f && out.liquids.points[5] == std::array{2.f, 7.f, 1.f} && !out.faults.liquids);
    check(out.shafts.count == 1 && out.shafts.list[0].length == 900.f && out.shafts.list[0].width == 60.f &&
          out.shafts.list[0].texture == 3 && !out.shafts.rays_on && !out.faults.shafts);
    check(out.unknown_classes == (std::uint64_t{1} << 63 | 1u << 5));
    // One element that cannot be read is empty and counted. The others stay.
    effects.guest.words.erase(flare + 28);
    effects.guest.words.erase(stones + 112);
    effects.guest.words.erase(sprites + 1456);
    effects.guest.words.erase(palette + 64);
    effects.guest.put(liquid + 308, {8});
    effects.read();
    check(!out.sparks.count && out.faults.sparks == 1 && !out.liquids.count && out.faults.liquids == 1);
    effects.guest.real(palette + 64, {1});
    effects.units->posed = {};  // No camera saw it.
    effects.read();
    check(!out.sparks.count && !out.faults.sparks);
    effects.units->posed.Add(6);  // The other one.
    effects.guest.put(solid + 220, {0x186000});
    effects.guest.put(solid + 380, {palette});
    effects.read();
    check(!out.flare.on && out.faults.flare == 1 && !out.stones.count && out.faults.stones == 1 &&
          !out.sprites.count && out.faults.sprites == 1 && out.sparks.count == 1 && out.shafts.count == 1);
}

// The objects of classes 30, 9 and 17 with every word that their code writes, and
// with the rest of each record as the stack or the allocator left it.
void effects_as_written() {
    constexpr std::uint32_t junk = 0xCDCDCDCD, bytes = 1104, trees = 3;
    Effects effects;
    auto& guest = effects.guest;
    const auto fill = [&](std::uint32_t at, std::uint32_t size) {
        for (std::uint32_t i = 0; i < size; i += 4) guest.words[at + i] = junk;
    };
    // 82208F60, 822026B0 and 82203C78.
    const auto shafts = effects.add(0x8204F344);
    const auto records = shafts + 0x100;
    guest.put(shafts + 16, {5, 6, 40, 41, 42, 43, 0x9000, 1, 2});
    guest.put(shafts + 52, {0x01CDCDCD, junk, records, records + trees * bytes, records + 4 * bytes});
    guest.put(shafts + 88, {0x01CDCDCD});
    // 822038C8 for props with one or two shafts under a sun like that of PFVED, then 82202970.
    const auto tree = [&](std::uint32_t at, std::uint32_t count, float x, float z, bool seen) {
        fill(at, bytes);
        guest.put(at, {count});
        for (std::uint32_t i = 0; i < count; ++i) {
            const float way[3]{.45f - .1f * float(i), -.88f, -.15f};
            const float size = std::hypot(way[0], way[1], way[2]), length = 2500.f / (.88f / size);
            guest.put(at + 4 + 4 * i, {i % 2});
            guest.real(at + 96 + 16 * i, {length, 1.f, 55.f - float(i)});
            guest.real(at + 416 + 16 * i, {way[0] / size, way[1] / size, way[2] / size, 0.f});
            guest.real(at + 736 + 16 * i, {x - 80.f - .373f * length, 2400.f, z + 90.f});
        }
        guest.real(at + 1056, {x - 1100.f, 80.f, z, 0.f, x, 2400.f, z + 90.f, 0.f});
        guest.put(at + 1088, {seen ? 0x01CDCDCDu : 0x00CDCDCDu});
    };
    tree(records, 2, 20211.f, 4465.f, true);
    tree(records + bytes, 1, 21000.f, 9000.f, false);
    tree(records + 2 * bytes, 1, 18000.f, 5000.f, true);
    // 82587570 at boot. The table is in steps of .04, so its points pass a million.
    guest.real(0x825DB610, {.04f});
    guest.put(0x825DB614, {0x00000000});
    for (std::uint32_t i = 0; i < LightShafts::kRays; ++i) {
        const float way = i % 2 ? -1.f : 1.f;
        guest.real(0x82B48570 + 32 * i, {way * 1.25e6f, 5e5f, 6e3f, 0.f, way * 1.06e6f, 8.45e4f, 5.3e4f, 0.f});
        guest.real(0x82B613F8 + 4 * i, {1300.f + 19.f * float(i)});
    }

    // 821F9428 for an orb, and the first step of 821F9C90.
    const auto stones = effects.add(0x8204F024);
    fill(stones + 16, 200);
    guest.real(stones + 16, {20211, 300, 4465, 1, 20211, 700, 4465, 1});
    guest.put(stones + 48, {1});
    guest.real(stones + 52, {500, 5000});
    guest.put(stones + 60, {50, 100, 7, 41});
    guest.real(stones + 76, {0, -85.5f, -82.5f, 0});
    guest.put(stones + 92, {50});
    guest.real(stones + 96, {500, 14.5f, 30, 10});
    guest.put(stones + 112, {10, static_cast<std::uint32_t>(-50)});
    guest.real(stones + 120, {20, 4});
    guest.put(stones + 128, {100});
    guest.real(stones + 132, {5000, 17.5f});
    guest.put(stones + 140, {10, static_cast<std::uint32_t>(-50)});
    guest.real(stones + 148, {20, 4});

    // 82229348 for the wind orb: 80 squares, untouched blend and an opacity that starts at zero.
    const auto sprites = effects.add(0x8204F434);
    fill(sprites + 200, 1200);
    guest.zero(sprites + 20, 128);
    guest.text(sprites + 20, "WindOrbDustBillboard.dds");
    guest.put(sprites + 148, {3, 44, 7, 0, 80, 80, 0, 6, 7, 0});
    guest.real(sprites + 188, {200.f, 999.f});
    guest.put(sprites + 196, {80});
    guest.real(sprites + 1400, {0.f});
    guest.put(sprites + 1436, {junk, 0x180000, 0x180000, 0x180600, junk, 0x181000, 0x1813C0, 0x181600});
    for (std::uint32_t i = 0; i < 80; ++i) guest.real(0x181000 + 12 * i, {20211.f + float(i), 90.f, 4465.f});

    const auto& out = effects.read();
    check(!out.shafts.faults && !out.faults.shafts && !out.shafts.dropped);
    check(out.shafts.count == 3 && out.shafts.list[1].texture == 1 && out.shafts.list[1].width == 54.f &&
          out.shafts.list[2].position[2] == 5090.f && out.shafts.list[0].length > 2500.f);
    check(out.shafts.rays_on && near(out.shafts.rays[0].from[0], 50000.f, .1f) &&
          near(out.shafts.rays[1].to[0], -42400.f, .1f) && out.shafts.rays[25].width == 1775.f);
    check(out.stones.count == 1 && !out.faults.stones && out.stones.list[0].layers[1].extent == 5000.f &&
          out.stones.list[0].layers[1].lift == -82.5f && out.stones.list[0].layers[0].size[1] == 4.f);
    check(out.sprites.count == 1 && !out.faults.sprites && out.sprites.used == 80 &&
          out.sprites.list[0].blend == StripBlend{} && out.sprites.list[0].radius == 200.f);

    // Neither part takes the other with it, and the cause names the field.
    const auto causes = [&] {
        auto extras = std::make_unique<n3::vk_scene::Extras>();
        extras->assemble(*effects.world, *effects.world, {.numerator = 0, .denominator = 1}, {1, 0, 0}, {0, 1, 0}, 1.f);
        std::string all;
        for (const auto& loss : extras->losses()) (all += loss.what) += ' ';
        return all;
    };
    check(causes().empty());
    guest.put(0x82B48570, {0x7FC00000});
    effects.read();
    check(out.shafts.count == 3 && !out.shafts.rays_on && out.faults.shafts == 1 && causes() == "shaft:ray_ends ");
    guest.real(0x82B48570, {1e6f});
    guest.put(records + 4, {9});
    effects.read();
    check(out.shafts.count == 2 && out.shafts.rays_on && out.shafts.dropped == 1 && causes() == "shaft:texture_index ");
    guest.put(records, {21});
    effects.read();
    check(!out.shafts.count && out.shafts.rays_on && causes() == "shaft:count ");
}

// An element drawn one ulp of its phase before its birth, and a spin just under zero.
void particle_wraps() {
    billboard::Constants constants{};
    billboard::detail::CurveSample sample;
    constants.phase = std::nextafter(.2f, 0.f);
    check(billboard::detail::SampleCurve(constants, .2f, 1, sample) && sample.knot == 19 && sample.phase < 1.f);
    constants.phase = 1e-9f;
    constants.spin_range = 90.f;
    check(billboard::detail::SampleCurve(constants, 0.f, -1, sample) && !sample.knot && sample.angle == 63);
}

// Between two steps, as battle.cpp asks for it.
void extras_between_steps() {
    const auto at = [](std::uint64_t part) { return n3::fps60::Turn{.numerator = part, .denominator = 4}; };
    constexpr std::array<float, 3> right{1, 0, 0}, up{0, 1, 0};
    Effects first, second;
    first.trail(20, 20, 0);
    const auto later = second.trail(20, 20, 0, 20.f);
    second.guest.put(detail::screen_detail::kEffectTick, {Effects::now + 1});
    second.guest.put(later + 308, {Effects::now + 1});
    first.read();
    second.read();
    first.world->extras.marks.count = second.world->extras.marks.count = 1;
    first.world->extras.marks.list[0] = {9, 100, 200, 38};
    second.world->extras.marks.list[0] = {9, 108, 200, 38};

    n3::vk_scene::Extras extras;
    extras.assemble(*first.world, *second.world, at(4), right, up, 16.f / 9);
    check(extras.ribbons().size() == 1);
    const auto full = extras.ribbons()[0];
    const auto newest = extras.sections()[full.first + full.count - 1], oldest = extras.sections()[full.first];
    check(full.width == 8.f && full.life == 20.f && near(newest.position[0], 400.f) && near(newest.age, 0.f) &&
          near(oldest.age * full.rate, 19.f / 20));
    check(newest.tangent[0] > 0.f && near(newest.tangent[1], 0.f));

    extras.assemble(*first.world, *second.world, at(1), right, up, 16.f / 9);
    check(extras.ribbons().size() == 1);
    const auto part = extras.ribbons()[0];
    const auto head = extras.sections()[part.first + part.count - 1];
    check(near(head.position[0], 385.f, .01f) && near(head.age, 0.f));  // A quarter of the way.
    check(near(extras.sections()[part.first].position[0], 5.f, .01f));
    check(extras.rings().size() == 1 && near(extras.rings()[0].x, 102.f) && !extras.rings()[0].target);

    // A liquid moves point by point, and never towards a sheet that began again.
    for (auto* const world : {first.world.get(), second.world.get()}) {
        auto& liquids = world->extras.liquids;
        const float shift = world == second.world.get() ? 8.f : 0.f;
        liquids.count = 1;
        liquids.used = 4;
        liquids.list[0] = {.slot = 3, .side = 2, .elapsed = 10.f + shift / 8.f, .life = 50.f};
        for (unsigned i = 0; i < 4; ++i) liquids.points[i] = {float(i), shift, 0.f};
    }
    extras.assemble(*first.world, *second.world, at(1), right, up, 16.f / 9);
    check(extras.liquids().size() == 1 && near(extras.liquids()[0].elapsed, 10.25f) &&
          near(extras.liquid_points()[3][1], 2.f) && extras.liquid_points()[3][0] == 3.f);
    second.world->extras.liquids.list[0].elapsed = 1.f;
    extras.assemble(*first.world, *second.world, at(1), right, up, 16.f / 9);
    check(extras.liquids()[0].elapsed == 10.f && extras.liquid_points()[3][1] == 0.f);

    // The sun straight ahead: every piece on the centre of the image.
    auto& lens = first.world->extras.flare;
    const auto aim = [&](std::array<float, 3> sun) {
        lens.on = true;
        lens.sun = sun;
        extras.assemble(*first.world, *first.world, at(1), right, up, 16.f / 9);
        return extras.flare();
    };
    auto flare = aim({0, 0, 1});
    check(flare.on && flare.pieces == 9 && near(flare.ratio, 1.f) && near(flare.glare, 1.f) &&
          near(flare.piece[0].size, .15f) && near(flare.piece[7].size, .3f) &&
          near(flare.streak[19].size, 1.f) && near(flare.streak[0].alpha, .06f));
    flare = aim({.3f, 0, .9539392f});
    check(near(flare.sun[0], .5196f) && near(flare.piece[0].centre[0], .3897f) && flare.piece[5].centre[0] < 0.f);
    check(!aim({0, 0, -1}).on);
}
}  // namespace

// A delayed reader cannot ever cause U to reuse a retained pose or bridge a
// pause. Run this without a window, the SDK, a game installation or a GPU.
int main() {
    movie_light();
    auto stream = std::make_unique<Stream>();
    auto post = [&](unsigned serial, std::uint64_t ns, unsigned player = 5, MapKey map = 0) {
        auto& w = stream->begin();
        w.map = map;
        w.hero.sample.serial = serial;
        w.hero.sample.identity = player;
        w.hero.time_ns = ns;
        w.simulation = serial;
        w.size = 1;
        w.units[0].identity = serial;
        stream->publish();
    };
    constexpr std::uint64_t t = 1'000'000'000;
    constexpr std::uint64_t step = 25'000'000;
    check(history_commits());
    ground_marks();
    line_trails();
    blade_trails();
    other_effects();
    effects_as_written();
    particle_wraps();
    extras_between_steps();
    check(!stream->recent(t));
    for (unsigned i = 0; i < 3; ++i) {
        post(i, t + i*step);
        check(stream->take());
        check(!stream->take());
    }
    check(stream->recent(t + 2*step) && stream->depth() == 3);
    const auto& first = stream->ago(2);
    const auto& second = stream->ago(1);
    const auto& last = stream->ago(0);
    for (unsigned i = 3; i < 90; ++i) post(i, t + i*step);
    check(first.units[0].identity == 0 && second.units[0].identity == 1 && last.units[0].identity == 2);
    check(stream->take() && stream->ago(0).units[0].identity == 89 && stream->depth() == 1);
    post(90, t + 90*step);
    check(stream->take() && stream->depth() == 2);
    // A cut ends the continuity and never the session.
    auto session = stream->session();
    check(session && stream->last() == &stream->ago(0));
    stream->cut();
    check(!stream->recent(t + 90*step) && !stream->last() && stream->session() == session);
    post(91, t + 91*step);
    check(stream->take() && stream->depth() == 1);
    // Another player is not another world.
    post(92, t + 92*step, 6);
    check(stream->take() && stream->depth() == 2);
    check(!stream->recent(t + 100*step));

    // An uninterrupted serial is not proof that the map or rig survived.
    constexpr auto one = map_key("vf_in"), two = map_key("VF_IN2");
    static_assert(one && one == map_key("VF_IN") && one != two);
    static_assert(!map_key("../VF_IN") && !map_key("012345678") && !map_key(""));
    Profile resident{};
    resident.key = one;
    auto& maps = stream->maps;
    check(!maps.select(one));
    maps.resident.store(&resident);
    check(maps.select(one) == &resident && maps.matches());
    post(93, t + 93*step, 6, one);
    check(stream->take() && stream->depth() == 1);
    check(!maps.select(two) && !maps.matches());
    post(94, t + 94*step, 6, two);
    check(stream->take() && stream->depth() == 1 && stream->ago(0).map == two);
    // A camera substitution and a dropped weapon are independent. A
    // missing root is transient only for the same object in the same visit.
    stream->campaign = true;
    auto& good = stream->begin();
    good.map = two;
    good.hero.sample.identity = 6;
    good.hero.sample.serial = 95;
    good.hero.time_ns = t + 95*step;
    good.player = Presence::drawn;
    good.camera = 42;
    good.parts.visible = 1;
    good.parts.identities[0] = 0;
    good.weapon = 1;
    stream->publish();
    check(stream->take() && stream->depth() == 1);
    auto& gap = stream->begin();
    gap.map = two;
    gap.hero.sample.identity = 6;
    gap.camera = 42;
    gap.parts.missing = 1;
    gap.parts.identities[0] = 0;
    gap.weapon = 1;
    check(stream->same_equipment(gap));
    gap.parts.identities[0] = 1;
    check(!stream->same_equipment(gap));
    // A loading asks for the UI before the first world opens the next session.
    session = stream->session();
    stream->end_session(true);
    check(!stream->session() && !stream->last() && stream->wants_ui());
    post(96, t + 96*step, 6, two);
    check(stream->session() && stream->session() != session);
    check(stream->take() && stream->depth() == 1 && stream->ago(0).session == stream->session());
    // The scenery outlives a cut and a movie, but not the loader of the map.
    check(stream->scenery(two) && !stream->scenery(one));
    stream->cut();
    stream->end_session(false);
    check(!stream->session() && !stream->wants_ui() && !stream->last() && stream->scenery(two));
    stream->forget_scenery();
    check(!stream->scenery(two));
    // A slot that comes back holds nothing of its previous bank.
    for (unsigned i = 0; i < 5; ++i) {
        auto& w = stream->begin();
        check(!w.props.count && !w.props.used && !w.occlusion.on && !w.cinema.count && w.cinema.frame == -1);
        w.props.count = w.props.used = w.cinema.count = 1;
        w.occlusion.on = true;
        w.cinema.frame = 1;
        stream->publish();
    }

    // The camera is 1,000 units east of the player.
    const OcclusionCone cone({true, {11'000, 10'000}, {10'000, 10'000}});
    check(cone && near(cone(10'500, 10'000, false), .1f) && near(cone(10'500, 10'000, true), .1f));
    check(near(cone(10'500, 10'000 + 500 * std::tan(.4f), false), 1 - (std::cos(.4f) - .809017f) / .190983f));
    check(cone(10'500, 10'000 + 500 * std::tan(.63f), false) == 1.f);  // Past 36 degrees.
    check(cone(9'500, 10'000, false) == 1.f);                         // Behind the player.
    // An object as far behind the camera as the player is in front, and the cells beyond.
    check(cone(11'999, 10'000, false) < 1.f && cone(12'000, 10'000, false) == 1.f);
    check(cone(13'999, 10'000, true) < 1.f && cone(14'000, 10'000, true) == 1.f);
    const OcclusionCone south({true, {10'000, 11'000}, {10'000, 10'000}});
    check(south(10'000, 11'999, true) < 1.f && south(10'000, 12'000, true) == 1.f);
    check(!OcclusionCone({true, {15'000, 10'000}, {10'000, 10'000}}) && !OcclusionCone(Occlusion{}));
    check(OcclusionCone(Occlusion{})(10'500, 10'000, false) == 1.f);
    maps.close();
    check(!maps.select(one) && maps.requested.load() == Selection::stop);

    // No disk, device or SDK. Cancel an A import at its handoff, service B,
    // then shut down with the worker blocked on another job.
    Selection source;
    using Jobs = n3::vk_scene::SceneQueue<MapKey*>;
    source.select(one);
    MapKey adopted{};
    {
        Jobs jobs(source, {{one, {}}, {two, {}}},
                  [](Jobs& queue, MapKey key, const std::filesystem::path&) {
            if (queue.on_present(key, [key](MapKey* destination) noexcept { *destination = key; }))
                queue.on_present(key, [](MapKey*) noexcept { std::abort(); });
        }, [](MapKey, const char*, bool) noexcept { std::abort(); });
        auto pending = [&] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!jobs.pending()) {
                check(std::chrono::steady_clock::now() < end);
                std::this_thread::yield();
            }
        };
        pending();
        source.select(two);
        jobs.service(&adopted);
        check(adopted == 0);
        pending();
        jobs.service(&adopted);
        check(adopted == two);
        pending();
    }
    check(source.requested.load() == Selection::stop);

    // A map that no attempt can load is told once, and so is one without a file.
    static std::atomic<unsigned> imports, failures;
    static std::atomic<bool> of_data;
    Selection broken;
    {
        Jobs jobs(broken, {{one, {}}, {two, {}}}, [](Jobs&, MapKey key, const std::filesystem::path&) {
            ++imports;
            if (key == one) throw n3::vk_scene::BadMission("damaged");
            throw std::runtime_error("no memory");
        }, [](MapKey, const char* reason, bool data) noexcept {
            of_data = data;
            check(std::string_view(reason) == (data ? "damaged" : imports == 10 ? "no memory" : "the map was not prepared"));
            ++failures;
        }, std::chrono::milliseconds{0});
        const auto told = [&](unsigned count) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (failures != count) {
                check(std::chrono::steady_clock::now() < end);
                std::this_thread::yield();
            }
        };
        broken.select(3);
        told(1);
        check(!of_data && imports == 0);
        broken.select(one);
        told(2);
        check(of_data && imports == 5);
        broken.select(two);
        told(3);
        check(!of_data && imports == 10);
    }
    check(failures == 3 && imports == 10);
}
