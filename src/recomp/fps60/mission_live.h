#pragma once

// Called on U's stack immediately before ready, while the finished bank is
// still private. No access to memory or actor lifetimes from the presenter.
#include "mission_roster.h"
#include "mission_stream.h"
#include "mission_attachment.h"
#include "mission_sword.h"
#include "mission_appearance.h"
#include "mission_cloth.h"
#include "mission_atmosphere.h"
#include "mission_ryvius.h"
#include "mission_projectile.h"
#include "mission_prop.h"
#include "mission_cinema.h"
#include "mission_drops.h"
#include "mission_effect_classes.h"
#include "mission_ground.h"
#include "mission_unit.h"

#include <chrono>

namespace n3::mission {

inline std::uint64_t monotonic_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

template<class Memory>
Result read_world(const Memory& reader, World& world, Observed& obs) {
    auto& hero = world.hero;
    hero.time_ns = obs.start_ns;
    hero.status = read_sample(reader, hero.sample, &world.camera);
    world.player = Presence::drawn;
    obs.player = static_cast<std::uint32_t>(hero.status);
    if (hero.status != Status::ok) return Result::player;
    obs.serial = hero.sample.serial;
    obs.hero_flags = hero.sample.flags;
    if (!(hero.sample.flags & kCameraValid)) return Result::camera;
    if (!is_mission(reader, "VF_IN.BSMAP") && !is_mission(reader, "VF_IN"))
        return Result::other_map;

    // Keep the V4 stack allocation at the opening's original bound.
    std::array<RosterEntry, 1024> roster;
    Roster info{};
    const auto status = read_roster(reader, roster, info);
    obs.roster = static_cast<std::uint32_t>(status);
    obs.groups = info.groups;
    obs.squads = info.squads;
    obs.foreign = info.foreign;
    obs.ambiguous = info.ambiguous;
    obs.rejected = info.rejected;
    obs.actors = info.count;
    world.simulation = obs.simulation = info.simulation;
    if (status != RosterStatus::ok || info.serial != obs.serial || info.groups != 29)
        return Result::roster;
    if (info.halted) return Result::halted;

    world.weapon = obs.weapon = read_weapon(reader);
    obs.trail_status = static_cast<std::uint32_t>(read_trail(reader, world.trail));
    obs.trail_kind = world.trail.kind;
    obs.trail_flags = world.trail.flags;
    obs.clip = world.trail.clip;
    obs.cursor = world.trail.cursor;
    obs.trail_life = world.trail.life;

    UnitStep step;
    if (begin_units(reader, step) != UnitStatus::ok || step.step.serial != obs.serial)
        return Result::bank;

    for (const auto& e : std::span(roster).first(info.count)) {
        obs.active += e.active;
        if (e.group == 1 || e.group == 25) obs.guards[e.group == 25] = e.kind;
        // Stop on reinforcements outside the supported scene. The normal
        // renderer already knows how to draw the rest of the mission.
        if (!(e.group >= 1 && e.group <= 19) && e.group != 25) {
            ++obs.outside;
            continue;
        }
        const auto index = e.kind == 7 ? 0u : e.kind == 85 ? 1u : e.kind == 13 ? 2u : 3u;
        const std::uint32_t joints = e.kind == 35 ? 91 : 24;
        if (world.matrices + joints > kMaxPalette || world.size == kMaxUnits)
            return Result::capacity;
        UnitPose pose{};
        const auto got = read_unit(reader, step, {e.actor, e.handle, e.kind}, pose,
                                   std::span(world.palettes).subspan(world.matrices, joints));
        ++obs.unit_status[static_cast<std::size_t>(got)];
        if (got != UnitStatus::ok) {
            // Record scalar type information for only the first mismatch,
            // never a guest pointer, handle, model name or raw skeleton.
            if (!obs.fault_group) {
                obs.fault_group = e.group;
                obs.fault_slot = e.slot;
                obs.fault_kind = e.kind;
                if (got == UnitStatus::wrong_kind || got == UnitStatus::bad_skeleton)
                    reader.Word(std::uint64_t{e.actor} + 300, obs.fault_class);
                if (got == UnitStatus::bad_skeleton) {
                    std::uint32_t object{}, rig{};
                    if (detail::Resolve(reader, step.objects, e.object, object) &&
                        reader.Word(std::uint64_t{object} + 220, rig) && rig)
                        reader.Word(std::uint64_t{rig} + 12, obs.fault_joints);
                }
            }
            continue;
        }
        ++obs.by_kind[index];
        if (!root_valid(pose)) {
            obs.active_no_root += e.active;
            continue;
        }
        ++obs.roots;
        if (pose.flags & kUnitDead) ++obs.dead;
        const auto count = palette_valid(pose) ? pose.joints : 0;
        world.units[world.size++] = {e.group, e.slot, e.kind, e.handle, pose.flags,
                                     world.matrices, count, pose.root};
        world.matrices += count;
        if (count) ++obs.posed[index];
    }
    if (end_units(reader, step) != UnitStatus::ok) return Result::bank;
    if (obs.outside) return Result::other_wave;
    if (!world.size) return Result::no_units;
    if (info.ambiguous || info.rejected || obs.unit_status[0] != info.count)
        return Result::incomplete;
    return Result::ok;
}

inline constexpr std::uint32_t kScriptDispatcher = 0x82B59064;

struct ScriptView {
    std::uint32_t input{}, owner{}, controller{}, flags{}, number{};
    bool operator==(const ScriptView&) const = default;
};

template<class Memory>
std::optional<ScriptView> read_script_view(const Memory& read) noexcept {
    ScriptView view;
    std::array<std::uint8_t, 2> block, mode;
    if (!read.Word(0x82B6007C, view.input) || !view.input ||
        !read.Copy(std::uint64_t{view.input} + 5, block.data(), block.size()) ||
        !read.Word(detail::kPlayerCamera, view.owner) || !view.owner ||
        !read.Word(std::uint64_t{view.owner} + 272, view.controller) || !view.controller ||
        !read.Copy(std::uint64_t{view.controller} + 104, mode.data(), mode.size()) ||
        block[0] > 1 || block[1] > 1 || mode[0] > 1 || mode[1] > 1) return std::nullopt;
    view.flags = block[0] | (block[1] << 1) | (mode[0] << 2) | (mode[1] << 3);
    if (mode[0] && mode[1] && !read.Word(std::uint64_t{view.controller} + 408, view.number))
        return std::nullopt;
    return view;
}

// Observe CAM_SET at the script VM dispatch, before it clears the action's
// ready byte. A cursor left in the VM after the update is not a dispatch.
template<class Memory>
CameraCue camera_action(const Memory& read, std::uint32_t dispatcher, std::uint32_t trigger,
                        std::uint32_t action, std::uint32_t object) noexcept {
    const auto element = [&](std::uint64_t vector, std::uint32_t index,
                             std::uint32_t& value, std::uint32_t& count) {
        std::uint32_t first, end;
        if (!read.Word(vector, first) || !first || !read.Word(vector + 4, end) || end <= first ||
            ((end - first) & 3) || (end - first) / 4 > 4096) return false;
        count = (end - first) / 4;
        return index < count && read.Word(std::uint64_t{first} + 4 * index, value) && value;
    };
    std::uint32_t current, entry, ptr, count, table, target;
    if (!dispatcher || !object ||
        !read.Word(kScriptDispatcher, current) || current != dispatcher ||
        !read.Word(std::uint64_t{dispatcher} + 52, current) || current != trigger ||
        !element(std::uint64_t{dispatcher} + 4, trigger, entry, count) ||
        !element(std::uint64_t{entry} + 24, action, ptr, count) || ptr != object ||
        !read.Word(object, table) || !table ||
        !read.Word(std::uint64_t{table} + 12, target) || target != 0x821A9A60) return {};
    const auto shot = read_script_view(read);
    if (!shot || (shot->flags & 12u) != 12u) return {};
    return {dispatcher, trigger, action, count, shot->input, shot->owner, shot->controller, shot->number};
}

// Both mode bytes of the script camera are set for a whole CAM_SET shot and
// cleared together on its release. The letterbox and the input hook of the
// script change independently and do not identify a shot.
inline constexpr std::uint32_t kScriptShot = 12;

inline bool shot_playing(const ScriptView& shot, const CameraCue& cue) noexcept {
    return (shot.flags & kScriptShot) == kScriptShot && shot.number == cue.number;
}

// Follow a CAM_SET independently of the resident profile, because the opening
// shot can be selected while its map is still loading. The command only names
// the shot. It never decides whether the world is published.
template<class Memory>
CameraCue follow_cue(const Memory& reader, Stream& stream, const std::optional<ScriptView>& view,
                     Observed& obs, const CameraCue* selected) {
    auto& kept = stream.pending_cue;
    detail::Scene scene{};
    if (!view || !detail::ReadScene(reader, scene)) return selected ? *selected : kept.cue;
    if (selected) {
        kept = {.map = scene.map, .manager = scene.manager, .key = obs.map, .cue = *selected};
        obs.camera_cue = selected->dispatcher ? 3 : 1;
    }
    const auto& cue = kept.cue;
    std::uint32_t dispatcher;
    if (!cue.dispatcher || kept.key != obs.map || kept.map != scene.map || kept.manager != scene.manager ||
        !shot_playing(*view, cue) || view->owner != cue.owner || view->controller != cue.controller ||
        !reader.Word(kScriptDispatcher, dispatcher) || dispatcher != cue.dispatcher) {
        kept = {};
        return {};
    }
    obs.camera_cue = 4;
    obs.camera_trigger = cue.trigger;
    obs.camera_action = cue.action;
    return cue;
}

// Identity of the shot for the presenter. A track can also cut inside a single
// command: 822323B8 advances the key at +412, and 82233378 loads the steps of
// its two transitions. With both at zero the camera jumps. Otherwise it slides,
// and the shot goes on.
template<class Memory>
std::uint64_t read_shot(const Memory& reader, const std::optional<ScriptView>& view,
                        const CameraCue& cue, bool selected) noexcept {
    thread_local struct {
        std::uint32_t controller{}, number{}, key{}, cuts{};
    } shot;
    if (!view || (view->flags & kScriptShot) != kScriptShot) {
        shot.controller = 0;
        return 0;
    }
    std::uint32_t key, move, turn;
    const std::uint64_t controller = view->controller;
    if (!reader.Word(controller + 412, key) || !reader.Word(controller + 120, move) ||
        !reader.Word(controller + 124, turn)) {
        key = shot.key;
        move = turn = 0;
    }
    if (selected || shot.controller != view->controller || shot.number != view->number ||
        (shot.key != key && !move && !turn)) ++shot.cuts;
    shot.controller = view->controller;
    shot.number = view->number;
    shot.key = key;
    // shot_key leaves these bits free, since it never has more than 4,096
    // actions. The top one separates an unnamed shot from the player's camera.
    return shot_key(cue) | std::uint64_t{0x8000u | (shot.cuts & 0x7FFFu)} << 16;
}

// Same for an engine cutscene, whose player writes the camera object that is
// already read for the hero. Its shot changes with the scene and with each
// camera event, both seen by their hooks. Zero in the first bank of a scene,
// which still carries the camera from before it.
template<class Memory>
std::uint64_t read_cinema_shot(const Memory& reader) noexcept {
    std::uint32_t sequence, frame;
    if (!reader.Word(detail::screen_detail::kSequence, sequence) || !sequence ||
        !reader.Word(std::uint64_t{sequence} + 112, frame) || frame == UINT32_MAX) return 0;
    const auto activation = cinema_take.activation.load(std::memory_order_relaxed) & 0x3FFFFFFFu;
    const auto cut = cinema_take.cut.load(std::memory_order_relaxed);
    // No script trigger reaches the top bit.
    return std::uint64_t{1} << 63 | std::uint64_t{activation} << 32 | (cut + 1u);
}

namespace detail {

// The loader alone writes the global pair, while a script can recreate the
// player's squad. The actor is then the only live one of its type and squad.
// Without exactly one there is no player. The bank of the step never changes.
template<class Memory>
Step ResolvePlayer(const Memory& read, const PlayerSpec& spec, const UnitStep& units, const Scene& scene) {
    thread_local struct {
        std::uint32_t map{}, manager{}, squad{};
    } known;
    player_stand_in = {};
    auto player = units.step;
    if (spec.type < 1001 || spec.type > 1007) return player;
    struct Identity {
        std::array<std::uint32_t, 2> self;
        std::uint32_t vtable, type, squad;
    };
    const auto identify = [&](std::uint64_t actor, Identity& out) {
        return ReadWords(read, actor + 164, out.self) && read.Word(actor, out.vtable) &&
               read.Word(actor + 1104, out.type) && read.Word(actor + 820, out.squad);
    };
    const auto matches = [&](const Identity& id, std::uint32_t handle, std::uint32_t actor) {
        return id.self[0] == handle && id.self[1] == actor && id.type == spec.type &&
               id.vtable == kPlayerVtables[spec.type - 1001];
    };
    Identity id;
    if (player.handle && player.actor) {
        if (!identify(player.actor, id)) return player;
        if (matches(id, player.handle, player.actor)) {
            known = {scene.map, scene.manager, id.squad};
            return player;
        }
    }
    player.handle = player.actor = 0;
    if (!units.ready || !known.squad || known.map != scene.map || known.manager != scene.manager)
        return player;
    std::array<std::uint32_t, 3 * 128> entries;
    const auto count = std::min(units.actor_count, kHandles);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto at = i % 128;
        if (!at && !read.Copy(std::uint64_t{units.actors} + 12 * std::uint64_t{i}, entries.data(),
                              12 * std::min(128u, count - i))) return player;
        const auto handle = std::byteswap(entries[3 * at]), actor = std::byteswap(entries[3 * at + 1]);
        if (!handle || !actor || (handle & 0xFFFFu) != i || !identify(actor, id) ||
            !matches(id, handle, actor) || id.squad != known.squad) continue;
        if (player.handle) {
            player.handle = player.actor = 0;
            return player;
        }
        player.handle = handle;
        player.actor = actor;
    }
    if (player.handle) player_stand_in = {units.step.handle, player.handle, player.actor};
    return player;
}

enum class CameraSource : std::uint32_t { player, main_view, held, none };

// The only camera that draws to the whole main target.
template<class Memory>
bool ReadMainCamera(const Memory& read, const UnitStep& step, Sample& out, std::uint64_t& key) {
    std::uint32_t first, last, found = 0;
    const std::uint64_t engine = step.step.engine;
    if (!read.Word(engine + 20412, first) || !read.Word(engine + 20416, last) || last < first ||
        (last - first) % 4 || (last - first) / 4 > kVectorWords) return false;
    for (std::uint64_t at = first; at < last; at += 4) {
        std::uint32_t id, camera, type, target, x, y;
        if (!read.Word(at, id) || !Resolve(read, step.objects, id, camera) ||
            !read.Word(std::uint64_t{camera} + 12, type) || type != kCameraObject ||
            !read.Word(std::uint64_t{camera} + 224, target) || !(target & 0x80000000u) ||
            !read.Word(std::uint64_t{camera} + 248, x) || x ||
            !read.Word(std::uint64_t{camera} + 252, y) || y) continue;
        if (found) return false;
        found = camera;
        key = engine << 32 | id;  // No owner. The particle pass rejects this key.
    }
    return found && ReadLens(read, step.step, found, out) && bounded_camera(out);
}

template<class Memory>
CameraSource ReadWorldCamera(const Memory& read, const UnitStep& step, const World* last, World& world) {
    auto& sample = world.hero.sample;
    sample.flags = kCameraValid;
    if (ReadCamera(read, step.objects, step.step, sample, &world.camera) && bounded_camera(sample))
        return CameraSource::player;
    if (ReadMainCamera(read, step, sample, world.camera)) return CameraSource::main_view;
    world.camera = 0;
    if (!last || last->held.camera >= kMaxHeld) {
        sample.flags = 0;
        return CameraSource::none;
    }
    const auto& from = last->hero.sample;
    sample.camera = from.camera;
    sample.mode = from.mode;
    sample.fov = from.fov;
    sample.near_z = from.near_z;
    sample.far_z = from.far_z;
    sample.aspect = from.aspect;
    world.camera = last->camera;
    world.held.camera = NextHeld(last->held.camera);
    return CameraSource::held;
}

// The previous state of a unit that failed in this bank. The actor has to be
// the same and look the same. Once a catapult breaks, the intact model must
// not come back.
inline const Member* LastUnit(const World* last, const RosterEntry& unit, bool replacing) {
    if (!last) return nullptr;
    for (const auto& m : std::span(last->units).first(last->size)) {
        if (m.identity != unit.handle || m.squad != unit.squad || rigid_effect_kind(m.kind)) continue;
        const bool same = m.kind == kBrokenCatapult ? unit.kind == kCatapultKind
            : !replacing && (second_job(m.kind) ? kSecondJobs[m.kind - kFirstJobModel].source
                                                : m.kind) == unit.kind;
        return same && m.held < kMaxHeld ? &m : nullptr;
    }
    return nullptr;
}

// Copy the whole army, so that every index into the palettes and the cloth
// stays valid. The projectiles after it live for one bank only.
inline void HoldRoster(const World& last, World& world) {
    const auto units = std::span(last.units).first(last.size);
    world.size = static_cast<std::uint32_t>(
        std::ranges::find_if(units, rigid_effect_kind, &Member::kind) - units.begin());
    world.matrices = last.cinema.first;  // Without the cutscene, which is read again.
    std::copy_n(units.begin(), world.size, world.units.begin());
    std::copy_n(last.palettes.begin(), world.matrices, world.palettes.begin());
    world.cloth.count = last.cloth.count;
    world.cloth.used = last.cloth.used;
    std::copy_n(last.cloth.parts.begin(), last.cloth.count, world.cloth.parts.begin());
    std::copy_n(last.cloth.palette.begin(), last.cloth.used, world.cloth.palette.begin());
    world.held.roster = NextHeld(last.held.roster);
}

template<class Memory>
void ReadArmy(const Memory& reader, const Profile& profile, const UnitStep& step,
              std::span<const RosterEntry> roster, const World* last, World& world, Observed& obs) {
    thread_local SkinBank skins;
    skins.reset();
    ClothReadContext cloth_view{world.camera};
    bool first_fault = true;
    for (const auto& e : roster) {
        obs.active += e.active;
        if (profile.key == map_key("VF_IN") && e.group < profile.groups &&
            (e.group == 1 || e.group == 25)) {
            obs.guards[e.group == 25] = e.kind;
        }
        UnitPose pose{};
        UnitMismatch mismatch{};
        const auto remaining = std::span(world.palettes).subspan(world.matrices);
        const auto got = read_campaign_unit(reader, step, profile, e.handle, e.kind, e.squad,
                                            e.object, pose, remaining, mismatch);
        ++obs.unit_status[static_cast<std::size_t>(got)];
        auto& member = world.units[world.size];
        if (got != UnitStatus::ok) {
            if (std::exchange(first_fault, false)) {
                obs.fault_group = e.group;
                obs.fault_slot = e.slot;
                obs.fault_kind = e.kind;
                obs.fault_class = mismatch.actor_class;
                obs.fault_joints = mismatch.joints;
                obs.fault_job = static_cast<std::uint32_t>(mismatch.job);
            }
            if (got == UnitStatus::unsupported_kind) ++obs.outside;
            const bool transient = got == UnitStatus::unreadable || got == UnitStatus::changed ||
                                   got == UnitStatus::not_finite;
            const auto* held = transient || mismatch.replacing
                ? LastUnit(last, e, mismatch.replacing) : nullptr;
            const bool live_root = root_valid(pose);
            if (held && held->joints && held->joints <= remaining.size()) {
                // The current root, when it is good, moves the last palette.
                member = *held;
                std::copy_n(last->palettes.begin() + held->first, held->joints, remaining.begin());
                member.group = e.group;
                member.slot = e.slot;
                member.first = world.matrices;
                member.held = NextHeld(held->held);
                if (live_root) {
                    member.root = pose.root;
                    member.flags = pose.flags | kUnitPaletteValid;
                }
                world.matrices += member.joints;
                ++obs.units_held;
            } else if (live_root) {
                // No joints select the rest pose of the prepared rig.
                member = {e.group, e.slot, e.kind, e.handle, pose.flags, world.matrices, 0, pose.root, e.squad};
                ++obs.units_rest;
            } else if (held) {
                member = *held;
                member.group = e.group;
                member.slot = e.slot;
                member.first = world.matrices;
                member.joints = 0;
                member.flags &= ~kUnitPaletteValid;
                member.held = NextHeld(held->held);
                ++obs.units_held;
            } else {
                ++obs.units_omitted;
                continue;
            }
            ++world.size;
            ++obs.roots;
            continue;
        }
        // These counters keep their V4 meaning and omit other campaign kinds.
        const auto kind = std::ranges::find(kUnitKinds, e.kind, &UnitKind::kind);
        const auto index = static_cast<std::size_t>(kind - kUnitKinds.begin());
        if (index < obs.by_kind.size()) ++obs.by_kind[index];
        if (!root_valid(pose)) {  // The engine does not draw the wreck in this step.
            obs.active_no_root += e.active;
            continue;
        }
        ++world.size;
        ++obs.roots;
        if (pose.flags & kUnitDead) ++obs.dead;
        const auto joints = palette_valid(pose) ? pose.joints : 0;
        member = {e.group, e.slot, pose.kind, e.handle, pose.flags,
                  world.matrices, joints, pose.root, e.squad};
        // 820954B0 fades a fallen unit from step 800 of its death to step 920.
        if (const float opacity = ReadOpacity(reader, mismatch.object); opacity < 1.f)
            member.phase = std::max(opacity, kLeastOpacity);
        if (e.group >= profile.groups) ++obs.scripted;
        if (pose.kind == kBrokenCatapult) ++obs.wrecks;
        if (second_job(pose.kind)) {
            ++obs.second_jobs;
            obs.job_poses += joints != 0;
            obs.job_types |= 1u << (pose.kind - kFirstJobModel);
        }
        if (mismatch.spec && !mismatch.spec->skins.empty()) {
            skins.read(reader, step, *mismatch.spec, mismatch.object, member);
            if (!joints && std::ranges::any_of(std::span(member.variants).subspan(1),
                                               [](auto n) { return n != 0; })) ++obs.distant_parts;
            if (second_job(pose.kind)) {
                obs.job_bodies += member.variants.front() != 0;
                const auto last_skin = mismatch.spec->skins.size() - 1;
                if (last_skin && last_skin < member.variants.size() && mismatch.spec->actor_class == 3)
                    obs.job_weapons += member.variants[last_skin] != 0;
            }
            if (!mismatch.spec->skins.front().empty()) {
                ++obs.alternatives;
                if (member.variants.front()) ++obs.matched;
            }
        }
        if (!joints && mismatch.spec) {
            obs.garment_unposed += static_cast<std::uint32_t>(mismatch.spec->garments.size());
        } else if (joints && mismatch.spec && !mismatch.spec->garments.empty()) {
            obs.garment_slots += static_cast<std::uint32_t>(mismatch.spec->garments.size());
            ReadCloth(reader, step, *mismatch.spec, mismatch.object, member,
                      world.size - 1, world.cloth, cloth_view);
        }
        world.matrices += joints;
        if (joints && index < obs.posed.size()) ++obs.posed[index];
    }
    FinishCloth(reader, step, cloth_view, world.cloth);
    for (const auto& part : std::span(world.cloth.parts).first(world.cloth.count)) {
        if (part.hidden) ++obs.garment_hidden;
        else ++obs.garment_poses;
    }
}

}  // namespace detail

