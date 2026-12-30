// Campaign import, roster and scene boundary check. The optional 4K control
// uses the real sphere materials. Synthetic poses do not measure gameplay or FPS.
#include "battle.h"
#include "fps60/mission_prop.h"
#include "renderer.h"
#include "scene_queue.h"
#include "population.h"
#include "view.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <string_view>

namespace {
using namespace n3::mission;
using namespace n3::vk_scene;

constexpr Mat4 identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

constexpr MapKey water_map = map_key("VF_AS");

void flashes(Stream& stream, EmitterBank bank, bool initial, bool meshes) {
    const auto tag = stream.emitter_tag(bank);
    require(tag && tag->map == water_map, "Unpaired simulation and draw banks");
    auto& batch = stream.begin_emitters();
    batch.tag = *tag;
    batch.status = EmitterStatus::complete;
    if (initial) {
        // A third draw deliberately lacks the green channel. This also
        // checks that a rejected quad can't leave a hole in a draw range.
        batch.count = batch.material_count = 3;
        for (unsigned i = 0; i < 3; ++i) {
            auto& q = batch.quads[i];
            q.raster_index = static_cast<std::uint16_t>(i);
            q.material = i == 0 ? EmitterMaterial::attack_glow_t2 : EmitterMaterial::glow;
            q.size = 32.f;
            q.right = {16.f, 0};
            q.up = {0, 16.f};
            q.rgba = {1, 1, 1, 1};
            auto& m = batch.materials[i];
            m.material = q.material;
            m.raster = {0x32, i ? 0x706u : 0x106u, 14, i == 1 ? 5u : 15u, std::bit_cast<unsigned>(1.f/255)};
            m.uv = {{{0,0}, {1,0}, {0,1}, {1,1}}};
        }
        if (meshes) {
            // Mesh and billboard banks must travel together without overlapping.
            batch.meshes.candidates = batch.meshes.submitted = batch.meshes.count = 5;
            // Two of the opaque list come first. The second one claims a blend.
            for (unsigned i = 0; i < 2; ++i) {
                auto& item = batch.meshes.list[i];
                item = {.world = identity, .color = {1, 1, 1, 1}, .opaque = true};
                item.raster = {0x36, i ? 0x07060706u : kBlendDisabled, 14, 15u, std::bit_cast<unsigned>(127.f/255)};
            }
            for (unsigned i = 0; i < 3; ++i) {
                auto& item = batch.meshes.list[2 + i];
                item.opaque = false;
                item.world = identity;
                item.color = {1, .5f, .25f, 1};
                item.raster = {i == 2 ? 0u : 0x32u, 0x01060106u, 0, i == 1 ? 7u : 15u};
                item.raster.polygon = i == 2 ? 2u : 6u;
            }
            // RAIN_DROP_FX subtracts and inherits the sampler of another draw.
            // The last draw keeps repeat with trilinear filtering.
            auto& wet = batch.meshes.list[2].raster;
            wet.blend = 0x01860186u;
            // U and V mirror and the mip filter is base map, as in YW_AS.
            wet.texture_fetch[0] = 0x2402u;
            wet.texture_fetch[3] = 0x01280D10u;
            wet.texture_fetch[4] = 5u << 6;
            auto& plain = batch.meshes.list[4].raster;
            plain.texture_fetch[3] = 0x00A80D10u;
            plain.texture_fetch[4] = 5u << 6;
        }
    }
    stream.publish_emitters(batch);
}

std::span<const PropPiece> pieces_of(const Profile& profile, const PropModel& model) {
    return std::span(profile.prop_pieces).subspan(model.first_piece, model.pieces);
}

// The rows that the second bank changes: one per class, and before them a wreck
// that fades around its fixed pieces. An index past the last row stands for none.
constexpr std::size_t kFadingWreck = 0;
using ChangedProps = std::array<std::size_t, 1 + static_cast<std::size_t>(PropClass::mill)>;
ChangedProps changed_props(const Profile& profile) {
    const auto& rows = profile.prop_rows;
    ChangedProps changed;
    const auto wreck = std::ranges::find_if(rows, [&](const PropRow& row) {
        if (row.kind != PropClass::breakable) return false;
        const auto pieces = pieces_of(profile, profile.prop_models[row.broken]);
        const auto fixed = std::ranges::count(pieces, true, &PropPiece::keep);
        return fixed && fixed < std::ssize(pieces);
    });
    changed[kFadingWreck] = wreck - rows.begin();
    for (std::size_t i = 1; i < changed.size(); ++i)
        changed[i] = std::ranges::find_if(rows, [&](const PropRow& row) {
            return row.kind == static_cast<PropClass>(i) &&
                   (row.kind != PropClass::breakable || wreck == rows.end() || row.broken != wreck->broken);
        }) - rows.begin();
    return changed;
}

constexpr float kShift = 50.f, kFade = .25f;

void change_props(const Profile& profile, PropFrame& props) {
    const auto changed = changed_props(profile);
    for (std::size_t i = 0; i < changed.size(); ++i) {
        if (changed[i] == profile.prop_rows.size()) continue;
        const auto& row = profile.prop_rows[changed[i]];
        auto& state = props.rows[changed[i]];
        const auto& whole = profile.prop_models[row.intact];
        switch (i == kFadingWreck ? PropClass::breakable : row.kind) {
        case PropClass::breakable: {
            // Every joint has a place of its own.
            const auto shown = i == kFadingWreck ? PropShown::both : PropShown::broken;
            state = {.object = 1, .first = props.used, .frame = detail::kWreckLive, .shown = shown,
                     .opacity = i == kFadingWreck ? .5f : 1.f};
            const auto joints = profile.prop_poses(row, shown);
            for (std::uint32_t k = 0; k < joints; ++k) {
                props.poses[props.used] = row.root;
                props.poses[props.used++][13] += static_cast<float>(k);
            }
            break;
        }
        case PropClass::door:
        case PropClass::trap:
        case PropClass::mill:
            state.clip = whole.clips > 1;
            state.frame = whole.frames[state.clip] > 1;
            break;
        case PropClass::dynamic:
            state.opacity = kFade;
            [[fallthrough]];
        case PropClass::chest:
            props.poses[state.first][12] += kShift;
            break;
        case PropClass::pickup:
            state.shown = PropShown::hidden;
            break;
        }
    }
}

bool drawn(const Frame& frame, std::uint32_t range, const Mat4& placement) {
    const auto& r = frame.ranges[range];
    return std::ranges::find(frame.placements.subspan(r.first, r.count), placement) !=
           frame.placements.begin() + r.first + r.count;
}

// Every piece of the changed rows, at the place that its class and state give.
void check_props(const Scene& scene, const Frame& frame) {
    const auto& profile = scene.profile;
    const auto changed = changed_props(profile);
    for (std::size_t i = 0; i < changed.size(); ++i) {
        if (changed[i] == profile.prop_rows.size()) continue;
        const auto& row = profile.prop_rows[changed[i]];
        if (row.kind == PropClass::pickup) {
            const auto& piece = pieces_of(profile, profile.prop_models[row.intact]).front();
            require(frame.ranges[scene.batches[piece.batch].crowd - 1].count ==
                        std::ranges::count(profile.prop_rows, row.intact, &PropRow::intact) - 1u,
                    "A collected item is still there, or took another with it");
            continue;
        }
        const bool wreck = row.kind == PropClass::breakable;
        const auto& model = profile.prop_models[wreck ? row.broken : row.intact];
        const std::uint32_t clip = model.clips > 1;
        for (const auto& piece : pieces_of(profile, model)) {
            auto expected = row.root;
            float opacity = 0.f;
            if (wreck) {
                const bool fixed = i == kFadingWreck && piece.keep;
                if (!fixed && piece.joint != kNone) expected[13] += static_cast<float>(piece.joint);
                if (i == kFadingWreck && !fixed) opacity = .5f;
            } else if (row.kind == PropClass::chest || row.kind == PropClass::dynamic) {
                expected[12] += kShift;
                if (row.kind == PropClass::dynamic) opacity = kFade;
            } else if (piece.joint != kNone) {
                expected = n3::fps60::Multiply(*profile.prop_pose(model, clip, model.frames[clip] > 1, piece.joint),
                                           row.root);
            }
            expected[11] = opacity;
            const auto& batch = scene.batches[piece.batch];
            const auto range = (opacity > 0.f ? batch.fade_crowd : batch.crowd) - 1;
            require(drawn(frame, range, expected), "A piece of a live object is missing or out of place");
            if (opacity > 0.f)
                require(frame.ranges[range].shadowless == (wreck || !row.shadow ? frame.ranges[range].count : 0),
                        "A rock lost its shadow, or a fading wreck kept it");
        }
    }
}

// Up to two models of an engine cutscene. Both move, and the first one fades.
std::uint32_t cast_size(const Profile& profile) {
    return static_cast<std::uint32_t>(std::min<std::size_t>(profile.scene_models.size(), 2));
}

void offer_cast(const Profile& profile, World& world, bool initial) {
    auto& cinema = world.cinema;
    cinema.first = world.matrices;
    cinema.count = cast_size(profile);
    cinema.activation = 1;
    cinema.frame = initial ? 0 : 1;
    for (std::uint32_t i = 0; i < cinema.count; ++i) {
        const auto model = i ? static_cast<std::uint32_t>(profile.scene_models.size()) - 1 : 0;
        auto& part = cinema.parts[i];
        part = {model, 900 + i, world.matrices, static_cast<std::uint32_t>(profile.scene_models[model].joints.size())};
        part.root = world.hero.sample.root;
        if (!initial) part.root[12] += kShift;
        if (!initial && !i) part.opacity = .5f;
        std::fill_n(world.palettes.begin() + part.first, part.joints, identity);
        world.matrices += part.joints;
    }
}

void check_cast(const Scene& scene, const Frame& frame) {
    const auto& models = scene.profile.scene_models;
    for (std::uint32_t i = 0; i < cast_size(scene.profile); ++i) {
        const auto& range = frame.ranges[(i ? models.back() : models.front()).range + !i];
        require(range.count == 1, "An actor of a cutscene is missing");
        const auto& placement = frame.placements[range.first];
        const auto& root = frame.units[static_cast<std::size_t>(placement[7]) - max_bones];
        require(placement[11] == (i ? 0.f : .5f) && root[12] == scene.origin[0] + kShift && root[3] == 1.f,
                "An actor of a cutscene is out of place");
    }
}

// `change` turns the healthy bank into the case under test.
template<class Change = decltype([](World&) {})>
void offer(Stream& stream, const Scene& scene, std::uint32_t serial, bool initial, Change change = {}) {
    auto& state = stream.begin();
    const auto& profile = scene.profile;
    state.map = profile.key;
    // Every object starts as the map places it.
    auto& props = state.props;
    props.count = static_cast<std::uint32_t>(profile.prop_rows.size());
    for (std::uint32_t i = 0; i < props.count; ++i) (void)detail::CarryProp(profile, i, nullptr, props);
    if (!initial) change_props(profile, props);
    if (profile.key == map_key("YW_IN")) {
        auto& sky = state.atmosphere;
        sky.sky_valid = sky.light_valid = sky.fog_valid = true;
        sky.alternate_sky = !initial;
        sky.direct[0] = sky.fog[1] = initial ? .25f : .75f;
        sky.specular_valid = true;
        sky.specular[2] = initial ? .75f : .25f;
        // The first five sources are far away. The sixth illuminates the origin.
        state.lights.valid = true;
        if (initial) {
            for (unsigned i = 0; i != 6; ++i)
                state.lights.list[i] = {{i < 5 ? -4000.f : 0.f, 10.f, 0.f, 20.f}, {1.f, .5f, .1f, 1.f}};
            state.lights.count = 6;
        }
        sky.fog_depth = {1600.f, initial ? 1.f/400.f : 1.f/1200.f, 0.f, 0.f};
    }
    state.camera = 1;
    state.player = Presence::drawn;
    state.hero = {};
    state.hero.time_ns = 1'000'000'000 + serial * kStepNs;
    auto& sample = state.hero.sample;
    sample.identity = 1;
    sample.serial = serial;
    sample.root = identity;
    std::copy_n(scene.origin.begin(), 3, sample.root.begin()+12);
    sample.body.fill(identity);
    sample.flags = kCameraValid;
    sample.camera = identity;
    sample.near_z = 3.f;
    sample.far_z = 64000.f;
    sample.fov = 1.f;
    sample.aspect = 16.f/9.f;
    state.trail = {};
    state.weapon = 1;
    std::fill_n(state.parts.matrices.begin(), profile.player.joints, identity);
    if (!profile.player.weapons.empty()) {
        state.parts.visible = 1;
        state.parts.identities[0] = 0;  // Object indices in the live table start at zero.
        state.parts.weapons[0] = sample.root;
        if (!scene.trail.markers.empty()) {
            const auto slots = profile.player.type == 1006 ? 2u : 1u;
            require(slots <= scene.trail.markers.size(), "Missing weapon markers");
            for (unsigned slot = 0; slot < slots; ++slot) {
                state.parts.visible |= 1u << slot;
                state.parts.identities[slot] = slot;
                state.parts.weapons[slot] = sample.root;
                if (!initial) state.parts.weapons[slot][12] += 30.f;
            }
        }
    }
    // One swing of a hero or of anybody else: a point in each step, on the way along X.
    // It began one step before the first bank.
    auto& blades = state.extras.blades;
    blades.now = initial ? 10 : 11;
    blades.count = 1;
    auto& blade = blades.list[0];
    blade = {};
    blade.slot = 100;
    std::ranges::copy(std::string_view("Fx0080_SwordTrail_X_01.dds"), blade.texture.begin());
    std::ranges::copy(std::string_view("Fx0080_SwordTrail_X_Normals.dds"), blade.normals.begin());
    blade.start = 9;
    blade.life = 10.f;
    for (std::uint32_t tick = blade.start; tick <= blades.now; ++tick) {
        const float x = sample.root[12] + 30.f * float(tick - blade.start), y = sample.root[13], z = sample.root[14];
        blade.points[blade.count++] = {{x, y, z}, {x, y + 40.f, z}, {x + 30.f, y, z}, {x + 30.f, y + 40.f, z}, tick};
    }
    // Cover every wardrobe once. At the next endpoint a different squad
    // reuses the first slot and the rest leave, all in one sample pair.
    for (const auto& type : profile.types) {
        if (!initial && state.size) break;
        require(state.size < kMaxUnits && type.joints <= kMaxPalette - state.matrices,
                "Synthetic roster exceeds capacity");
        auto& m = state.units[state.size];
        m = {0, state.size, type.kind, state.size+2, 0, state.matrices, type.joints,
             sample.root, initial ? 1u : 2u};
        if (projectile_kind(m.kind)) {
            m.group = profile.groups + kSquadSlots;
            m.slot = m.identity * 4;
            m.joints = 0;
        } else if (m.kind == kRyvius) {
            m.group = profile.groups + kSquadSlots + 1;
            m.slot = m.identity * kRyviusSlots;
            m.joints = 0;
        }
        for (std::size_t p = 0; p < type.skins.size(); ++p)
            m.variants[p] = static_cast<std::uint8_t>(type.skins[p].size());
        if (!initial) m.root[12] += 50.f;
        ++state.size;
        std::fill_n(state.palettes.begin() + state.matrices, m.joints, identity);
        state.matrices += m.joints;
    }
    // A second throw of the same model starts fading while the first is
    // opaque. It keeps its graphic, slot and root across the two snapshots.
    if (profile.unit(kThrowFirst)) {
        constexpr auto handle = kSquadSlots - 1;
        require(state.size < kMaxUnits, "No space for simultaneous throws");
        auto& m = state.units[state.size++];
        m = {profile.groups + kSquadSlots, 4 * handle, kThrowFirst, handle, 0,
             0, 0, sample.root, 3};
        m.phase = initial ? 0.f : 79.f / 80.f;
    }
    // In type order the companion precedes VigkVagk's thrown objects.
    // In a live snapshot all shots precede the companion, in handle order.
    std::stable_sort(state.units.begin(), state.units.begin() + state.size,
                     [](const Member& a, const Member& b) { return a.group < b.group; });
    offer_cast(profile, state, initial);
    const EmitterBank bank{1, serial & 1, serial};
    if (scene.particle_pack && state.map == water_map) state.emissions.bank = bank;
    change(state);
    stream.publish();
    if (scene.particle_pack && profile.key == water_map)
        flashes(stream, bank, initial, !profile.particles.meshes.empty());
}

// Doubtful elements degrade one by one, and only the session ends the scene.
// `now` is the time of bank `serial`. The next bank is the first one offered.
void check_doubts(Stream& stream, Battle& battle, const Scene& scene, std::uint32_t serial,
                  std::uint64_t now) {
    Frame frame;
    Picture pic;
    const auto show = [&](std::uint64_t delay) { return battle.build(stream, now + delay, frame, pic); };
    // 20 ms after a bank the picture is between the last two. At 35 it is on it.
    const auto next = [&](auto change) {
        offer(stream, scene, ++serial, true, change);
        now += kStepNs;
        require(show(20'000'000) == SampleResult::ok, "A doubtful bank gave up the scene");
    };
    const auto settle = [&] {
        require(show(35'000'000) == SampleResult::ok && pic.fraction_ns == kStepNs, "The scene clock stopped");
    };
    const auto army = static_cast<std::uint32_t>(scene.profile.types.size() + bool(scene.profile.unit(kThrowFirst)));
    const auto whole = [&] { return !pic.discrete && pic.actors == army && !pic.omitted; };
    require(army >= 2, "Too few actors for the roster control");

    next([](World& w) { w.held.player = w.held.equipment = kMaxHeld; });
    settle();
    require(whole() && frame.draw_player && frame.meta[3] == 1, "The held player is missing");
    next([](World& w) {
        w.player = Presence::absent;
        w.weapon = 0;
        w.swords.count = 0;
        w.parts.worn = w.parts.visible = w.parts.valid = 0;
    });
    require(whole() && frame.draw_player, "The player left before its bank");
    settle();
    require(whole() && !frame.draw_player && !frame.meta[2] && !frame.meta[3],
            "Expired player still drawn, or the army cut with it");
    next([](World&) {});
    require(whole() && !frame.draw_player, "The player returned before its bank");
    settle();
    require(whole() && frame.draw_player && frame.meta[3] == 1, "The player did not return");

    for (const float opacity : {.5f, .25f}) {
        next([&](World& w) { w.units[0].phase = opacity; });
        settle();
        require(whole() && std::ranges::any_of(scene.fades, [&](auto fade) {
            return fade && frame.ranges[fade - 1].count == 1 &&
                   frame.ranges[fade - 1].shadowless == (opacity < .5f) &&
                   frame.placements[frame.ranges[fade - 1].first][11] == opacity;
        }), "A fading unit is missing from the alpha pass, or has the wrong shadow");
    }

    battle.drawn();
    require(show(10 * kMaxAgeNs) == SampleResult::stalled, "A pause did not keep its last image");
    battle.lost();
    require(show(10 * kMaxAgeNs) == SampleResult::ok && whole(), "Nothing to draw after a lost image");

    next([](World& w) { std::swap(w.units[0], w.units[1]); });
    settle();
    require(!pic.discrete && pic.actors == army - 1 && pic.omitted == 1, "One bad row cost more than one actor");

    constexpr std::uint64_t shot = 7;
    const auto film = [](float x) {
        return [x](World& w) {
            w.shot = shot;
            w.hero.sample.camera[12] = x;
        };
    };
    next(film(0.f));
    require(pic.discrete && !pic.take.shot, "A new shot was mixed with the previous one");
    settle();
    require(pic.discrete && pic.take.shot == shot && pic.actors == army, "The new shot is missing");
    next(film(10.f));
    require(whole() && frame.eye_time[0] > 4.f && frame.eye_time[0] < 5.f, "Script camera did not move");

    const auto visit = stream.session();
    stream.end_session(true);
    require(!stream.session() && show(35'000'000) == SampleResult::inactive, "A closed session still drew");
    now += kStepNs;
    offer(stream, scene, ++serial, true);
    require(show(0) == SampleResult::ok && pic.discrete && pic.actors == army &&
            pic.take.session == stream.session() && stream.session() != visit, "The next visit did not start clean");
}

void check(Stream& stream, Scene& scene, std::uint32_t serial) {
    Battle battle(scene);
    Frame frame;
    Picture pic;
    const auto now = 1'000'000'000 + serial * kStepNs;
    const auto rigid = std::ranges::count_if(scene.profile.types, [](const UnitSpec& type) {
        return rigid_effect_kind(type.kind);
    });
    const auto* shot = scene.profile.unit(kThrowFirst);
    const unsigned extra = shot ? 1u : 0u;
    offer(stream, scene, serial, true);
    require(battle.build(stream, now, frame, pic) == SampleResult::ok && stream.depth() == 1 && pic.discrete,
            "The first bank of a map did not draw, or was mixed with the previous scene");
    offer(stream, scene, serial+1, false);
    require(battle.build(stream, now + kStepNs + kStepNs/2, frame, pic) == SampleResult::ok &&
            pic.fraction_ns && pic.fraction_ns < kStepNs && !pic.moving &&
            pic.actors == scene.profile.types.size() + extra && pic.posed + rigid + extra == pic.actors,
            "Incomplete roster or interpolation across squad identities");
    require(!frame.particles[1] && frame.particles_drawn.empty() && !pic.particle_mask &&
            !frame.particles[3] && frame.effects_drawn.empty(),
            "A flash was sampled before the draw clock reached it");
    Population population;
    auto start = population.sample(stream, pic);
    require(start.visit == stream.session() && start.time == now &&
            start.formations == 1 && !start.arrivals && !start.departures &&
            !start.joined && !start.left,
            "The first picture reported a change of squad before the endpoint");
    if (scene.profile.key == map_key("YW_IN")) {
        // The presentation clock trails the producer. Test the pose actually
        // selected above, which is in the first third of the interval.
        const float t = float(pic.fraction_ns) / float(kStepNs);
        const float color = .25f + .5f*t;
        const float distance = 400.f + 800.f*t;
        require(t < 1.f/3 && frame.fog_depth[2] == 0.f, "Sky changed before the new endpoint");
        require(std::abs(frame.direct[0] - color) < .001f && std::abs(frame.fog[1] - color) < .001f,
                "Light or fog color out of sync with the displayed pose");
        require(frame.lighting[1] == 6 && frame.lighting[2] > frame.lighting[0],
                "Local lights advanced before the displayed state");
        const auto grid = frame.lighting[2] - max_bones;
        require(grid + 256 == frame.units.size() &&
                std::bit_cast<std::uint32_t>(frame.units[grid + 8 * 16 + 15][0]) == 32,
                "A distant emitter displaced an overlapping point light");
        require(frame.specular[3] == 1.f && std::abs(frame.specular[2] + color - 1.f) < .001f,
                "Specular light did not follow the active sun transition");
        require(std::abs(1.f/frame.fog_depth[1] - distance) < .1f, "Invalid interpolated fog range");
    }
    {
        // The swing has got as far as the hand that this picture shows.
        const auto run = std::ranges::find(frame.extras_drawn, ExtraShape::blade,
                                           [](const ExtraRun& r) { return r.push.shape; });
        require(pic.elements.blades == 1 && run != frame.extras_drawn.end() && run->count % 3 == 0 &&
                extra_blends[run->blend] == StripBlend{0, 1, 1}, "The trail of a blade is missing");
        const auto section = [&](std::uint32_t i) {
            return std::span(frame.units[run->push.base - max_bones + i / 2]).subspan(8 * (i % 2), 8);
        };
        const auto first = section(run->first / 3), last = section((run->first + run->count) / 3);
        const float span = 30.f + 30.f * float(pic.fraction_ns) / float(kStepNs);
        require(std::abs(first[0] - scene.origin[0]) < .05f && std::abs(last[0] - first[0] - span) < .5f &&
                std::abs(last[5] - last[1] - 40.f) < .05f && last[3] == 0.f && first[3] > 0.f,
                "Trail coordinates out of phase with the attack");
    }
    const auto& profile = scene.profile;
    const auto& rows = profile.prop_rows;
    const auto cast = cast_size(profile);
    std::size_t ground = cast;
    for (const auto& row : rows) ground += profile.prop_models[row.intact].pieces;
    std::size_t pieces = ground + extra;
    for (const auto& w : scene.wardrobes) pieces += w.pieces.size();
    require(frame.placements.size() == pieces && frame.ranges.size() == scene.crowd_count &&
            frame.units.size() == frame.meta[0] && frame.units.size() <= frame_capacity(scene),
            "Invalid live placement count");
    std::size_t next = 0;
    for (const auto& r : frame.ranges) {
        require(r.first == next, "Noncontiguous instance range");
        next += r.count;
    }
    require(next == pieces, "Unbound geometry");
    if (shot) {
        const auto& model = scene.wardrobes[shot - scene.profile.types.data()];
        const auto& solid = frame.ranges[model.pieces.front().front()];
        const auto& fade = frame.ranges[scene.fades[model.pieces.front().front()] - 1];
        const float expected = 1.f - float(pic.fraction_ns) / float(kStepNs) / 80.f;
        require(solid.count == 1 && fade.count == 1 && frame.placements[solid.first][11] == 0.f &&
                std::abs(frame.placements[fade.first][11] - expected) < .00001f,
                "Mixed throws lost an instance or faded from zero");
    }
    for (std::size_t i = 0; i < scene.profile.types.size(); ++i) {
        const auto& skins = scene.profile.types[i].skins;
        for (std::size_t p = 0; p < skins.size(); ++p) {
            if (skins[p].empty()) continue;
            const auto& ranges = scene.wardrobes[i].pieces[p];
            require(ranges.size() == skins[p].size() && frame.ranges[ranges.back()].count == 1,
                    "Live SKIN selection does not match its draw range");
        }
    }
    require(pic.cinema.drawn == cast && pic.cinema.moving == cast && pic.cinema.fading == unsigned(cast != 0) &&
            !pic.cinema.omitted && !pic.props.omitted, "A cutscene or the scenery was not interpolated");
    for (const auto i : changed_props(profile)) {
        if (i == rows.size()) continue;
        const auto& row = rows[i];
        if (row.kind == PropClass::pickup || row.kind == PropClass::breakable)
            ground -= profile.prop_models[row.intact].pieces;
        if (row.kind == PropClass::breakable) ground += profile.prop_models[row.broken].pieces;
    }
    require(battle.build(stream, now + kStepNs + 35'000'000, frame, pic) == SampleResult::ok &&
            pic.fraction_ns == kStepNs && pic.actors == unsigned(!scene.profile.types.empty()) + extra &&
            frame.placements.size() == (scene.wardrobes.empty() ? 0 : scene.wardrobes.front().pieces.size())
                                       + extra + ground,
            "Old instances survived the squad change");
    if (scene.particle_pack && scene.profile.key == water_map) {
        require(pic.emission_ns == now && pic.emission_serial == serial &&
                pic.emission_phase_ns == 10'000'000, "Wrong draw delay");
        if (!scene.profile.particles.meshes.empty()) {
            require(frame.effects_drawn.size() == 3 && frame.effects_drawn[0].opaque &&
                    frame.effects_drawn[0].depth && pic.mesh_opaque == 1,
                    "Wrong rigid effect of the opaque list");
            const auto blended = frame.effects_drawn.subspan(1);
            require(frame.particles[3] == 3 && !blended[0].opaque && !blended[1].opaque &&
                    frame.particles[2] + 6 == frame.particles[0] &&
                    blended[0].depth && !blended[1].depth &&
                    blended[0].cull == EffectCull::counter_clockwise &&
                    blended[1].cull == EffectCull::clockwise &&
                    blended[1].first == 2 && pic.mesh_skipped == 2,
                    "Invalid rigid effect placement, depth or alpha mask");
            namespace sampling = n3::mission::mesh_sampling;
            require(blended[0].blend == ParticleBlend::reverse_scaled &&
                    blended[1].blend == ParticleBlend::add_scaled &&
                    blended[0].sampling ==
                        (sampling::clamp_u | sampling::clamp_v | sampling::mirror_u |
                         sampling::mirror_v | sampling::base_level) &&
                    !blended[1].sampling, "Wrong inherited state for a rigid effect");
        }
        require(frame.particles[1] == 2 && frame.particles_drawn.size() == 2 &&
                frame.particles_drawn[0].blend == ParticleBlend::add_scaled &&
                frame.particles_drawn[1].blend == ParticleBlend::alpha &&
                frame.particles_drawn[1].first == 1 && pic.skipped_quads == 1 &&
                pic.particle_mask == 9 && frame.units.back()[0] == -16.f &&
                frame.units.back()[15] == 1.f, "Invalid parent bank, RGB filter or particle runs");
    }
    auto change = population.sample(stream, pic);
    require(change.visit == start.visit && change.time == now + kStepNs &&
            change.arrivals == 1 && change.departures == 1 &&
            change.joined == 1 && change.left == scene.profile.types.size() - rigid,
            "The same actor slot changed squads or a projectile counted as a reinforcement");
    auto repeat = population.sample(stream, pic);
    require(repeat.time == change.time && repeat.formations == change.formations &&
            !repeat.arrivals && !repeat.departures && !repeat.joined && !repeat.left,
            "Repeated presentation counted the same change twice");
    check_props(scene, frame);
    check_cast(scene, frame);
    if (scene.particle_pack && scene.profile.key == water_map) {
        require(battle.build(stream, now + 3*kStepNs, frame, pic) == SampleResult::ok &&
                pic.emission_ns == now + kStepNs && pic.emission_serial == serial + 1 &&
                !frame.particles[1] && frame.particles_drawn.empty() && !pic.particle_mask &&
                !frame.particles[3] && frame.effects_drawn.empty(),
                "A flash escaped its draw bank");
    }
    if (scene.profile.key == map_key("VF_IN")) check_doubts(stream, battle, scene, serial + 1, now + kStepNs);
    if (scene.profile.key == map_key("YW_IN"))
        require(frame.fog_depth[2] == 1.f && frame.fog[1] == .75f && frame.direct[0] == .75f && frame.specular[2] == .25f && !frame.lighting[1],
                "Missing sky or lighting at the new endpoint");
}

// A fixed object half way between the player and the camera, and then nothing.
void check_veil(Stream& stream, const Scene& scene, std::uint32_t serial) {
    if (scene.veils.empty()) return;
    const auto& veil = scene.veils.front();
    Battle battle(scene);
    Frame frame;
    Picture pic;
    const auto now = 1'000'000'000 + serial * kStepNs;
    offer(stream, scene, serial, true, [&](World& w) {
        const auto& m = veil.placement;
        w.occlusion = {true, {m[12] + 500.f, m[14]}, {m[12] - 500.f, m[14]}};
    });
    auto expected = veil.placement;
    expected[11] = .1f;
    require(battle.build(stream, now, frame, pic) == SampleResult::ok && pic.veiled == frame.veiled.size() &&
            std::ranges::is_sorted(frame.veiled) && std::ranges::binary_search(frame.veiled, veil.instance) &&
            drawn(frame, veil.range, expected) && frame.ranges[veil.range].shadowless == frame.ranges[veil.range].count,
            "The scenery in front of the player did not fade");
    offer(stream, scene, serial + 1, true);
    require(battle.build(stream, now + kStepNs + 35'000'000, frame, pic) == SampleResult::ok &&
            frame.veiled.empty() && !frame.ranges[veil.range].count, "The scenery stayed faded");
}

// The camera fades the fixed pieces of a wreck once they are all that is left,
// and keeps their shadow. Before that it only fades the pieces around them.
void check_remains(Stream& stream, const Scene& scene, std::uint32_t serial) {
    const auto& profile = scene.profile;
    const auto kept = [&](const PropRow& row) {
        const auto pieces = pieces_of(profile, profile.prop_models[row.broken]);
        return std::ranges::find(pieces, true, &PropPiece::keep);
    };
    const auto row = std::ranges::find_if(profile.prop_rows, [&](const PropRow& r) {
        return r.fades && r.kind == PropClass::breakable && !r.mode &&
               kept(r) != pieces_of(profile, profile.prop_models[r.broken]).end();
    });
    if (row == profile.prop_rows.end()) return;
    const auto& batch = scene.batches[kept(*row)->batch];
    Battle battle(scene);
    Frame frame;
    Picture pic;
    for (const auto shown : {PropShown::both, PropShown::remains}) {
        offer(stream, scene, serial, true, [&](World& w) {
            auto& state = w.props.rows[row - profile.prop_rows.begin()];
            state = {.object = 1, .first = w.props.used, .frame = detail::kWreckSettled, .shown = shown};
            const auto joints = profile.prop_poses(*row, shown);
            std::fill_n(w.props.poses.begin() + state.first, joints, row->root);
            w.props.used += joints;
            const auto& m = row->root;
            w.occlusion = {true, {m[12] + 500.f, m[14]}, {m[12] - 500.f, m[14]}};
        });
        const bool fades = shown == PropShown::remains;
        auto expected = row->root;
        expected[11] = fades ? .1f : 0.f;
        const auto range = (fades ? batch.fade_crowd : batch.crowd) - 1;
        require(battle.build(stream, 1'000'000'000 + serial++ * kStepNs + 35'000'000, frame, pic) == SampleResult::ok &&
                drawn(frame, range, expected) &&
                (!row->shadow || frame.ranges[range].shadowless < frame.ranges[range].count),
                "The remains of a wreck did not fade in front of the player, or did too soon");
    }
}

// One of each element of extras.h around a point of the ground, and a camera on it.
enum Element : unsigned {
    kLamp = 1, kRing = 2, kArrow = 4, kRibbon = 8, kSprite = 16, kShaft = 32, kStone = 64, kFlare = 128,
    kShot = 256, kBlade = 512, kSpark = 1024, kWater = 2048, kLiquid = 4096, kElements = 8191,
    kOrb = 8192, kSecondOrb = 16384  // Of an epilogue. They are objects of the scene and no elements.
};

struct View {
    float pitch = .35f, distance = 700.f;  // Downwards, and from the point 150 units above the ground.
};

// One of the models drawn as an orb, or the end.
auto orb_model(const Scene& scene, bool second) {
    return std::ranges::find_if(scene.profile.scene_models, [&](const auto& model) {
        const auto orb = [&](const Batch& batch) { return batch.kind == Kind::orb && batch.crowd == model.range + 1; };
        return std::ranges::any_of(scene.batches, orb) && !std::exchange(second, false);
    });
}

void place_elements(World& w, const Scene& scene, unsigned wanted, View view = {}) {
    w.player = Presence::absent;
    w.weapon = 0;
    w.swords.count = 0;
    w.parts.worn = w.parts.visible = w.parts.valid = 0;
    w.size = w.matrices = w.cinema.count = 0;
    w.screen.bloom = {1.f, 0.f, 0.f, 1.f, {}};  // Without glow each element keeps to its place.
    w.screen.valid = true;
    const float x = scene.origin[0], z = scene.origin[2], y = scene.ground.at(x, z);
    const float s = std::sin(view.pitch), c = std::cos(view.pitch);
    w.hero.sample.camera = {1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0,
                            x, y + 150.f + s * view.distance, z - c * view.distance, 1};
    const auto name = [](std::string_view text) {
        Name out{};
        std::ranges::copy(text, out.begin());
        return out;
    };
    if (wanted & (kOrb | kSecondOrb)) {
        const auto model = orb_model(scene, wanted & kSecondOrb);
        require(model != scene.profile.scene_models.end(), "Missing orb");
        w.cinema.count = w.cinema.activation = 1;
        w.cinema.first = 0;
        w.cinema.parts[0] = {static_cast<std::uint32_t>(model - scene.profile.scene_models.begin()), 900, 0,
                             static_cast<std::uint32_t>(model->joints.size())};
        w.matrices = w.cinema.parts[0].joints;
        std::fill_n(w.palettes.begin(), w.matrices, identity);
        auto& root = w.cinema.parts[0].root = identity;
        root[12] = x;
        root[13] = y + 150.f;
        root[14] = z;
    }
    auto& e = w.extras;
    e.clear();
    w.lights.valid = true;
    w.lights.count = wanted & kLamp ? 1 : 0;
    w.lights.list[0] = {{x, y + 30.f, z, 50.f}, {1.f, .5f, .1f, 1.f}};
    if (wanted & kRing) {
        // The last one is behind the camera.
        e.marks.count = 3;
        e.marks.targets = 1;
        e.marks.list[0] = {1, x, z, 50.f};
        e.marks.list[1] = {2, x + 20.f, z, 50.f};
        e.marks.list[2] = {3, x, z - 4000.f, 50.f};
    }
    if (wanted & kArrow) {
        e.arrow.on = true;
        e.arrow.root = identity;
        e.arrow.root[12] = x;
        e.arrow.root[13] = y + 300.f;
        e.arrow.root[14] = z;
    }
    if (wanted & (kRibbon | kShot)) {
        e.lines.used = 3;
        const Line line{.slot = 1, .priority = 2, .kind = LineKind::trail, .blend = {0, 6, 1},
                        .texture = name("SOULTRAIL.dds"), .width = 20.f, .step = 30.f, .count = 3, .capacity = 3,
                        .pushed = 10, .stamp = 10, .life = 3.f};
        if (wanted & kRibbon) e.lines.list[e.lines.count++] = line;
        if (wanted & kShot) {
            // An arrow in flight: 820C43B8 leaves the blend of the factory.
            auto& shot = e.lines.list[e.lines.count++] = line;
            shot.blend = {0, 4, 1};
            shot.texture = name("effect\\arrowline.dds");
            shot.width = 8.f;
        }
        for (unsigned i = 0; i < 3; ++i)
            e.lines.points[i] = {{x + 80.f * (float(i) - 1.f), y + 100.f, z}, {80.f, 0.f, 0.f}};
    }
    if (wanted & kBlade) {
        e.blades.count = 1;
        e.blades.now = 13;
        auto& blade = e.blades.list[0];
        blade = {};
        blade.slot = 4;
        blade.priority = 2;
        blade.texture = name("FX0080_SwordTrail_X_01.dds");
        blade.normals = name("FX0080_SwordTrail_X_Normals.dds");
        blade.start = 10;
        blade.life = 5.f;
        blade.count = 4;
        const auto at = [&](unsigned i, float reach) {
            const float turn = .5f * float(i);
            return std::array<float, 3>{x + reach * std::cos(turn), y + 100.f + reach * std::sin(turn), z};
        };
        for (unsigned i = 0; i < 4; ++i)
            blade.points[i] = {at(i, 20.f), at(i, 100.f), at(i + 1, 20.f), at(i + 1, 100.f), 10 + i};
    }
    if (wanted & kSprite) {
        e.sprites.count = e.sprites.used = 1;
        e.sprites.list[0] = {.slot = 2, .priority = 1, .blend = {0, 6, 1}, .texture = name("SOULTWINKLE.dds"),
                             .radius = 30.f, .count = 1};
        e.sprites.points[0] = {x, y + 150.f, z};
    }
    if (wanted & kShaft) {
        e.shafts.count = 2;
        e.shafts.priority = 3;
        // The fraction of X selects the blend.
        for (unsigned i = 0; i < 2; ++i)
            e.shafts.list[i] = {{std::floor(x) + .25f + .5f * float(i), y + 300.f, z}, {0.f, -1.f, 0.f},
                                300.f, 60.f, i};
    }
    if (wanted & kStone) {
        e.stones.count = 1;
        auto& field = e.stones.list[0] = {.slot = 3, .priority = 4, .state = 1, .centre = {x, y, z}};
        field.layers[0] = {16, 100.f, {0.f, 20.f}, {4.f, 10.f}, 40.f};
    }
    if (wanted & kSpark) {
        // At rest, over the point. The game turns the points about X with their object.
        e.sparks.count = 1;
        auto& cloud = e.sparks.list[0] = {.slot = 5, .priority = 5, .object = 1, .cursor = 100.f,
                                               .palette = {}};
        cloud.solid = cloud.points = identity;
        cloud.solid[12] = cloud.points[12] = x;
        cloud.solid[13] = cloud.points[13] = y + 100.f;
        cloud.solid[14] = cloud.points[14] = z;
        cloud.palette.fill(identity);
    }
    // A sheet with waves for each liquid, one next to the other.
    for (const bool flat : {true, false}) {
        if (!(wanted & (flat ? kWater : kLiquid))) continue;
        auto& all = e.liquids;
        auto& sheet = all.list[all.count++] = {.slot = 6, .priority = std::uint8_t(flat ? 6 : 7), .flat = flat,
                                               .side = flat ? 50u : 100u, .elapsed = 10.f, .life = flat ? 50.f : 200.f,
                                               .first = all.used};
        const float step = 200.f / float(sheet.side - 1);
        for (std::uint32_t i = 0; i < sheet.side * sheet.side; ++i) {
            const float u = float(i % sheet.side) * step, v = float(i / sheet.side) * step;
            all.points[all.used++] = {x + u - (flat ? 210.f : -10.f), y + 60.f + .8f * v,
                                      z + 12.f * std::sin(.06f * u) * std::cos(.05f * v)};
        }
    }
    e.flare = {.on = bool(wanted & kFlare), .sun = {0.f, -s, c}};
}

void check_elements(Stream& stream, const Scene& scene, std::uint32_t serial) {
    Battle battle(scene);
    Frame frame;
    Picture pic;
    // An unknown texture and an unknown blend only cost the groups that ask for them.
    const bool faulty = scene.profile.key == map_key("VF_IN");
    offer(stream, scene, serial, true, [&](World& w) {
        place_elements(w, scene, kElements);
        if (!faulty) return;
        auto& sprites = w.extras.sprites;
        sprites.count = 3;
        sprites.list[1] = sprites.list[2] = sprites.list[0];
        sprites.list[1].texture[0] = '?';
        sprites.list[2].blend.op = 7;
    });
    require(battle.build(stream, 1'000'000'000 + serial * kStepNs + 35'000'000, frame, pic) == SampleResult::ok,
            "The extra elements cost the scene");
    const auto& n = pic.elements;
    const bool land = !scene.ground.heights.empty();
    const bool cloud = scene.spark_points[1] != 0;  // Only the packs of some missions have the model.
    // A pack from before these elements lacks their textures.
    const unsigned liquids = unsigned{particle_texture(scene, "DIFFUSE4WATER").has_value()} +
                             particle_texture(scene, "SWIZZLE_VOL").has_value();
    require(land && n.light_marks == 1 && n.rings == 2 && n.arrow == 1 && n.ribbons == 2 && n.blades == 1 &&
            n.sprites == 1 && n.shafts == 2 && n.stones == 256 && n.flare == 1 && n.sparks == cloud &&
            n.liquids == liquids && frame.flare && n.dropped == (faulty ? 2u : 0u) + !cloud + 2u - liquids,
            "An extra element is missing");
    const auto lost = battle.lost_elements(n.causes);
    const auto named = [&](std::string_view cause) { return lost.find(cause) != std::string::npos; };
    require(named("sprite:texture:_OULTWINKLE.dds") == faulty && named("sprite:blend:SOULTWINKLE.dds:7/6/1") == faulty &&
            named("spark:model") != cloud && named("liquid:texture:") == (liquids < 2) &&
            lost.empty() == !n.dropped, "The reason of a missing element is not the one of this picture");
    const auto& marks = frame.marks_drawn;
    require(marks.size() == 3 && marks[0].texture == *particle_texture(scene, "GLOW256") &&
            marks[1].texture == *particle_texture(scene, "GUARDIANTARGET") &&
            marks[2].texture == *particle_texture(scene, "GUARDIAN"), "Ground marks out of order");
    std::vector shapes{ExtraShape::ripple, ExtraShape::sprite, ExtraShape::ribbon, ExtraShape::ribbon, ExtraShape::blade,
                       ExtraShape::shaft, ExtraShape::stones, ExtraShape::water, ExtraShape::liquid};
    require(frame.sparks_drawn.size() == (cloud ? 1u : 0u), "The points of the spark cloud are not drawn");
    if (!particle_texture(scene, "DIFFUSE4WATER")) std::erase(shapes, ExtraShape::water);
    if (!particle_texture(scene, "SWIZZLE_VOL")) std::erase(shapes, ExtraShape::liquid);
    require(std::ranges::equal(frame.extras_drawn, shapes, {}, [](const ExtraRun& run) { return run.push.shape; }),
            "Extra elements out of order");
    const auto& range = frame.ranges[scene.profile.scene_model(target_arrow_skin)->range + 1];
    require(range.count == 1 && range.shadowless == 1, "The target arrow is missing, or casts a shadow");
    const auto& placement = frame.placements[range.first];
    const auto& root = frame.units[static_cast<std::size_t>(placement[7]) - max_bones];
    require(placement[11] == target_arrow_opacity && root[12] == scene.origin[0] && root[3] == 1.f &&
            root[13] == scene.ground.at(scene.origin[0], scene.origin[2]) + 300.f, "The target arrow is out of place");
}

constexpr int glass_width = 3840, glass_height = 2160;
constexpr MapKey glass_map = map_key("VG_TY");
constexpr float body_radius = .5f, crest_bound = .120001f;

struct Point {
    float x, y, z;
    Point operator+(Point b) const { return {x+b.x, y+b.y, z+b.z}; }
    Point operator-(Point b) const { return {x-b.x, y-b.y, z-b.z}; }
    Point operator*(float f) const { return {x*f, y*f, z*f}; }
    float length() const { return std::hypot(x, y, z); }
};

Point terrain_vertex(const Scene& scene, const Batch& batch, std::uint32_t i) {
    const auto& p = scene.vertices[scene.indices[batch.first_index+i]].position;
    const auto& m = scene.instances[batch.first_instance];
    const auto axis = [&](int k) { return m[k]*p[0] + m[k+4]*p[1] + m[k+8]*p[2] + m[k+12]; };
    return {axis(0), axis(1), axis(2)};
}

// Three offscreen frames keep the water and material controls alongside a
// screen-history witness in its own rectangle.
void check_materials(Scene& scene, const std::filesystem::path& shaders) {
    std::erase_if(scene.batches, [](const Batch& b) {
        return b.kind != Kind::water && b.kind != Kind::particle && b.kind != Kind::effect;
    });
    const auto water = std::ranges::find(scene.batches, Kind::water, &Batch::kind);
    require(water != scene.batches.end() && scene.particle_pack, "Missing water or particles");
    Point target{};
    float maximum = 0;
    for (unsigned i = 0; i+2 < water->index_count; i+=3) {
        const Point a = terrain_vertex(scene, *water, i);
        const Point b = terrain_vertex(scene, *water, i+1);
        const Point c = terrain_vertex(scene, *water, i+2);
        const auto ab = b-a, ac = c-a;
        const auto area = std::abs(ab.x * ac.z - ab.z * ac.x);
        if (area > maximum) {
            maximum = area;
            target = (a+b+c) * (1.f/3);
        }
    }
    require(maximum > 0.f, "Empty water surface");
    Camera camera;
    camera.yaw = 0.f;
    camera.pitch = .86f;
    camera.radius = 320.f;
    camera.x = target.x - scene.origin[0];
    camera.y = target.y - scene.origin[1] - 91.f;
    camera.z = target.z - scene.origin[2];
    auto frame = sample(scene, camera, 1.);
    // Use a small white triangle in the first mesh slot. This checks the
    // vertex transforms and firstInstance independently of game assets.
    const auto effect = std::ranges::find(scene.batches, Kind::effect, &Batch::kind);
    const bool rigid = effect != scene.batches.end();
    if (rigid) {
        auto& model = scene.profile.particles.meshes.at(0);
        model.vertices = model.indices = effect->index_count = 3;
        effect->first_index = static_cast<std::uint32_t>(scene.indices.size());
        for (Point p : {Point{-5,-5,0}, Point{5,-5,0}, Point{0,5,0}}) {
            scene.indices.push_back(static_cast<std::uint32_t>(scene.vertices.size()));
            scene.vertices.push_back(Vertex{{p.x, p.y, p.z}, {}, {}, 0, 0, {}, {}});
        }
        auto& image = scene.images.at(effect->textures[0]);
        std::ranges::fill(image.rgba, 255);
    }
    // Two solid-white slots for an isolated blend strip. Preserve the real
    // textures for the three reference flashes and the water below them.
    const auto& particles = scene.profile.particles;
    const auto& catalog = particles.textures;
    require(catalog.size() >= 4, "Missing reference particle slots");
    auto history_slot = static_cast<std::uint32_t>(catalog.size());
    for (const auto& family : particles.families) {
        auto marked = family.history_mask;
        while (marked) {
            const auto child = static_cast<std::size_t>(std::countr_zero(marked));
            marked &= marked - 1;
            require(child < family.slots.size(), "Invalid history child ordinal");
            const std::uint32_t material = family.slots[child];
            require(material < catalog.size(), "Invalid history material slot");
            if (material >= 4 && !catalog[material].volume)
                history_slot = std::min(history_slot, material);
        }
    }
    require(history_slot < catalog.size(), "Missing independent planar history material");
    // At x = +1440, add ~956 px. Repeat reaches the left backing near
    // -1444, while clamping would sample the edge outside either backing.
    constexpr std::array<std::uint8_t, 4> history_texel{191, 128, 224, 192};
    const bool weather = has_weather(scene);
    constexpr std::array<std::string_view, 3> keys{"RAINS", "SNOWSTORM", "CLOUD_T2(2)"};
    std::array<std::uint32_t, 3> weather_slots{};
    unsigned slot = 0, white_volume = 0;
    for (const auto& b : scene.batches) {
        if (b.kind != Kind::particle) continue;
        const auto& shape = catalog.at(slot);
        const auto key = std::ranges::find(keys, name_of(shape.name));
        if (key != keys.end()) {
            auto& image = scene.images.at(b.textures[0]);
            require(!shape.volume && shape.format == 20 && !image.rgba.empty() &&
                    std::ranges::any_of(image.rgba, [](auto v) { return v != 0; }),
                    "Missing BC3 weather image");
            weather_slots[key - keys.begin()] = slot;
            std::ranges::fill(image.rgba, 255);
        } else if (slot == history_slot) {
            auto& image = scene.images.at(b.textures[0]);
            require(!image.volume && image.layers == 1 && image.depth == 1 &&
                    !image.rgba.empty() && image.rgba.size() % history_texel.size() == 0,
                    "Invalid history witness image");
            for (std::size_t p = 0; p < image.rgba.size(); p += history_texel.size())
                std::ranges::copy(history_texel, image.rgba.begin() + p);
        } else if (slot == 1 || (shape.volume && !white_volume && name_of(shape.name) != "PA_IRON_LAR_001")) {
            if (shape.volume) white_volume = slot;
            std::ranges::fill(scene.images.at(b.textures[0]).rgba, 255);
        }
        ++slot;
    }
    require(!weather || std::ranges::none_of(weather_slots, [](auto s) { return s == 0; }),
            "Incomplete weather texture set");
    require(slot == catalog.size() && white_volume && !catalog[1].volume,
            "Missing independent material draws");
    const std::vector<InstanceRange> empty(scene.crowd_count);
    frame.ranges = empty;
    Renderer renderer(nullptr, shaders, scene, glass_width, glass_height);
    const auto capture = [&](Image& image) {
        require(renderer.draw(frame, &image) && image.rgba.size() == std::size_t{glass_width}*glass_height*4,
                "4K material readback failed");
    };
    constexpr int witness_x = 1440, witness_y = -560;
    constexpr int backing_radius = 202, history_radius = 102;
    constexpr Vec4 previous{.875f,.25f,.875f,1.f}, current{.125f,.75f,.125f,1.f};
    // A zero displacement must fail even if history sampling still works.
    constexpr Vec4 unwrapped{.25f,.875f,.375f,1.f};
    constexpr Vec4 history_tint{.75f,.875f,.625f,.75f};
    constexpr unsigned witness_quads = 3;
    std::array<Mat4, 2 * witness_quads> witness{};
    // Match the other controls' plane at distance 100. Place the backing
    // above and to the right, with room for the history sample offset.
    auto& backing = witness[0];
    for (unsigned j = 0; j < 3; ++j)
        backing[j] = frame.eye_time[j] + 72.f * frame.right[j] + 28.f * frame.up[j];
    backing[1] -= 100.f * std::sin(camera.pitch);
    backing[2] += 100.f * std::cos(camera.pitch);
    witness[1] = {-10,10,0,0, 10,10,1,0, -10,-10,0,1, 10,-10,1,1};
    witness[2] = backing;
    for (unsigned j = 0; j < 3; ++j) witness[2][j] -= 144.f * frame.right[j];
    witness[3] = witness[1];
    witness[4] = backing;
    std::ranges::copy(history_tint, witness[4].begin() + 4);
    witness[5] = {-5,5,0,0, 5,5,1,0, -5,-5,0,1, 5,-5,1,1};
    const std::array<ParticleRun, 2> witness_runs{{
        {0, 2, 1, ParticleBlend::alpha}, {2, 1, history_slot, ParticleBlend::alpha, true, true}}};

    Image start, end, flashes;
    frame.units = witness;
    frame.meta[0] = static_cast<std::uint32_t>(witness.size());
    frame.particles = {max_bones, witness_quads};
    frame.particles_drawn = witness_runs;
    frame.history = {1, 1, kStepNs, 0xffffffffu};
    std::ranges::copy(unwrapped, backing.begin() + 4);
    std::ranges::copy(previous, witness[2].begin() + 4);
    capture(start);
    const auto first_history = renderer.history_report();
    frame.eye_time[3] += .375f;
    frame.history.update_ns += kStepNs;
    ++frame.history.serial;  // A consecutive bank across the 32-bit wrap.
    std::ranges::copy(current, backing.begin() + 4);
    std::ranges::copy(current, witness[2].begin() + 4);
    capture(end);
    const auto next_history = renderer.history_report();

    // A volume between two planar draws exercises the pipeline and
    // descriptor switch in the same readback. All three float above the water.
    const auto volume = std::ranges::find_if(catalog, [](const auto& t) {
        return t.volume && name_of(t.name) == "PA_IRON_LAR_001";
    });
    require(volume != catalog.end() && volume->depth == 32, "Missing particle volume");
    const auto index = static_cast<std::uint32_t>(volume - catalog.begin());
    constexpr unsigned material_runs = 9;
    std::array<ParticleRun, material_runs + 2> runs{{
        {0, 1, 0, ParticleBlend::add_scaled}, {1, 1, index, ParticleBlend::alpha},
        {2, 1, 3, ParticleBlend::alpha}, {3, 1, 1, ParticleBlend::alpha},
        {4, 1, 1, ParticleBlend::reverse_one}, {5, 1, white_volume, ParticleBlend::reverse_scaled},
        {6, 1, white_volume, ParticleBlend::reverse_darken},
        {7, 1, 1, ParticleBlend::reverse_attenuated}, {8, 1, white_volume, ParticleBlend::max_scaled}}};
    for (unsigned i = 0; i < witness_runs.size(); ++i) {
        runs[material_runs + i] = witness_runs[i];
        runs[material_runs + i].first += material_runs;
    }
    constexpr unsigned pairs = 2 * (material_runs + witness_quads);
    constexpr unsigned mesh_count = 6;
    std::array<Mat4, pairs + 2 * mesh_count + 6> quads{};
    for (unsigned i = 0; i < 3; ++i) {
        quads[2*i] = {frame.eye_time[0] + 28.f * (float(i) - 1.f),
                      frame.eye_time[1] - 100.f * std::sin(camera.pitch),
                      frame.eye_time[2] + 100.f * std::cos(camera.pitch), .5f / 32.f, 1.f, 0.f, 0.f, 1.f};
        quads[2*i+1] = {-10,10,0,0, 10,10,1,0, -10,-10,0,1, 10,-10,1,1};
    }
    // One opaque backing strip, then five quads with identical source RGBA.
    for (unsigned i = 3; i < material_runs; ++i) {
        const auto x = i == 3 ? 0.f : 24.f * (float(i) - 6.f);
        auto& m = quads[2*i];
        for (unsigned j = 0; j < 3; ++j)
            m[j] = quads[2][j] + x * frame.right[j] - 28.f * frame.up[j];
        const Vec4 rgba = i == 3 ? Vec4{.625f,.5f,.25f,1} : Vec4{.25f,.5f,1,.5f};
        std::copy(rgba.begin(), rgba.end(), m.begin()+4);
        const float w = i == 3 ? 55.f : 5.f;
        quads[2*i+1] = {-w,5,0,0, w,5,1,0, -w,-5,0,1, w,-5,1,1};
    }
    std::ranges::copy(witness, quads.begin() + 2 * material_runs);
    frame.particles_drawn = runs;
    frame.particles = {max_bones, pairs / 2};
    // Identical counter-clockwise triangles exercise both cull directions
    // without a new frame. The last would leak above center if culling failed.
    namespace sampling = n3::mission::mesh_sampling;
    // An opaque one in the middle, under a mesh that fails its alpha test and in
    // front of one that its depth must hide.
    const std::array<EffectRun, mesh_count> meshes{{
        {0, 1, 0, ParticleBlend::alpha, true, 0, EffectCull::none, true},
        {1, 1, 0, ParticleBlend::alpha, true, sampling::clamp_u | sampling::clamp_v | sampling::anisotropic,
         EffectCull::clockwise},
        {2, 1, 0, ParticleBlend::add, false, sampling::base_level},
        {3, 1, 0, ParticleBlend::reverse_scaled, false,
         sampling::clamp_u | sampling::mirror_u | sampling::nearest | sampling::nearest_mip},
        {4, 1, 0, ParticleBlend::add_scaled, false, 0, EffectCull::counter_clockwise},
        {5, 1, 0, ParticleBlend::alpha, true}}};
    if (rigid) {
        frame.effects_drawn = meshes;
        frame.particles[2] = max_bones + pairs;
        frame.particles[3] = static_cast<std::uint32_t>(meshes.size());
        for (unsigned i = 0; i < meshes.size(); ++i) {
            auto& world = quads[pairs + 2*i];
            world = identity;
            const unsigned column = i == 1 ? 0 : i == 3 ? 2 : 1;
            const float away = i == 5 ? .1f : 0.f;  // Of the distance to the eye.
            for (unsigned j = 0; j < 3; ++j) {
                world[j] = frame.right[j];
                world[4+j] = frame.up[j];
                world[12+j] = quads[2 * column][j] + 28.f * frame.up[j];
                world[12+j] += away * (world[12+j] - frame.eye_time[j]);
            }
            // The third triangle must fail its alpha test, even with additive RGB.
            quads[pairs + 1 + 2*i] = {1,0,1, i == 2 ? 0.f : 1.f, 1.f/255.f};
        }
        // Half its alpha, over a reference of 127, must not mix it with the water.
        quads[pairs + 1] = {0,1,0, .5f, 127.f/255.f};
    }
    // In the free top band of the existing third image, exercise all three
    // vertex paths. One triangle, a clip-space strip and a quarter-turn
    // billboard must land at three separate positions with distinct colors.
    constexpr std::array<Vec4, 3> colors{{{.125f,.625f,1.f,1.f}, {1.f,.625f,.25f,1.f},
                                         {.625f,1.f,.125f,1.f}}};
    constexpr unsigned weather_base = pairs + 2 * mesh_count;
    if (weather) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto kind = static_cast<WeatherKind>(i);
            const auto base = weather_base + i*2;
            frame.weather[i] = {kind, weather_slots[i], static_cast<std::uint32_t>(max_bones + base),
                                1, colors[i],
                                {0.f, 1.f, 1.f, 0.f}, 1.f/255, ParticleBlend::alpha,
                                EffectCull::none, static_cast<std::uint8_t>(i ? 3 : 15), i != 1};
            for (unsigned j = 0; j < 4; ++j) {
                const float x = (j & 1) ? 3.f : -3.f, y = j < 2 ? 3.f : -3.f;
                auto* point = quads[base].data() + j*4;
                auto* extra = quads[base+1].data() + j*4;
                if (kind == WeatherKind::snow) {
                    point[0] = x * 40.f / glass_width;
                    point[1] = (45.f + y) * 40.f / glass_height;
                } else {
                    const bool fog = kind == WeatherKind::fog;
                    const float u = fog ? 18.f : -18.f + (j ? x : 0.f);
                    const float v = fog ? 45.f : 45.f + (j ? -3.f : 3.f);
                    for (unsigned k = 0; k < 3; ++k)
                        point[k] = quads[2][k] + u * frame.right[k] + v * frame.up[k];
                    if (fog) {
                        point[1] -= 1.f;
                        extra[0] = x;
                        extra[1] = y;
                    }
                }
            }
        }
        frame.weather_count = 3;
    }
    frame.meta[0] = weather ? static_cast<std::uint32_t>(quads.size()) : rigid ? weather_base : pairs;
    frame.units = std::span(quads).first(frame.meta[0]);
    frame.history.update_ns += 2 * kStepNs;
    frame.history.serial += 2;  // Missing bank, with the same visit and camera.
    capture(flashes);
    const auto cut_history = renderer.history_report();

    // History outputs saturate(H.rgb * C.rgb + T.b - 1), with alpha C.a * T.a.
    // The alpha pipeline uses SRC_ALPHA and ONE_MINUS_SRC_ALPHA for RGB.
    Vec4 expected_history{};
    const float alpha = history_tint[3] * (history_texel[3] / 255.f);
    for (unsigned j = 0; j < 3; ++j) {
        const float old = std::round(previous[j] * 255.f) / 255.f;
        const float now = std::round(current[j] * 255.f) / 255.f;
        const float source = std::clamp(old * history_tint[j] + history_texel[2] / 255.f - 1.f, 0.f, 1.f);
        expected_history[j] = source * alpha + now * (1.f - alpha);
    }
    const auto rgb_matches = [&](const Image& image, int dx, int dy, const Vec4& expected) {
        const auto p = 4 * ((glass_height/2 + witness_y + dy) * glass_width + glass_width/2 + witness_x + dx);
        for (unsigned j = 0; j < 3; ++j)
            if (std::abs(float(image.rgba[p+j]) - 255.f * expected[j]) > 2.f) return false;
        return true;
    };
    unsigned history_samples = 0;
    for (int y = -32; y <= 32; y += 16)
        for (int x = -32; x <= 32; x += 16)
            history_samples += rgb_matches(start, x, y, unwrapped) &&
                               rgb_matches(end, x, y, expected_history) &&
                               rgb_matches(flashes, x, y, current);
    const bool backing_colors = rgb_matches(start, 150, 0, unwrapped) &&
                                rgb_matches(end, 150, 0, current) &&
                                rgb_matches(flashes, 150, 0, current);
    // RGB8 UNORM allows a small rounding difference at each blend.
    constexpr std::array<Point, 5> expected{{{.375f,0,0}, {.5f,.25f,0}, {.3125f,.25f,.125f},
                                            {.1875f,0,0}, {.625f,.5f,.5f}}};
    unsigned matched = 0;
    for (int i = 0; const auto value : expected) {
        auto p = 4 * ((glass_height/2 + 560) * glass_width + glass_width/2 + 480*(i++ - 2));
        bool ok = true;
        for (float channel : {value.x, value.y, value.z})
            ok &= std::abs(float(flashes.rgba[p++]) - 255.f * channel) <= 2.f;
        matched += ok;
    }
    unsigned near_mesh = 0, overlay_mesh = 0, solid_mesh = 0;
    unsigned animated = 0, left = 0, right = 0, middle = 0, leaked = 0;
    unsigned history_pixels = 0;
    std::array<unsigned, 3> weather_pixels{};
    for (int y = 0; y < glass_height; ++y) {
        for (int x = 0; x < glass_width; ++x) {
            const auto p = (y*glass_width + x)*4;
            const auto changed = [&](const Image& image) {
                return !std::equal(end.rgba.begin()+p, end.rgba.begin()+p+3, image.rgba.begin()+p);
            };
            const int dx = x - glass_width/2;
            const int dy = y - glass_height/2;
            const int hx = std::abs(dx - witness_x), hy = std::abs(dy - witness_y);
            const bool in_backing = hx <= backing_radius && hy <= backing_radius;
            const bool wrapped_backing = std::abs(dx + witness_x) <= backing_radius && hy <= backing_radius;
            if (!in_backing && !wrapped_backing) animated += changed(start);
            if (!changed(flashes)) continue;
            if (weather && std::abs(dy + 900) <= 62) {
                const unsigned id = dx < -180 ? 0 : dx > 180 ? 2 : 1;
                const int delta = dx - (int(id)-1)*360;
                if (std::abs(delta) <= 62) {
                    ++weather_pixels[id];
                    continue;
                }
            }
            if (in_backing) {
                if (hx <= history_radius && hy <= history_radius) ++history_pixels;
                else ++leaked;
                continue;
            }
            if (std::abs(dy - 560) <= 102 && std::abs(dx) <= 1102) continue;
            if (rigid && std::abs(dy + 560) <= 102 && std::abs(std::abs(dx) - 560) <= 102)
                ++(dx < 0 ? near_mesh : overlay_mesh);
            // The water behind refracts the opaque one a few pixels past its edges.
            else if (rigid && std::abs(dy + 560) <= 130 && std::abs(dx) <= 130) ++solid_mesh;
            else if (std::abs(dy) > 202) ++leaked;
            else if (std::abs(dx) <= 202) ++middle;
            else if (std::abs(std::abs(dx) - 560) <= 202) ++(dx < 0 ? left : right);
            else ++leaked;
        }
    }
    if (weather) {
        std::cout << "weather_rain=" << weather_pixels[0] << " weather_snow=" << weather_pixels[1]
                  << " weather_fog=" << weather_pixels[2] << '\n';
        for (int i = 0; i < 3; ++i) {
            const unsigned expected_pixels = i == 0 ? 7200 : 14400;
            require(weather_pixels[i] > expected_pixels * 9 / 10 &&
                    weather_pixels[i] < expected_pixels * 11 / 10 &&
                    rgb_matches(flashes, (i-1)*360 - witness_x, -900 - witness_y, colors[i]),
                    "Wrong coverage or center color for a weather draw");
        }
    }
    std::cerr << "materials VF_AS 3840x2160 water=" << animated << " add=" << left
              << " alpha=" << right << " outside=" << leaked << " volume=" << middle
              << " z_mesh=" << near_mesh << " overlay_mesh=" << overlay_mesh
              << " solid_mesh=" << solid_mesh << " blends=" << matched << '\n';
    unsigned history_frame = 0;
    for (const auto& report : {first_history, next_history, cut_history}) {
        ++history_frame;
        std::cout << "history_" << history_frame << "_copied=" << report.copied
                  << " history_" << history_frame << "_drawn=" << report.drawn
                  << " history_" << history_frame << "_skipped=" << report.skipped << ' ';
    }
    std::cout << "history_samples=" << history_samples << " history_pixels=" << history_pixels << '\n';
    require(!first_history.copied && !first_history.drawn && first_history.skipped == 1 &&
            next_history.copied == 1 && next_history.drawn == 1 && !next_history.skipped &&
            !cut_history.copied && !cut_history.drawn && cut_history.skipped == 1,
            "Wrong history decisions for initial, consecutive or discontinuous bank");
    require(backing_colors && history_samples == 25 && history_pixels > 30000,
            "Unexpected history source, coverage or rejected-bank color");
    require(matched == expected.size(), "Incorrect subtractive or MAX blend");
    require(!rigid || (near_mesh > 1024 && overlay_mesh > 1024 && solid_mesh > 1024), "Missing rigid effects");
    if (rigid) {
        // White texels times (1,0,1,1) replace the left color and are
        // subtracted from the right one, which keeps only its green.
        const auto at = [](int dx) {
            return 4 * ((glass_height/2 - 560) * glass_width + glass_width/2 + dx);
        };
        const auto close = [](int a, int b) { return std::abs(a - b) <= 2; };
        const auto* near = flashes.rgba.data() + at(-560);
        const auto* wet = flashes.rgba.data() + at(560);
        const auto* below = end.rgba.data() + at(560);
        require(close(near[0], 255) && close(near[1], 0) && close(near[2], 255) &&
                close(wet[0], 0) && close(wet[1], below[1]) && close(wet[2], 0),
                "Wrong color for an alpha or subtractive rigid effect");
        const auto* solid = flashes.rgba.data() + at(0);
        require(close(solid[0], 0) && close(solid[1], 255) && close(solid[2], 0),
                "An opaque rigid effect blended, or left its depth unwritten");
    }
    require(animated > 1024 && left > 512 && right > 512 && middle > 64 && !leaked,
            "Missing animated water or misplaced particles");
}

void keep_glass_control(Scene& scene, Batch ground, Batch glass, Batch companion) {
    ground.index_count = 3;
    glass.crowd = 1;
    companion.crowd = 2;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<Mat4> instances;
    std::vector<Image> images;
    std::map<std::uint32_t, std::uint32_t> textures;
    scene.batches = {ground, glass, companion};
    for (auto& batch : scene.batches) {
        const auto ids = std::span(scene.indices).subspan(batch.first_index, batch.index_count);
        const auto [low, high] = std::ranges::minmax(ids);
        const auto base = static_cast<std::uint32_t>(vertices.size());
        vertices.insert(vertices.end(), scene.vertices.begin()+low, scene.vertices.begin()+high+1);
        batch.first_index = static_cast<std::uint32_t>(indices.size());
        for (auto id : ids) indices.push_back(base + (id-low));
        instances.push_back(scene.instances[batch.first_instance]);
        batch.first_instance = static_cast<std::uint32_t>(instances.size()-1);
        batch.instance_count = 1;
        for (auto& texture : batch.textures) {
            const auto [it, added] = textures.try_emplace(texture, static_cast<std::uint32_t>(images.size()));
            if (added) images.push_back(std::move(scene.images[texture]));
            texture = it->second;
        }
    }
    scene.vertices = std::move(vertices);
    scene.indices = std::move(indices);
    scene.instances = std::move(instances);
    for (auto& index : scene.environment_cubes) {
        const auto [cube, added] = textures.try_emplace(index, static_cast<std::uint32_t>(images.size()));
        if (added) images.push_back(std::move(scene.images[index]));
        index = cube->second;
    }
    // Flat grey, as the loader does without a particle pack.
    scene.screen_textures.fill(static_cast<std::uint32_t>(images.size()));
    images.push_back({1, 1, std::vector<std::uint8_t>(4, 128)});
    scene.images = std::move(images);
    scene.particle_pack = false;
    scene.profile.particles = {};
    scene.crowd_count = 2;
    scene.instance_capacity = scene.unit_matrices = 4;
}

struct PixelBox {
    int left, top, right, bottom;
    int width() const { return right-left; }
    int height() const { return bottom-top; }
    float center_x() const { return .5f*(left+right); }
    bool contains(int x, int y) const { return x >= left && x < right && y >= top && y < bottom; }
};

PixelBox glass_box(const Frame& frame, float lateral, float distance, float radius) {
    const auto& m = frame.camera;
    const float fx = .5f * glass_width * std::hypot(m[0], m[4], m[8]);
    const float fy = .5f * glass_height * std::hypot(m[1], m[5], m[9]);
    const float x = .5f*glass_width + fx*lateral/distance, y = .5f*glass_height;
    const float dx = fx*radius*(1.f+std::abs(lateral)/distance)/(distance-radius);
    const float dy = fy*radius/(distance-radius);
    require(x-dx >= 3.f && x+dx < glass_width-3.f && y-dy >= 3.f && y+dy < glass_height-3.f,
            "Sphere footprint approaches a clip edge");
    return {int(std::floor(x-dx))-2, int(std::floor(y-dy))-2,
            int(std::ceil(x+dx))+2, int(std::ceil(y+dy))+2};
}

float glass_difference(const Image& off, const Image& on, PixelBox visible, PixelBox hidden,
                       PixelBox revealed, const char* side) {
    constexpr auto bytes = std::size_t{glass_width} * glass_height * 4;
    require(off.width == glass_width && off.height == glass_height && off.rgba.size() == bytes &&
            on.width == off.width && on.height == off.height && on.rgba.size() == bytes,
            "Unexpected 4K glass readback");
    require(visible.right <= hidden.left || hidden.right <= visible.left, "Glass control boxes overlap");
    PixelBox drawn{glass_width, glass_height, 0, 0};
    unsigned count = 0, leak = 0, outside = 0, contrast = 0;
    for (int y = 0; y < glass_height; ++y) {
        for (int x = 0; x < glass_width; ++x) {
            const auto p = 4*(std::size_t(y)*glass_width+x);
            if (std::abs(int(off.rgba[p])-on.rgba[p]) <= 1 &&
                std::abs(int(off.rgba[p+1])-on.rgba[p+1]) <= 1 &&
                std::abs(int(off.rgba[p+2])-on.rgba[p+2]) <= 1) continue;
            leak += hidden.contains(x, y);
            contrast += revealed.contains(x, y);
            if (!visible.contains(x, y)) { ++outside; continue; }
            ++count;
            drawn = {std::min(drawn.left, x), std::min(drawn.top, y),
                     std::max(drawn.right, x+1), std::max(drawn.bottom, y+1)};
        }
    }
    std::cerr << "glass VG_TY " << side << " visible=" << count << " occluded=" << leak
              << " reveal=" << contrast << " outside=" << outside
              << " projected=" << visible.width() << 'x' << visible.height();
    if (count) std::cerr << " observed=" << drawn.width() << 'x' << drawn.height();
    std::cerr << '\n';
    require(!leak && !outside, "Sphere changed a covered or unrelated pixel");
    require(count >= unsigned(visible.width()*visible.height()/10) &&
            contrast >= unsigned(revealed.width()*revealed.height()/10) &&
            10*drawn.width() >= 6*visible.width() && 10*drawn.height() >= 6*visible.height(),
            "Sphere lacks coverage at its projected size");
    return drawn.center_x();
}

void check_glass(Scene& scene, const std::filesystem::path& shaders) {
    const auto land = std::ranges::find(scene.batches, Kind::terrain, &Batch::kind);
    const auto glass = std::ranges::find(scene.batches, Kind::waterglass, &Batch::kind);
    const auto companion = std::ranges::find(scene.batches, Kind::ryvius, &Batch::kind);
    const auto* type = scene.profile.unit(kWaterBomb);
    const auto* orb = scene.profile.unit(kRyvius);
    require(land != scene.batches.end() && land->index_count >= 3 &&
            glass != scene.batches.end() && glass->crowd && companion != scene.batches.end() &&
            companion->crowd && type && orb && orb->rig == type->rig, "Missing VG_TY glass control data");
    const auto palette = scene.rigs.at(type->rig).base;
    const auto a = terrain_vertex(scene, *land, 0), b = terrain_vertex(scene, *land, 1),
               c = terrain_vertex(scene, *land, 2);
    const auto u = b-a, v = c-a;
    const Point cross{u.y*v.z-u.z*v.y, u.z*v.x-u.x*v.z, u.x*v.y-u.y*v.x};
    const float ab = u.length(), ac = v.length(), bc = (c-b).length();
    const float perimeter = ab+ac+bc, area = cross.length();
    const float inradius = area/perimeter;
    require(std::abs(cross.y) > 0.f && inradius > 16.f && inradius < 1000.f,
            "The first terrain triangle cannot enclose the control");
    const Point normal = cross*((cross.y > 0.f ? 1.f : -1.f)/area);
    const Point center = (a*bc + b*ac + c*ab)*(1.f/perimeter);
    keep_glass_control(scene, *land, *glass, *companion);

    Camera camera;
    camera.yaw = std::atan2(-normal.x, -normal.z);
    camera.pitch = std::atan2(normal.y, std::hypot(normal.x, normal.z));
    camera.radius = 4.f*inradius;
    camera.x = center.x-scene.origin[0];
    camera.y = center.y-scene.origin[1]-91.f;
    camera.z = center.z-scene.origin[2];
    auto frame = sample(scene, camera, 0.);
    require(frame.bones.at(palette) == identity, "WaterBomb rigid palette is not identity");
    const Point right{frame.right[0], frame.right[1], frame.right[2]};
    const float radius = .20f*inradius, depth = .75f*inradius, shift = .42f*inradius;
    const float near = camera.radius-depth, far = camera.radius+depth;
    const float hidden_shift = shift*far/near, scale = radius/(body_radius+crest_bound);
    // The camera is on the triangle normal. Each far sphere's ray cone fits
    // into the plane's incenter disk, and the entire near sphere is in front.
    require(hidden_shift+radius < inradius && depth > radius, "Invalid glass occluder geometry");

    std::array<Mat4, 4> roots{}, placements{identity, identity, identity, identity};
    for (std::size_t i = 0; i < placements.size(); ++i) {
        placements[i][3] = static_cast<float>(palette);
        placements[i][7] = static_cast<float>(max_bones+i);
    }
    const auto root = [&](float x, float z) {
        const auto p = center+right*x+normal*z;
        return Mat4{scale,0,0,0, 0,scale,0,0, 0,0,scale,0, p.x,p.y,p.z,1};
    };
    roots = {root(-shift, depth), root(0.f, -depth), root(shift, depth), root(-hidden_shift, -depth)};
    std::array<InstanceRange, 2> ranges{};
    frame.meta[0] = 4;
    frame.units = roots;
    frame.placements = placements;
    frame.ranges = ranges;
    // A distinct, uniform backdrop makes a missing screen sample detectable at
    // normal incidence, independently of the map's daylight and baked colors.
    constexpr std::array tint{17, 219, 83};
    frame.fog = {tint[0]/255.f, tint[1]/255.f, tint[2]/255.f, 1.f};
    frame.fog_depth = {1.f, 1.f, 0.f, 0.f};

    Renderer renderer(nullptr, shaders, scene, glass_width, glass_height);
    Image off, on;
    require(renderer.draw(frame, &off), "Offscreen glass control readback failed");
    // First Ryvius alone. Keep it in the next image to check both draw calls
    // together. Only the new near sphere may change any pixel in each pair.
    const auto measure = [&](std::size_t material, int sign, float hidden_x, const char* side) {
        ranges[material] = {static_cast<std::uint32_t>(2*material), 2};
        const auto visible = glass_box(frame, sign*shift, near, radius);
        const auto covered = glass_box(frame, hidden_x, far, radius);
        const auto revealed = glass_box(frame, sign*hidden_shift, far, radius);
        require(renderer.draw(frame, &on), "Offscreen active glass readback failed");
        return glass_difference(off, on, visible, covered, revealed, side);
    };
    const float right_x = measure(1, 1, -hidden_shift, "Ryvius-right");
    std::swap(off, on);
    const float left = measure(0, -1, 0.f, "WaterBomb-left");
    const auto expected_left = glass_box(frame, -shift, near, radius);
    const auto expected_right = glass_box(frame, shift, near, radius);
    const float actual = right_x-left, expected = expected_right.center_x()-expected_left.center_x();
    require(expected >= 64.f && std::abs(actual-expected) <= .2f*expected_left.width(),
            "Projected separation does not match the two submitted roots");
    int error = 0;
    for (int y = glass_height/2 - 2; y <= glass_height/2 + 2; ++y) {
        for (int x = int(expected_left.center_x()) - 2; x <= int(expected_left.center_x()) + 2; ++x) {
            const auto p = 4*(std::size_t(y)*glass_width+x);
            for (std::size_t c = 0; c < tint.size(); ++c) {
                require(std::abs(int(off.rgba[p+c]) - tint[c]) <= 1, "Invalid backdrop control");
                error = std::max(error, std::abs(int(on.rgba[p+c]) - tint[c]));
            }
        }
    }
    require(error <= 12, "WaterBomb center does not transmit the control background");
    std::cerr << "glass VG_TY ok 3840x2160 center_error=" << error << " scale=" << scale << " separation_px=" << actual
              << " expected_separation_px=" << expected << " rgb_tolerance=1 device=" << renderer.device() << '\n';
}

// The opening scene is below the visibility threshold. Use the dense forest,
// preserving the camera, geometry, wave phase, materials and shadow transform.
// No scripted actors are synthesized for this static visibility comparison.
void check_visibility(const SceneFiles& files, const std::filesystem::path& shaders) {
    constexpr auto key = map_key("YW_IN");
    require(files.contains(key), "Missing YW_IN visibility control");
    auto scene = load_mission(key, files.at(key));
    const std::vector<InstanceRange> empty(scene.crowd_count);
    auto frame = sample(scene, Camera{}, 1.);
    frame.ranges = empty;
    const auto capture = [&](Image& result) {
        Renderer renderer(nullptr, shaders, scene, glass_width, glass_height);
        require(renderer.draw(frame, &result), "Offscreen visibility control readback failed");
        require(result.rgba.size() == std::size_t{glass_width}*glass_height*4,
                "Invalid visibility control dimensions");
        return renderer.skipped_by_splits();
    };

    Image clipped, reference;
    const auto omitted = capture(clipped);
    require(omitted > 0, "Visibility control did not exercise interior splits");
    // In the renderer a zero profile key disables the static visibility index.
    // This private, already-loaded scene is discarded after the two captures.
    scene.profile.key = 0;
    require(!capture(reference), "Unexpected static splits in the reference draw");
    const auto& pixels = reference.rgba;
    std::size_t changed = 0, detail = 0;
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        const auto rgb = pixels.data() + i;
        changed += !std::equal(rgb, rgb+3, clipped.rgba.data()+i);
        detail += !std::equal(rgb, rgb+3, pixels.data());
    }
    std::cerr << "visibility YW_IN 3840x2160 changed=" << changed << " split_triangles=" << omitted
              << " nonuniform=" << detail << '\n';
    require(detail > glass_width * glass_height / 10, "Empty forest control");
    require(!changed, "Static clipping changed the forest or its shadows");
}

