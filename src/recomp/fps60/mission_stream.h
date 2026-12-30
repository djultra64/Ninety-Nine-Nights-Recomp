#pragma once

// Single producer (game update) and single consumer (Vulkan presenter).
// The producer never waits for the graphics queue. A delayed presentation
// drops obsolete states rather than accumulating work or writing to disk.
#include "mission_campaign.h"
#include "mission_extras.h"
#include "mission_particles.h"
#include "mission_screen.h"
#include "mission_trail.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace n3::mission {

inline constexpr std::uint64_t kStepNs = 25'000'000;
inline constexpr std::uint64_t kMaxAgeNs = 3 * kStepNs;
// Limits in banks for repeating data of the last published world.
inline constexpr std::uint8_t kMaxHeld = 3;
inline constexpr std::uint8_t kMaxHeldRoster = 40;
// Published roots and visible palettes are different populations. Capacity
// bounds concurrent actors rather than the sum of all scripted reinforcements.
// The largest army seen has 1,040 actors of at most 91 joints. That leaves more
// than twenty times the 1,618 matrices of the largest cutscene, PFKED.
inline constexpr std::uint32_t kMaxUnits = 4096;
inline constexpr std::uint32_t kMaxPalette = 128 * 1024;

// The host owns the restart journal. Query its settled menu selection once,
// after the profile has been loaded and before allocating the scene targets.
struct OutputSize {
    std::uint32_t width, height;
};
using OutputQuery = OutputSize (*)() noexcept;

enum class Result : std::uint32_t {
    ok, inactive, other_map, player, camera, roster, halted, bank, other_wave,
    capacity, no_units, incomplete,
    paused  // The game is stopped. The last image stays valid without limit.
};

// What the closed bank says about the player, whether scripted or not.
enum class Presence : std::uint8_t {
    absent,   // Nothing of the player may be read or drawn.
    distant,  // The game draws a sprite. Current root, with a rest or held palette.
    drawn     // Body with a palette.
};

// The presenter accepts exactly these ranges. The producer applies them to
// each element, so that a bad one is left out instead of rejecting the world.
// The bits are compared because the host may be built with fast-math.
inline bool bounded(float value, float limit) noexcept {
    return (std::bit_cast<std::uint32_t>(value) & 0x7FFFFFFFu) < std::bit_cast<std::uint32_t>(limit);
}

inline bool bounded(const Matrix& m) noexcept {
    for (const auto v : m) if (!bounded(v, 1e6f)) return false;
    return m[3] == 0 && m[7] == 0 && m[11] == 0 && m[15] == 1;
}

inline bool bounded_camera(const Sample& s) noexcept {
    return bounded(s.camera) && s.mode == 0 && bounded(s.fov, 3.14f) && s.fov > .01f &&
           bounded(s.near_z, 1e7f) && s.near_z > 0.f && bounded(s.far_z, 1e7f) &&
           s.far_z > s.near_z && bounded(s.aspect, 10.f) && s.aspect > .1f;
}

inline constexpr float kLeastOpacity = 1.f / 1024.f;  // Zero is taken.

struct Member {
    std::uint32_t group, slot, kind, identity;
    std::uint32_t flags, first, joints;
    Matrix root;
    std::uint32_t squad{};
    std::array<std::uint8_t, 32> variants{};  // One based. Zero keeps the authored distribution.
    // A phase reset detects Ryvius bubble reuse with the same owner and graphic ID.
    // For the others a positive phase is fade opacity. Zero means fully opaque.
    float phase{};
    std::uint8_t held{};  // Consecutive banks this pose has been repeated. Zero is live.
};

// Four world-space endpoints from a single accepted 5010 command. Object
// and emitter IDs distinguish episodes, never addresses in guest memory.
struct SwordSegment {
    TrailSignal signal{};
    std::uint32_t weapon{}, marker{}, emitter{}, channel{}, mode{};
    std::array<std::array<float, 3>, 4> points{};
};