// The caller has selected a resident profile and checked the game phase. The
// world is the camera, the map and the roster. Everything else is optional and
// degrades by itself. Only a bank that moved, a mission without its scene or a
// camera that cannot be told leave nothing to publish.
template<class Memory>
Result read_campaign(const Memory& reader, const Profile& profile, const Stream& stream,
                     World& world, Observed& obs, std::uint64_t shot) {
    auto& hero = world.hero;
    auto& sample = hero.sample;
    hero.time_ns = obs.start_ns;
    hero.status = Status::ok;
    world.map = obs.map = profile.key;
    world.shot = shot;
    const auto* last = stream.last();
    if (last && last->map != profile.key) last = nullptr;

    detail::Scene scene{};
    if (!detail::ReadScene(reader, scene) || !scene.loaded || !scene.map || !scene.manager)
        return Result::roster;
    detail::Step start{};
    const auto stepped = detail::ReadStep(reader, start);
    obs.player = static_cast<std::uint32_t>(stepped);
    if (stepped != Status::ok) return Result::bank;
    world.emissions.bank = {start.engine, start.bank, start.serial};
    obs.closed_serial = obs.serial = start.serial;
    obs.closed_bank = start.bank;
    world.simulation = obs.simulation = scene.simulation;

    UnitStep step;
    (void)begin_units(reader, step);  // Without ready, only the army depends on it.
    if (step.step != start) return Result::bank;

    const auto camera = detail::ReadWorldCamera(reader, step, last, world);
    obs.camera_source = static_cast<std::uint32_t>(camera);
    obs.camera_held = world.held.camera;

    const auto player = detail::ResolvePlayer(reader, profile.player, step, scene);
    sample.serial = start.serial;
    sample.identity = player.handle ? player.handle : start.handle;
    const auto captured = attachments.stats();
    obs.link_seen = attachments.effects.count();
    obs.link_fault = attachments.effects.fault();
    obs.attachment_bank = captured.bank_valid;
    obs.attachment_writes = captured.writes;
    obs.attachment_rejects = captured.rejected;
    obs.held_roots = captured.roots;
    PlayerLinkObservation links{};
    obs.trail_status = static_cast<std::uint32_t>(TrailStatus::no_signal);
    obs.player = static_cast<std::uint32_t>(read_player(reader, profile.player, step, player, stream, last,
                                                        world, obs, attachments.frame(), links));
    obs.link_fx_adds = links.fx_adds;
    obs.link_fx_removes = links.fx_removes;
    obs.link_pending = links.pending;
    obs.link_blocked_kind = links.blocked_kind;
    obs.link_block = static_cast<std::uint32_t>(links.block);
    obs.presence = static_cast<std::uint32_t>(world.player);
    obs.player_held = world.held.player;
    obs.equipment_held = world.held.equipment;
    obs.equipment_mask = world.parts.visible;
    obs.cloth_mask = world.parts.valid;
    obs.hero_flags = sample.flags;
    obs.weapon = world.weapon;
    if (world.player == Presence::drawn)
        sword_capture.publish(reader, player, profile.player.type, world.swords, obs.sword);
    obs.sword_published = world.swords.count;

    // The primary action also drives heroes without a sword trail. Clip 0 is a
    // valid idle animation. A missing marker never disqualifies the world or
    // implies that an attack hit a target.
    const std::uint64_t actor = player.actor;
    std::uint32_t clip, category, variant;
    float cursor;
    if (world.player != Presence::absent &&
        reader.Word(actor + 192, clip) && clip < detail::kMaxClips &&
        detail::ReadFloat(reader, actor + 196, cursor) && cursor >= 0 && cursor < detail::kMaxFrames &&
        reader.Word(actor + 496, category) && reader.Word(actor + 504, variant)) {
        obs.clip = clip;
        obs.cursor = cursor;
        obs.clip_category = category;
        obs.clip_variant = variant;
        obs.clip_valid = 1;
    }

    // The campaign roster stores handles only. Re-resolve the actor in this bank
    // when reading its pose. This keeps the 4,096 entries off the update stack.
    thread_local std::array<RosterEntry, kMaxUnits> roster;
    Roster info{};
    const auto status = step.ready
        ? read_campaign_roster(reader, profile, step, player, roster, info) : RosterStatus::unreadable;
    obs.roster = static_cast<std::uint32_t>(status);
    obs.groups = info.groups;
    obs.squads = info.squads;
    obs.foreign = info.foreign;
    obs.ambiguous = info.ambiguous;
    obs.rejected = info.rejected;
    obs.actors = info.count;
    obs.outside = info.outside;
    obs.units_omitted = info.outside + info.rejected + info.omitted;
    const auto army = std::span<const RosterEntry>(roster).first(info.count);
    switch (status) {
    case RosterStatus::ok:
        detail::ReadArmy(reader, profile, step, army, last, world, obs);
        if (info.outside) obs.fault_kind = info.outside_kind;  // To extend the catalogue.
        break;
    case RosterStatus::unreadable:
    case RosterStatus::bad_squads:
        if (last && last->held.roster < kMaxHeldRoster) detail::HoldRoster(*last, world);
        break;
    case RosterStatus::bad_groups:  // Another map's profile. Never match its rows by index.
    case RosterStatus::full:
        break;
    default:
        return Result::bank;
    }
    obs.roster_held = world.held.roster;

    if (!profile.types.empty() && rigid_effect_kind(profile.types.back().kind)) {
        detail::ReadProjectiles(reader, step, player, profile, world, obs);
        if (profile.unit(kRyvius)) detail::ReadRyvius(reader, step, player, profile, army, world, obs);
    }

    detail::ReadCinema(reader, step, profile, last, world, obs);
    detail::ReadInventoryDrops(reader, step, [&](const detail::InventoryDrop& drop) {
        const auto* model = detail::DropModel(reader, step, profile, drop);
        if (!model || world.drop_count >= kMaxDrops) {
            ++obs.missing_drops;
            return;
        }
        world.drops[world.drop_count++] = {
            drop.handle, drop.graphic, static_cast<std::uint32_t>(model - profile.scene_models.data()), drop.root};
    });
    obs.drops = world.drop_count;
    detail::ReadProps(reader, step, profile, stream.scenery(profile.key), world, obs);
    world.occlusion = detail::ReadOcclusion(reader);

    world.atmosphere = detail::ReadAtmosphere(reader, step, scene, profile.key, world.camera);
    detail::ReadPointLights(reader, step, world.lights);
    if (last) {
        detail::HoldAtmosphere(last->atmosphere, world.atmosphere);
        if (!world.lights.valid && last->lights.valid) {
            std::copy_n(last->lights.list.begin(), last->lights.count, world.lights.list.begin());
            world.lights.count = last->lights.count;
            world.lights.valid = true;
        }
    }
    obs.highlights = world.atmosphere.specular_valid;
    obs.light_bank = world.lights.valid;
    obs.lights = world.lights.count;

    world.screen = detail::ReadScreen(reader, start);
    if (!world.screen.valid && last) {
        world.screen.bloom = last->screen.bloom;
        world.screen.focus = last->screen.focus;
        world.screen.blur = last->screen.blur;
        world.screen.blur_tick = last->screen.blur_tick;
        world.screen.valid = last->screen.valid;
    }
    obs.screen_effects = world.screen.count;
    obs.screen_omitted = world.screen.omitted;
    obs.screen_blur = world.screen.blur;
    obs.focus = world.screen.focus;

    auto& extras = world.extras;
    detail::ReadGround(reader, step, scene, extras);
    detail::ReadEffectClasses(reader, step, start, last, extras);
    obs.ground_rings = extras.marks.count - extras.marks.targets;
    obs.ground_targets = extras.marks.targets;
    obs.ground_faults = extras.faults.ground;
    obs.target_arrow = extras.arrow.on;
    obs.line_trails = extras.lines.count;
    obs.line_points = extras.lines.used;
    obs.line_dropped = extras.lines.dropped;
    obs.line_faults = extras.faults.lines;
    obs.sprites = extras.sprites.used;
    obs.light_shafts = extras.shafts.count;
    obs.lens_flare = extras.flare.on;
    obs.stone_fields = extras.stones.count;
    obs.spark_clouds = extras.sparks.count;
    obs.liquids = extras.liquids.count;
    obs.extra_faults = extras.faults.arrow + extras.faults.sprites + extras.faults.shafts + extras.faults.flare +
                       extras.faults.stones + extras.faults.sparks + extras.sprites.dropped +
                       extras.shafts.dropped + extras.stones.dropped + extras.sparks.dropped +
                       extras.faults.liquids + extras.liquids.dropped;
    obs.effect_classes_unknown = extras.unknown_classes;
    obs.blade_trails = extras.blades.count;
    for (const auto& blade : std::span(extras.blades.list).first(extras.blades.count))
        obs.blade_points += blade.count;
    obs.blade_faults = extras.faults.blades + extras.blades.dropped;

    detail::Step end{};
    detail::Scene scene_after{};
    if (detail::ReadStep(reader, end) != Status::ok || end != start ||
        !detail::ReadScene(reader, scene_after) || scene_after != scene) return Result::bank;
    return camera == detail::CameraSource::none ? Result::camera : Result::ok;
}