// Each element alone over the same picture. It changes pixels around its place
// and nowhere else. The flare needs its sun in view. VF_IN has all of the elements
// but the whirl of sparks and the orbs, which need a mission with their models.
void check_extras(Stream& stream, const Scene& scene, std::string_view map, const std::filesystem::path& shaders,
                  std::uint32_t serial) {
    Renderer renderer(nullptr, shaders, scene, glass_width, glass_height);
    Frame frame;
    const auto capture = [&](unsigned wanted, View view, Image& image) {
        // The first bank of a visit is drawn alone, with every clock at zero.
        stream.end_session(true);
        offer(stream, scene, serial, true, [&](World& w) { place_elements(w, scene, wanted, view); });
        Battle battle(scene);
        Picture pic;
        require(battle.build(stream, 1'000'000'000 + serial++ * kStepNs, frame, pic) == SampleResult::ok &&
                renderer.draw(frame, &image), "Offscreen control of the extra elements failed");
        require(image.rgba.size() == std::size_t{glass_width}*glass_height*4, "Invalid element control dimensions");
    };
    struct Case {
        std::string_view name;
        unsigned element;
        float height, radius;  // Of a sphere around it, over the ground.
        View view{};
    };
    constexpr View sky{-.35f, 0.f}, floor{.6f, 0.f}, near{-.35f, 60.f}, far{.15f, 9000.f};
    std::vector<Case> cases;
    if (scene.profile.key == map_key("VF_IN")) cases = {
        Case{"lamp", kLamp, 0.f, 90.f}, Case{"rings", kRing, 0.f, 120.f}, Case{"arrow", kArrow, 300.f, 150.f},
        Case{"ribbon", kRibbon, 100.f, 130.f}, Case{"shot", kShot, 100.f, 130.f},
        Case{"blade", kBlade, 100.f, 130.f}, Case{"sprite", kSprite, 150.f, 50.f},
        Case{"shafts", kShaft, 150.f, 200.f}, Case{"stones", kStone, 30.f, 200.f},
        Case{"flare", kFlare, 0.f, 0.f, sky}, Case{"hidden_flare", kFlare, 0.f, 0.f, floor},
        Case{"water", kWater, 140.f, 240.f}, Case{"liquid", kLiquid, 140.f, 240.f}};
    if (scene.spark_points[1]) cases.push_back({"sparks", kSpark, 100.f, 5000.f, far});
    for (const bool second : {false, true})
        if (orb_model(scene, second) != scene.profile.scene_models.end())
            cases.push_back({second ? "second_orb" : "orb", second ? kSecondOrb : kOrb, 150.f, 20.f, near});
    const float x = scene.origin[0], z = scene.origin[2], y = scene.ground.at(x, z);
    Image before, after;
    std::string failed;
    for (const auto& test : cases) {
        capture(0, test.view, before);
        capture(test.element, test.view, after);
        const auto& m = frame.camera;
        const float h = y + test.height;
        const auto clip = [&](int k) { return m[k]*x + m[4+k]*h + m[8+k]*z + m[12+k]; };
        const bool flare = test.element == kFlare;
        const float w = clip(3), cx = (clip(0)/w*.5f + .5f) * glass_width, cy = (clip(1)/w*.5f + .5f) * glass_height;
        const float reach = .5f * glass_height * std::hypot(m[1], m[5], m[9]) * test.radius / (w - test.radius);
        std::size_t inside = 0, outside = 0;
        for (int j = 0; j < glass_height; ++j)
            for (int i = 0; i < glass_width; ++i) {
                const auto p = 4*(std::size_t(j)*glass_width + i);
                if (std::equal(before.rgba.begin()+p, before.rgba.begin()+p+3, after.rgba.begin()+p)) continue;
                ++(flare || std::hypot(float(i) - cx, float(j) - cy) <= reach ? inside : outside);
            }
        std::cerr << "extras " << map << ' ' << test.name << " changed=" << inside << " outside=" << outside << '\n';
        const bool hidden = test.name == "hidden_flare";
        if (outside || (hidden ? inside > 0 : inside < 1024)) (failed += ' ') += test.name;
    }
    if (!failed.empty()) throw std::runtime_error("Extra elements missing or out of place:" + failed);
}

// The map stores ambient, diffuse and specular in that order. Its ambient is
// the brightest of the three here, so that a rotated read shows.
void check_light(const Scene& scene) {
    const auto close = [](float a, double b) { return std::abs(a - b) < .001; };
    require(close(scene.ambient[0], 1.2) && close(scene.direct[0], .898) && close(scene.specular[0], .898),
            "Rotated VF_IN light colours");
    require(close(scene.fog[2], .518) && close(scene.fog_depth[0], 60000.) &&
            std::abs(1.f/scene.fog_depth[1] - 59900.f) < 1.f, "Invalid VF_IN fog");
}
}  // namespace