struct SwordBatch {
    std::array<SwordSegment, kArcCount> segments{};
    std::uint32_t count{};
};

struct SwordObservation {
    std::uint32_t seen{}, appended{}, rejected{}, fault{}, material_mask{}, deferred{};
};

struct Atmosphere {
    std::array<float, 4> direct{}, ambient{}, fog{};
    std::array<float, 4> fog_depth{};  // Far distance and inverse range.
    bool light_valid{}, fog_valid{}, alternate_sky{};
    bool sky_valid{};
    std::array<float, 4> specular{};
    bool specular_valid{};
    std::array<float, 3> sun{};  // Unit vector towards the light.
    bool sun_valid{};
};

struct PointLight {
    std::array<float, 4> position, color;  // World origin and radius, then RGB and alpha.
};

struct LocalLights {
    std::array<PointLight, 400> list;
    std::uint32_t count;
    bool valid;
};

// Rare independent cloth receivers. A part references a member of this
// bank only. A visible part owns a root followed by its model palette.
inline constexpr unsigned kClothMatrices = 256;
struct ClothPart {
    std::uint32_t actor{}, piece{}, graphic{}, first{}, joints{};
    bool hidden{};
};
struct ClothFrame {
    std::uint32_t count{}, used{};
    std::array<ClothPart, 16> parts;
    std::array<Matrix, kClothMatrices> palette;
};

// State of one live object, in the order of Profile::prop_rows. A default one
// was never read, and shows the row as the map places it.
struct PropState {
    std::uint32_t object{};  // Graphic ID, only to tell whether two banks can be interpolated.
    std::uint32_t first{};   // First of its Profile::prop_poses in PropFrame::poses.
    std::uint16_t frame{};   // Baked frame of `clip`, for the intact model.
    PropShown shown{};
    std::uint8_t clip{};
    float opacity{1.f};      // Of the object itself. The remains have none.
};
static_assert(sizeof(PropState) == 16);

// The manager of the scenery begins with the count and the table of its objects,
// which has one pointer per row of the map.
struct PropTable {
    std::uint32_t manager{}, count{}, objects{};
    bool operator==(const PropTable&) const = default;
};

// Every published bank holds all the rows. The matrices are in world space: one
// per joint of a wreck, or the root of a chest or a moving rock.
struct PropFrame {
    std::uint32_t count{}, used{};
    PropTable table{};           // Where the rows were read from, or the last one that could be read.
    std::uint32_t simulation{};  // World::simulation of that reading.
    std::array<PropState, kMaxProps> rows;
    std::array<Matrix, kMaxPropPoses> poses;
};

// The scenery between the player and the camera fades, so that it hides nobody.
// Both points are on the ground plane.
struct Occlusion {
    bool on{};
    std::array<float, 2> eye{}, target{};
};

// Opacity that 820E2018 gives to an object from its origin. The cone opens 36
// degrees around the line from the player to the camera, and goes on behind it.
class OcclusionCone {
public:
    explicit OcclusionCone(const Occlusion& o) noexcept : eye_(o.eye), target_(o.target) {
        const float x = eye_[0] - target_[0], z = eye_[1] - target_[1];
        reach_ = std::sqrt(x*x + z*z);
        on_ = o.on && reach_ > 0.f && reach_ < 5000.f;
        if (on_) axis_ = {x / reach_, z / reach_};
    }
    explicit operator bool() const noexcept { return on_; }