template<class Memory>
MapKey active_map(const Memory& reader) noexcept {
    Name file{};
    if (!detail::ReadAssetName(reader, detail::kMissionName, file)) return 0;
    auto stem = name_of(file);
    if (stem.ends_with(".BSMAP")) stem.remove_suffix(6);
    return map_key(stem);
}

// Phase flags as sampled by U. An unreadable phase arrives with all bits set.
inline constexpr std::uint32_t kPhaseLoading = 1, kPhasePaused = 2, kPhaseNoSequence = 32,
                               kPhaseMovie = 64, kPhaseCinema = 128;

// What the phase allows for this bank: ok to publish it, inactive once the
// mission is over, and anything else to keep the last world. The states come
// from 82240AA8. Play is 3, and 6 and 7 are the end of the mission, where the
// world still moves. 4 and 5 are the pause menu, and 10 and 11 a system pause.
// An open window over the world, an exit request, a skipped actor update or an
// engine cutscene do not stop the scene.
constexpr Result mission_phase(std::uint32_t mode, std::uint32_t state, std::uint32_t flags) noexcept {
    if (flags == UINT32_MAX) return Result::incomplete;
    const bool stopped = state == 4 || state == 5 || state == 10 || state == 11;
    const bool playing = state == 3 || state == 6 || state == 7;
    if (mode != 1 || (flags & kPhaseMovie) || !(stopped || playing)) return Result::inactive;
    if (stopped || (flags & kPhasePaused)) return Result::paused;
    if (flags & (kPhaseLoading | kPhaseNoSequence)) return Result::incomplete;
    return Result::ok;
}