int main(int argc, char** argv) {
    const bool glass = argc == 4 && std::string_view(argv[2]) == "--glass";
    const bool visibility = argc == 4 && std::string_view(argv[2]) == "--visibility";
    const bool materials = argc == 4 && std::string_view(argv[2]) == "--materials";
    const bool extras = argc == 4 && std::string_view(argv[2]) == "--extras";
    if (argc != 2 && !glass && !visibility && !materials && !extras) {
        std::cerr << "Usage: n3_mission_check PRIVATE_CAMPAIGN_DIRECTORY [--glass|--visibility|--materials|--extras SHADER_DIRECTORY]\n";
        return 2;
    }
    try {
        if (visibility) {
            check_visibility(scene_files(argv[1]), argv[3]);
            return 0;
        }
        auto stream = std::make_unique<Stream>();
        stream->campaign = true;
        if (extras) {
            constexpr auto key = map_key("VF_IN");
            const auto files = scene_files(argv[1]);
            require(files.contains(key), "Missing VF_IN for the extra elements");
            for (const auto& [map, path] : files) {
                if (map != key && map != map_key("PH_DW") && map != map_key("CED01") && map != map_key("PFVED")) continue;
                check_extras(*stream, load_mission(map, path), path.stem().string(), argv[3], 0);
            }
            return 0;
        }
        unsigned failed = 0, serial = 0;
        bool glass_seen = false, materials_seen = false;
        for (const auto& [key, path] : scene_files(argv[1])) {
            const bool selected = glass && key == glass_map;
            glass_seen |= selected;
            try {
                auto scene = load_mission(key, path);
                if (key == map_key("VF_IN")) check_light(scene);
                check(*stream, scene, serial);
                check_veil(*stream, scene, serial + 14);
                check_remains(*stream, scene, serial + 16);
                check_elements(*stream, scene, serial + 18);
                if (materials && key == water_map) {
                    materials_seen = true;
                    check_materials(scene, argv[3]);
                }
                std::cout << path.stem().string() << " ok " << scene.profile.player.type << ' '
                          << scene.profile.types.size() << ' ' << scene.bone_count << '\n';
                if (selected) {
                    try {
                        check_glass(scene, argv[3]);
                    } catch (const std::exception& e) {
                        std::cerr << "glass VG_TY failed: " << e.what() << '\n';
                        ++failed;
                    }
                }
            } catch (const std::exception& e) {
                std::cerr << path.stem().string() << " failed: " << e.what() << '\n';
                ++failed;
            }
            serial += 19;  // More banks than any map uses.
        }
        if (materials && !materials_seen) {
            std::cerr << "Missing VF_AS for water and particles\n";
            ++failed;
        }
        if (glass && !glass_seen) {
            std::cerr << "glass VG_TY failed: missing VG_TY in the campaign directory\n";
            ++failed;
        }
        return failed ? 1 : 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