    // `cells` marks a row without an object. The game takes those from whole
    // cells of the map, and the objects from a square around the camera.
    float operator()(float x, float z, bool cells) const noexcept {
        if (!on_ || !(cells ? near_cells(x, z) : near_square(x, z))) return 1.f;
        constexpr float edge = .80901699f;  // Cosine of 36 degrees.
        const float dx = x - target_[0], dz = z - target_[1];
        const float along = dx * axis_[0] + dz * axis_[1], away = std::sqrt(dx*dx + dz*dz);
        if (!(along > edge * away)) return 1.f;
        return std::max(.1f, 1.f - (along / away - edge) / (1.f - edge));
    }

private:
    static int cell(float v) noexcept { return static_cast<int>(v) / 2000; }
    bool near_cells(float x, float z) const noexcept {
        const int span = cell(reach_), dx = cell(x) - cell(eye_[0]), dz = cell(z) - cell(eye_[1]);
        return dx >= -span - 1 && dx <= span + 1 && dz >= -span - 1 && dz <= span;
    }
    bool near_square(float x, float z) const noexcept {
        return x >= eye_[0] - reach_ && x < eye_[0] + reach_ && z >= eye_[1] - reach_ && z < eye_[1] + reach_;
    }
    bool on_{};
    float reach_{};
    std::array<float, 2> eye_, target_, axis_{};
};

// One model of an engine cutscene: a body, or a weapon, an object, hair or cloth
// that hangs from it. Its joints are in World::palettes, in SceneModel order.
struct CinemaPart {
    std::uint32_t model{};  // Index in Profile::scene_models.
    std::uint32_t object{}, first{}, joints{};
    std::uint32_t parent{kNone};  // Index in CinemaFrame::parts.
    float opacity{1.f};
    Matrix root{};
    std::uint8_t held{};  // As in Member.
};

// The largest cutscene has 23 actors and 54 parts, PFKED again.
inline constexpr std::uint32_t kMaxCinemaParts = 128;
struct CinemaFrame {
    std::uint32_t count{};
    std::uint32_t first{};  // World::matrices of the army alone.
    std::uint32_t activation{};  // It changes whenever a cutscene starts.
    std::int32_t frame{-1};
    std::array<CinemaPart, kMaxCinemaParts> parts;
};

// Consecutive banks each element has been copied from Stream::last(). Zero is
// live. A held element is drawn as is, without interpolation.
struct Held {
    std::uint8_t camera{}, player{}, equipment{}, roster{};
};

// SYS_ITEM models share the prepared rigid geometry but have a lifetime
// independent of the scripted cast and of the pickup rows in the map.
inline constexpr std::uint32_t kMaxDrops = 128;
struct Drop {
    std::uint32_t handle, graphic, model;
    Matrix root;
};
struct World {
    // With any presence: time, serial, handle of the step, valid camera and flag.
    Record hero;
    MapKey map{};
    std::uint64_t camera{};  // Live owner and object ID, outside the V4 recording format.
    std::uint64_t shot{};  // From shot_key. The camera is not interpolated across a change.
    std::uint32_t session{};  // Set by Stream. It changes only with the visit to a map.
    float draw_distance{1.f};  // Render setting of this update, never sent to the game.
    Presence player{};
    Held held{};
    Screen screen{};
    PlayerParts parts;
    Atmosphere atmosphere{};
    LocalLights lights;
    EmitterTag emissions{};  // No borrowed data. World, camera and bank must all agree.
    TrailSignal trail;
    SwordBatch swords{};
    std::uint32_t simulation{}, generation{}, size{}, matrices{}, weapon{};
    std::array<Member, kMaxUnits> units;
    std::array<Matrix, kMaxPalette> palettes;
    ClothFrame cloth;
    PropFrame props;
    Occlusion occlusion;
    CinemaFrame cinema;
    std::uint32_t drop_count{};
    std::array<Drop, kMaxDrops> drops;
    Extras extras;
};