template<class Memory>
Result snapshot(const Memory& reader, Stream& stream, Result phase, World& world,
                Observed& obs, const CameraCue* selected) {
    if (!stream.campaign) return phase == Result::ok ? read_world(reader, world, obs) : phase;
    // Only signal an ID to the loader here, never wait for file I/O or the
    // graphics queue. An unreadable name is not a request to unload the map.
    const auto key = active_map(reader);
    const auto* profile = key ? stream.maps.select(key) : stream.maps.resident.load(std::memory_order_acquire);
    if (!key && profile && (!stream.last() || stream.last()->map != profile->key)) profile = nullptr;
    obs.map = profile ? profile->key : key;
    const bool cinema = obs.phase_flags & kPhaseCinema;
    const bool ended = std::exchange(stream.cinema, cinema) && !cinema;
    if (phase != Result::ok) return phase;

    const auto script = read_script_view(reader);
    if (script) {
        obs.script_flags = script->flags;
        obs.script_camera = script->number;
    }
    const auto cue = follow_cue(reader, stream, script, obs, selected);
    auto shot = read_shot(reader, script, cue, selected != nullptr);
    if (!profile) return key ? Result::other_map : Result::incomplete;
    if (cinema && !(shot = read_cinema_shot(reader))) return Result::incomplete;
    // A cutscene drops its actors at the end of a step that began with its camera.
    // Keep the last image, so that nobody sees the empty shot.
    if (ended) return Result::incomplete;
    obs.protagonist = profile->player.type;
    const auto result = read_campaign(reader, *profile, stream, world, obs, shot);
    if (result != Result::ok) return result;
    if (const auto after = active_map(reader); after && after != profile->key) return Result::other_map;
    return Result::ok;
}