// One small diagnostic summary per update. No raw matrices or guest addresses.
struct Observed {
    MapKey map{};
    std::uint64_t start_ns{}, finish_ns{};
    std::uint32_t serial{}, simulation{}, status{}, player{}, roster{}, groups{}, squads{},
                  foreign{}, rejected{}, ambiguous{}, actors{}, roots{}, outside{}, dead{};
    std::array<std::uint32_t, 11> unit_status{};
    std::array<std::uint32_t, 4> by_kind{}, posed{};
    std::uint32_t mode{}, state{}, phase_flags{}, hero_flags{}, active{}, active_no_root{};
    std::uint32_t fault_group{}, fault_slot{}, fault_kind{}, fault_class{}, fault_joints{};
    std::uint32_t guards[2]{}, trail_status{}, trail_flags{}, clip{}, trail_life{}, weapon{}, trail_kind{};
    std::uint32_t protagonist{}, equipment_mask{}, cloth_mask{};
    std::uint32_t scripted{}, alternatives{}, matched{}, wrecks{}, shots{}, shot_gaps{}, water_bombs{};
    std::uint32_t ryvius{}, ryvius_gaps{}, throws{}, removed{}, pickup_gaps{};
    std::uint32_t drops{}, missing_drops{};
    std::uint32_t lights{}, light_bank{}, highlights{}, distant_parts{};
    std::uint32_t attachment_bank{}, attachment_writes{}, attachment_rejects{}, held_roots{};
    std::uint32_t second_jobs{}, job_poses{}, job_types{}, job_bodies{}, job_weapons{}, fault_job{};
    std::uint32_t clip_valid{}, clip_category{}, clip_variant{};
    std::uint32_t garment_slots{}, garment_poses{}, garment_hidden{};
    std::uint32_t link_fx_adds{}, link_fx_removes{}, link_blocked_kind{}, link_block{};
    std::uint32_t link_seen{}, link_fault{}, link_pending{}, script_flags{UINT32_MAX}, script_camera{};
    std::uint32_t closed_serial{}, closed_bank{UINT32_MAX};
    SwordObservation sword{};
    std::uint32_t sword_published{}, garment_unposed{};
    std::uint32_t camera_source{};  // 0 player, 1 main view, 2 held, 3 none.
    std::uint32_t camera_cue{}, camera_trigger{UINT32_MAX}, camera_action{UINT32_MAX};
    // Degradation of this bank. It must stay visible, or it would become permanent.
    std::uint32_t session{}, presence{}, player_held{}, equipment_held{}, camera_held{};
    std::uint32_t units_omitted{}, units_held{}, units_rest{}, roster_held{};
    std::uint32_t cinema_actors{};  // Of the engine cutscene, missing from the picture.
    std::uint32_t cinema_parts{}, cinema_held{}, cinema_omitted{};
    std::uint32_t cinema_unknown{}, cinema_unposed{}, cinema_joints{};  // Why: no model, pose or joint.
    Name cinema_missing{};  // First SKIN without a model, to extend the catalogue.
    std::uint32_t props_broken{}, props_fading{}, props_moving{}, props_held{}, prop_poses{};
    std::uint32_t screen_effects{}, screen_omitted{}, screen_blur{};
    Focus focus{};
    float cursor{};
    std::uint32_t ground_rings{}, ground_targets{}, ground_faults{}, target_arrow{};
    std::uint32_t line_trails{}, line_points{}, line_dropped{}, line_faults{};
    std::uint32_t sprites{}, light_shafts{}, lens_flare{}, stone_fields{}, spark_clouds{}, extra_faults{};
    std::uint64_t effect_classes_unknown{};
    std::uint32_t blade_trails{}, blade_points{}, blade_faults{};  // With those left out.
    std::uint32_t liquids{};
};

// A slot has one writer and one reader. Contention means a skipped
// optional observation, never a spin or a wait for another guest thread.
// Visitors run synchronously and must not retain references to the slot.
template<class T>
class ObservationSlot {
    mutable std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
    T data_{};
public:
    bool put(const T& item) noexcept {
        if (busy_.test_and_set(std::memory_order_acquire)) return false;
        if constexpr (std::is_same_v<T, EmitterBatch>) data_.copy_used(item);
        else data_ = item;
        busy_.clear(std::memory_order_release);
        return true;
    }
    template<class Visitor>
    void visit(Visitor visitor) const noexcept {
        if (busy_.test_and_set(std::memory_order_acquire)) return;
        visitor(data_);
        busy_.clear(std::memory_order_release);
    }
};

// A CAM_SET command observed in this update, with no references into guest memory.
struct CameraCue {
    std::uint32_t dispatcher{}, trigger{}, action{}, count{};
    std::uint32_t input{}, owner{}, controller{}, number{};
};

// The command itself identifies the shot. Zero is the camera of the player.
constexpr std::uint64_t shot_key(const CameraCue& cue) noexcept {
    return cue.dispatcher ? std::uint64_t{cue.trigger} << 32 | (cue.action + 1u) : 0;
}

class Stream {
public:
    bool campaign{};  // Fixed before the release that publishes the stream.
    Selection maps;

    // Producer only. The opening shot may be selected while its scene is
    // still loading. Keep that command while every later bank confirms the
    // same shot. It names the shot and never decides what is published.
    struct PendingCue {
        std::uint32_t map{}, manager{};
        MapKey key{};
        CameraCue cue{};
    } pending_cue;
    bool cinema{};  // Producer only. An engine cutscene ran in the last bank, published or not.

    // Producer. Fill only the active prefixes of the two arrays.
    World& begin() noexcept {
        auto& state = states_[write_];
        state.map = state.camera = state.shot = 0;
        state.session = visit_;
        state.player = Presence::absent;
        state.held = {};
        state.screen = {};
        state.weapon = 0;
        state.trail = {};
        state.swords.count = 0;
        state.atmosphere = {};
        state.emissions = {};
        state.lights.count = 0;
        state.lights.valid = false;
        state.parts.worn = state.parts.valid = 0;
        state.parts.visible = state.parts.missing = 0;
        state.size = state.matrices = 0;
        state.cloth.count = state.cloth.used = 0;
        state.props.count = state.props.used = 0;
        state.occlusion = {};
        state.cinema.count = state.cinema.first = state.cinema.activation = 0;
        state.cinema.frame = -1;
        state.drop_count = 0;
        state.extras.clear();
        state.generation = generation_;
        return state;
    }

    void publish() noexcept {
        auto& state = states_[write_];
        if (state.map != published_map_) {
            published_map_ = state.map;
            state.generation = ++generation_;
            // A direct change of map cannot inherit the image of the previous one.
            if (session()) state.session = ++visit_;
        }
        // Held equipment does not renew the identity it was copied from.
        if (campaign && state.player == Presence::drawn && !state.held.equipment) {
            equipment_.serial = state.hero.sample.serial;
            equipment_.valid = state.parts.valid;
            equipment_.player = state.hero.sample.identity;
            equipment_.camera = state.camera;
            equipment_.worn = state.parts.worn;
            equipment_.visible = state.parts.visible;
            equipment_.primary = state.weapon;
            for (auto mask = state.parts.visible; mask; mask &= mask - 1) {
                const auto i = std::countr_zero(mask);
                equipment_.ids[i] = state.parts.identities[i];
            }
        }
        const auto stamp = state.hero.time_ns;
        auto& tag = state.emissions;
        if (campaign && tag.bank.engine && tag.bank.index < tags_.size() &&
            tag.bank.serial == state.hero.sample.serial && state.map && state.camera && stamp) {
            tag.map = state.map;
            tag.camera = state.camera;
            tag.update_ns = stamp;
            tag.generation = state.generation;
            if (!tags_[tag.bank.index].put(tag)) tag = {};
        } else {
            tag = {};
        }
        const auto visit = state.session;
        last_ = write_;
        scenery_ = true;
        write_ = exchange_.exchange(write_ | kNew, std::memory_order_acq_rel) & ~kNew;
        latest_.store(stamp, std::memory_order_release);
        // The world comes first. A visible session always has one to draw.
        session_.store(visit, std::memory_order_release);
    }

    // Producer only. The last published world, to copy an element that cannot
    // be read in this bank. The slot stays intact until the next publish: only
    // write_ is ever modified. Null after a cut or without a session.
    const World* last() const noexcept {
        const auto& state = states_[last_];
        return session() && state.generation == generation_ ? &state : nullptr;
    }