// At the entry of the scene loader. The name of the next map is already there,
// long before its first bank, so that its import can start now. U never waits.
template<class Memory>
void begin_loading(const Memory& reader) noexcept {
    auto* stream = n3_scene_stream();
    if (!stream) return;
    stream->end_session(true);
    if (!stream->campaign) return;
    stream->forget_scenery();
    if (const auto key = active_map(reader)) stream->maps.select(key);
}

template<class Memory>
void offer_world(const Memory& reader, std::uint32_t mode, std::uint32_t state, std::uint32_t flags,
                 const CameraCue* selected, float draw_distance) noexcept {
    auto* stream = n3_scene_stream();
    if (!stream) return;
    Observed obs{};
    obs.start_ns = monotonic_ns();
    obs.mode = mode;
    obs.state = state;
    obs.phase_flags = flags;
    auto& world = stream->begin();
    const auto status = snapshot(reader, *stream, mission_phase(mode, state, flags), world, obs, selected);
    obs.status = static_cast<std::uint32_t>(status);
    obs.finish_ns = monotonic_ns();
    if (status == Result::ok) {
        world.draw_distance = draw_distance;
        world.hero.read_ns = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(UINT32_MAX, obs.finish_ns - obs.start_ns));
        stream->publish();
    } else {
        if (world.emissions.bank.engine) stream->discard_tag(world.emissions.bank.index);
        // Before a map is resident the mission is still loading. The first
        // states of a mission say nothing after the loader has announced it.
        if (status == Result::other_map) stream->end_session(true);
        else if (status == Result::inactive && (stream->session() || mode != 1 || state > 2 ||
                                                (flags & kPhaseMovie))) stream->end_session(false);
    }
    obs.session = stream->session();
    n3_scene_observed(&obs);
}

}  // namespace n3::mission