    // Producer only. The objects of the last published world, until the map is
    // loaded again. Neither a cut nor a closed session, as for a movie, mends a
    // broken wall or returns a collected item.
    const PropFrame* scenery(MapKey map) const noexcept {
        const auto& state = states_[last_];
        return scenery_ && state.map == map ? &state.props : nullptr;
    }
    void forget_scenery() noexcept { scenery_ = false; }

    // Any thread. Zero without a visit. It opens with the first world of a map
    // and only end_session() closes it. A pause, a hitch or a cut does not.
    std::uint32_t session() const noexcept { return session_.load(std::memory_order_acquire); }

    // Any thread. Whether the UI layer has to be captured. It precedes the
    // session, so that the first image already carries its letterbox or fade.
    bool wants_ui() const noexcept { return loading_.load(std::memory_order_acquire) || session(); }

    // Producer only. Call with loading at the entry of the scene loader, and
    // without it once the game has really left the mission.
    void end_session(bool loading) noexcept {
        loading_.store(loading, std::memory_order_release);
        if (session_.exchange(0, std::memory_order_acq_rel)) ++visit_;
        cut();
    }

    // The draw thread consumes the other bank while U prepares this one.
    // Only U writes tags, before it signals ready. A skipped update can
    // never acquire a new timestamp, even if a later visit reuses an ID.
    void discard_tag(std::uint32_t index) noexcept {
        if (index < tags_.size()) tags_[index].put({});
    }

    std::optional<EmitterTag> emitter_tag(EmitterBank bank) const noexcept {
        std::optional<EmitterTag> tag;
        if (bank.index < tags_.size())
            tags_[bank.index].visit([&](const EmitterTag& t) {
                if (t.bank == bank && t.update_ns) tag = t;
            });
        return tag;
    }

    // D is the sole writer. Retain the exact draws for the presenter's
    // three snapshots, with margin for delayed frames and dropped updates.
    EmitterBatch& begin_emitters() noexcept {
        draw_bank_.reset();
        return draw_bank_;
    }
    void publish_emitters(const EmitterBatch& batch) noexcept {
        if (!batch.tag.update_ns) {
            untagged_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!batches_[batch.tag.bank.serial % batches_.size()].put(batch))
            lost_.fetch_add(1, std::memory_order_relaxed);
    }

    template<class Visitor>
    void visit_emitters(const EmitterTag& tag, Visitor visitor) const noexcept {
        if (!tag.update_ns) return;
        batches_[tag.bank.serial % batches_.size()].visit([&](const EmitterBatch& batch) {
            if (batch.tag == tag) visitor(batch);
        });
    }

    std::uint32_t untagged_draws() const noexcept { return untagged_.load(std::memory_order_relaxed); }
    std::uint32_t lost_draws() const noexcept { return lost_.load(std::memory_order_relaxed); }

    // Producer only. End the continuity: the next world is not interpolated
    // with the previous one. The session and its last image survive.
    void cut() noexcept {
        if (latest_.exchange(0, std::memory_order_acq_rel)) {
            ++generation_;
            discard_tag(0);
            discard_tag(1);
        }
    }

    // Producer only. The last complete bank belongs to the consumer now.
    // Retain only the identity needed to recognize a transient equipment gap.
    bool same_equipment(const World& state) const noexcept {
        const auto present = state.parts.visible | state.parts.missing;
        if (state.map != published_map_ || state.generation != generation_ ||
            state.hero.sample.identity != equipment_.player || state.camera != equipment_.camera ||
            state.parts.worn != equipment_.worn || present != equipment_.visible ||
            state.weapon != equipment_.primary) return false;
        for (auto mask = present; mask; mask &= mask - 1) {
            const auto i = std::countr_zero(mask);
            if (state.parts.identities[i] != equipment_.ids[i]) return false;
        }
        return true;
    }

    // Only U owns this comparison. The previous world may already belong
    // to the presenter. No root or palette is borrowed from that world.
    bool continuous_equipment(const World& state) const noexcept {
        return state.hero.sample.serial == equipment_.serial + 1u &&
               state.parts.valid == equipment_.valid && !state.parts.missing &&
               recent(state.hero.time_ns) && same_equipment(state);
    }

    // Any thread. Decides interpolation and equipment history, never whether
    // the scene is presented.
    bool recent(std::uint64_t ns) const noexcept {
        const auto last = latest_.load(std::memory_order_acquire);
        return last && last <= ns && ns - last < kMaxAgeNs;
    }

    // Consumer. Retain three exclusive states so that the render clock
    // may be a little more than a simulation step behind the producer.
    bool take() noexcept {
        if (!(exchange_.load(std::memory_order_acquire) & kNew)) return false;
        const auto fresh = exchange_.exchange(history_[2], std::memory_order_acq_rel) & ~kNew;
        const auto& next = states_[fresh];
        if (depth_) {
            const auto& prev = ago(0);
            // The player may appear, leave or be replaced within one history.
            if (next.session != prev.session || next.map != prev.map ||
                next.generation != prev.generation || next.camera != prev.camera ||
                next.hero.sample.serial != prev.hero.sample.serial + 1u ||
                next.hero.time_ns <= prev.hero.time_ns ||
                next.hero.time_ns - prev.hero.time_ns >= kMaxAgeNs) depth_ = 0;
        }
        history_ = {fresh, history_[0], history_[1]};
        if (depth_ < history_.size()) ++depth_;
        return true;
    }

    unsigned depth() const noexcept { return depth_; }
    const World& ago(unsigned steps) const noexcept { return states_[history_[steps]]; }

private:
    static constexpr unsigned kNew = 8;
    std::array<World, 5> states_;
    std::array<ObservationSlot<EmitterTag>, 2> tags_;
    EmitterBatch draw_bank_;  // Sole D writer, separate from all published slots.
    std::array<ObservationSlot<EmitterBatch>, 8> batches_;
    std::atomic<std::uint32_t> untagged_{}, lost_{};
    alignas(64) std::atomic<unsigned> exchange_{0};
    std::atomic<std::uint64_t> latest_{0};
    std::atomic<std::uint32_t> session_{0};
    std::atomic<bool> loading_{false};
    alignas(64) unsigned write_ = 1;
    unsigned last_ = 1;
    std::uint32_t visit_{1};  // The open session, or the next one.
    struct Equipment {
        std::uint64_t camera{};
        std::uint32_t player{}, primary{}, worn{}, visible{}, serial{}, valid{};
        std::array<std::uint32_t, kMaxWeapons> ids{};
    } equipment_;
    bool scenery_{};
    MapKey published_map_{};
    std::uint32_t generation_{};
    alignas(64) std::array<unsigned, 3> history_{2, 3, 4};
    unsigned depth_{};
};

}  // namespace n3::mission

// Failures that follow those of scene::Failure: a map could not be loaded, or the
// prepared data is damaged or of another version.
namespace n3::mission {
inline constexpr std::uint32_t kMapFailure = 3, kDataFailure = 4;
}

// The private host links these entry points with N3_VULKAN_MISSION_LIVE.
extern "C" void n3_scene_bind_output(n3::mission::OutputQuery query) noexcept;
// The prepared campaign this run draws, before any graphics driver loads.
extern "C" void n3_scene_bind_campaign(const char* directory) noexcept;
extern "C" bool n3_scene_requested() noexcept;
// Told, on any thread, that no mission or not the selected one can be drawn. The
// causes are those of scene::Failure in the SDK's n3_scene.h and the two above.
extern "C" void n3_scene_bind_failure(void (*handler)(std::uint32_t cause, const char* reason)
                                          noexcept) noexcept;
extern "C" n3::mission::Stream* n3_scene_stream() noexcept;
extern "C" void n3_scene_observed(const n3::mission::Observed*) noexcept;
extern "C" std::uint64_t n3_scene_epoch() noexcept;  // Stream::session().
extern "C" bool n3_scene_ui() noexcept;              // Stream::wants_ui().
