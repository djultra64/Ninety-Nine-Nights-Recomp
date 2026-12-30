#include "battle.h"
#include "local_lights.h"

#include "fps60/mission_prop.h"
#include "fps60/pose.h"
#include "view.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace n3::vk_scene {
namespace {
using namespace mission;
constexpr std::uint64_t delay_ns = kStepNs + 8'333'333;
constexpr std::size_t campaign_trail_matrices = 1 + 2 * max_strips;
// Unit root indices must be exactly representable in the float vertex attributes.
static_assert(max_bones + campaign_trail_matrices + kMaxUnits * (1 + max_bones) < (1u << 24));

auto key(const auto& actor) { return std::pair{actor.group, actor.slot}; }

bool nearby(const Mat4& a, const Mat4& b) {
    const auto dx = a[12] - b[12], dy = a[13] - b[13], dz = a[14] - b[14];
    return dx*dx + dy*dy + dz*dz < 500.f*500.f;
}

bool same_actor(const Member* a, const Member* b) {
    return a && b && a->kind == b->kind && a->identity == b->identity &&
           !a->held && !b->held && nearby(a->root, b->root);
}

bool valid_member(const Member& member, std::uint32_t groups) {
    // Scripted squads have a separate range after the last authored row.
    if (!bounded(member.root)) return false;
    if (member.kind == kRyvius)
        return member.group == groups + kSquadSlots + 1 && member.slot < kRyviusSlots * kSquadSlots &&
               member.slot / kRyviusSlots == (member.identity & 0xffffu) && !member.joints &&
               bounded(member.phase, 1e6f);
    if (projectile_kind(member.kind))
        return member.phase >= 0.f && member.phase < 1.f &&
               member.group == groups + kSquadSlots && member.slot / 4 == (member.identity & 0xffffu) &&
               member.slot < 4 * kSquadSlots && member.slot % 4 < 3;
    return member.phase >= 0.f && member.phase < 1.f &&
           (member.group < groups ||
            (member.squad && member.group - groups < kSquadSlots &&
             member.group - groups == (member.squad & 0xffffu)));
}

// Both snapshots are sorted. Leave out only the rows that are invalid or out
// of place, from both banks alike, before anything is matched by position.
class RosterWalk {
public:
    RosterWalk(const World& world, std::uint32_t groups)
        : rest_(std::span(world.units).first(std::min(world.size, kMaxUnits))), groups_(groups) { advance(); }

    const Member* head() const { return head_; }
    std::uint32_t skipped() const { return skipped_; }

    void advance() {
        const auto* last = head_;
        for (head_ = nullptr; !head_ && !rest_.empty(); rest_ = rest_.subspan(1)) {
            const auto& next = rest_.front();
            if ((!last || key(*last) < key(next)) && valid_member(next, groups_)) head_ = &next;
            else ++skipped_;
        }
    }

    // Ask in ascending order. Never substitute the next soldier in line when
    // an actor is removed from a squad.
    const Member* find(const auto& soldier) {
        while (head_ && key(*head_) < key(soldier)) advance();
        return head_ && key(*head_) == key(soldier) ? head_ : nullptr;
    }

private:
    std::span<const Member> rest_;
    const Member* head_{};
    std::uint32_t groups_, skipped_{};
};

std::uint32_t variant_seed(const Member& actor, std::uint32_t piece) {
    auto x = actor.group * 0x9e3779b9u ^ actor.slot * 0x85ebca6bu ^
             actor.kind * 0xc2b2ae35u ^ (piece + 1) * 0x27d4eb2du;
    x = (x ^ (x >> 16)) * 0x7feb352du;
    x = (x ^ (x >> 15)) * 0x846ca68bu;
    return x ^ (x >> 16);
}

void validate_campaign(const Scene& scene) {
    const auto& types = scene.profile.types;
    if (scene.wardrobes.size() != types.size() || (!scene.instance_capacity && scene.crowd_count) ||
        std::ranges::adjacent_find(types, [](const UnitSpec& a, const UnitSpec& b) {
            return a.kind >= b.kind;
        }) != types.end()) {
        throw std::runtime_error("Invalid campaign type and wardrobe tables");
    }
    if (scene.trail.offset && (scene.trail.offset != 1 || scene.unit_matrices < campaign_trail_matrices)) {
        throw std::runtime_error("Invalid campaign sword trail reservation");
    }
    if (scene.fades.size() > scene.crowd_count ||
        std::ranges::any_of(scene.fades, [&](auto fade) { return fade > scene.crowd_count; }))
        throw std::runtime_error("Invalid campaign opacity range");
    for (std::size_t i = 0; i != types.size(); ++i) {
        const auto& type = types[i];
        if (type.rig >= scene.rigs.size()) throw std::runtime_error("Invalid campaign rig index");
        const auto& rig = scene.rigs[type.rig];
        if (!rig.joints || rig.joints != type.joints || rig.joints > rig.size ||
            rig.sockets.size() > rig.size - rig.joints ||
            std::uint64_t{rig.base} + rig.size > scene.bone_count ||
            std::uint64_t{rig.base} + rig.size > max_bones ||
            std::ranges::any_of(rig.sockets, [&](auto joint) { return joint >= rig.joints; })) {
            throw std::runtime_error("Invalid campaign rig palette");
        }
        const auto& pieces = scene.wardrobes[i].pieces;
        const auto& cloth = scene.wardrobes[i].cloth;
        for (const auto& spec : type.garments) {
            if (spec.piece >= pieces.size() || spec.piece >= cloth.size() ||
                pieces[spec.piece].size() != 1 || spec.variant || spec.joints.empty() ||
                spec.joints.size() > 64 || !cloth[spec.piece] || cloth[spec.piece] > scene.crowd_count)
                throw std::runtime_error("Invalid physical garment range");
        }
        if (pieces.size() > std::tuple_size_v<Spread>) throw std::runtime_error("Too many campaign pieces");
        for (const auto& variants : pieces) {
            if (variants.empty() || std::ranges::max(variants) >= scene.fades.size())
                throw std::runtime_error("Invalid campaign piece range");
        }
    }
}

Mat4 rigid(const Mat4& first, const Mat4& second, const fps60::Turn& turn) {
    if (!turn.numerator || first == second) return first;
    if (turn.exact()) return second;
    return fps60::InterpolateJoint({{}, first}, {{}, second}, turn).value_or(first);
}

// A cloth receiver has its own matrix space, even when attached to
// the same actor. Never substitute the other endpoint's visibility or
// palette. Ambiguous data falls back to the body-anchored batch.
const ClothPart* garment(const World& world, const Member& actor, const GarmentSpec& spec) {
    const auto& cloth = world.cloth;
    if (cloth.count > cloth.parts.size() || cloth.used > cloth.palette.size()) return nullptr;
    const auto owner = static_cast<std::uint32_t>(&actor - world.units.data());
    const ClothPart* match = nullptr;
    for (const auto& part : std::span(cloth.parts).first(cloth.count)) {
        if (part.actor != owner || part.piece != spec.piece) continue;
        if (match || (!part.hidden && (part.joints != spec.joints.size() ||
                part.first >= cloth.used || part.joints >= cloth.used - part.first))) return nullptr;
        match = &part;
    }
    return match;
}

bool write_garment(const World& source, const ClothPart& part, const World& after,
                   const ClothPart* next, const fps60::Turn& turn, std::span<Mat4> dst) {
    if (dst.size() <= part.joints) return false;
    const auto* src = source.cloth.palette.data() + part.first;
    if (next && !next->hidden && next->graphic == part.graphic && turn.numerator) {
        const auto* other = after.cloth.palette.data() + next->first;
        dst[0] = rigid(*src, *other, turn);
        const float t = float(turn.numerator) / float(kStepNs);
        for (std::size_t i = 1; i <= part.joints; ++i) {
            for (int j = 0; j != 16; ++j) dst[i][j] = std::lerp(src[i][j], other[i][j], t);
        }
    } else {
        std::copy_n(src, 1 + part.joints, dst.begin());
    }
    dst[0][3] = 1.f;
    return true;
}

// The script advances light and camera fog separately. Keep the map's
// initialized values for a channel whose receiver was unavailable. The sky
// is a resource switch and must change only at the new snapshot.
void apply_atmosphere(const Atmosphere& a, const Atmosphere& b, float t, bool exact, Frame& frame) {
    const auto& current = exact ? b : a;
    auto blend = [t](const Vec4& from, const Vec4& to) {
        Vec4 result{};
        for (int i = 0; i < 3; ++i) result[i] = std::lerp(from[i], to[i], t);
        return result;
    };
    if (current.light_valid) {
        const auto& next = b.light_valid ? b : current;
        frame.direct = blend(current.direct, next.direct);
        frame.ambient = blend(current.ambient, next.ambient);
    }
    if (current.specular_valid) {
        frame.specular = blend(current.specular, b.specular_valid ? b.specular : current.specular);
        frame.specular[3] = 1.f;
    }
    if (current.fog_valid) {
        const auto& next = b.fog_valid ? b : current;
        frame.fog = blend(current.fog, next.fog);
        frame.fog_depth = current.fog_depth;
        if (!exact && b.fog_valid && t > 0.f) {
            // The camera interpolates the distances, not their reciprocals.
            frame.fog_depth[0] = std::lerp(a.fog_depth[0], b.fog_depth[0], t);
            frame.fog_depth[1] = 1.f / std::lerp(1.f/a.fog_depth[1], 1.f/b.fog_depth[1], t);
        }
    }
    // Cover a transient lookup failure only within this continuous pose pair.
    // A cut supplies the same endpoint twice, never the previous visit's sky.
    const auto& sky = current.sky_valid ? current : (exact ? a : b);
    frame.fog_depth[2] = sky.sky_valid && sky.alternate_sky ? 1.f : 0.f;
}

// The interval belongs to its end. Passes switch with the bank and never fade
// in, as in the game, and only the gains and the shake move between steps.
Screen blend_screen(const Screen& a, const Screen& b, float t) {
    Screen out = b;
    if (a.valid && b.valid) {
        auto mix = [t](float from, float to) { return std::lerp(from, to, t); };
        out.bloom.scene = mix(a.bloom.scene, b.bloom.scene);
        out.bloom.glow = mix(a.bloom.glow, b.bloom.glow);
        out.bloom.highlight = mix(a.bloom.highlight, b.bloom.highlight);
        out.bloom.threshold = mix(a.bloom.threshold, b.bloom.threshold);
        for (std::size_t i = 0; i < out.bloom.add.size(); ++i)
            out.bloom.add[i] = mix(a.bloom.add[i], b.bloom.add[i]);
        if (a.focus.on && b.focus.on)
            for (const auto value : {&Focus::distance, &Focus::near_edge, &Focus::far_edge,
                                     &Focus::near_step, &Focus::far_step})
                out.focus.*value = mix(a.focus.*value, b.focus.*value);
    } else if (a.valid) {
        out.bloom = a.bloom;
        out.focus = a.focus;
        out.blur = a.blur;
    }
    const auto before = std::span(a.effects).first(std::min(a.count, kMaxScreenEffects));
    for (auto& effect : std::span(out.effects).first(std::min(out.count, kMaxScreenEffects))) {
        const auto from = std::ranges::find_if(before, [&](const ScreenEffect& e) {
            return e.pass == effect.pass && e.slot == effect.slot;
        });
        // The shake is drawn at random for every step, so it is not a path.
        if (from == before.end()) continue;
        for (std::size_t i = 0; i < 4; ++i) {
            effect.colour[i] = std::lerp(from->colour[i], effect.colour[i], t);
            effect.mask[i] = std::lerp(from->mask[i], effect.mask[i], t);
        }
    }
    return out;
}

bool trail_pair(const TrailSignal& first, const TrailSignal& second) {
    return (first.flags & kTrailValid) && (second.flags & kTrailValid) &&
           !((first.flags | second.flags) & kTrailHeld) && first.clip == second.clip &&
           first.signal == second.signal && first.kind == second.kind &&
           first.start == second.start && first.duration == second.duration &&
           std::isfinite(first.cursor) && std::isfinite(second.cursor) && first.cursor < second.cursor;
}

struct TrailWindow {
    TrailSignal signal;
    float begin, end;
};

std::optional<TrailWindow> trail_window(const TrailSignal& first, const TrailSignal& second) {
    const auto& signal = (second.flags & kTrailActive) ? second : first;
    const float span = second.cursor - first.cursor;
    if (!(signal.flags & kTrailActive) || !signal.life || !std::isfinite(span)) return std::nullopt;
    const float begin = std::max(0.f, (float(signal.start) - first.cursor) / span);
    const float end = std::min(1.f, (float(std::uint64_t{signal.start} + signal.duration) - first.cursor) / span);
    if (begin >= end) return std::nullopt;
    return TrailWindow{signal, begin, end};
}

const Mat4* prop_matrices(const PropFrame& live, const PropState& state, std::uint32_t count) {
    return count && live.used <= live.poses.size() && state.first < live.used &&
           count <= live.used - state.first ? live.poses.data() + state.first : nullptr;
}

// World matrix of a piece that follows its state. `poses` are those of the row.
Mat4 prop_piece(const Profile& profile, const PropRow& row, const PropModel& model, const PropPiece& piece,
                const PropState& state, const Mat4* poses) {
    if (state.shown != PropShown::intact) return piece.joint == kNone ? row.root : poses[piece.joint];
    const auto& root = poses ? *poses : row.root;
    if (piece.joint == kNone) return root;
    const auto* pose = profile.prop_pose(model, state.clip, state.frame, piece.joint);
    if (!pose) pose = profile.prop_pose(model, 0, 0, piece.joint);
    return pose ? fps60::Multiply(*pose, root) : root;
}

// Whether two consecutive poses of one object in one state belong to the same
// motion. A clip advances a frame per step, repeats if it is the only one, and
// otherwise leads to the next, from a clip at rest or from the end of a moving one.
bool same_motion(const PropModel& model, const PropState& a, const PropState& b) {
    if (a.shown != PropShown::intact) return a.frame == detail::kWreckLive && b.frame == detail::kWreckLive;
    if (!model.clips) return true;
    if (a.clip >= model.clips || b.clip >= model.clips) return false;
    const bool ends = a.frame + 1u == model.frames[a.clip];
    if (a.clip == b.clip) return b.frame == a.frame || b.frame == a.frame + 1u ||
                                 (model.clips == 1 && ends && !b.frame);
    return b.clip == (a.clip + 1u) % model.clips && b.frame <= 1 && (!(a.clip & 1u) || ends);
}

bool same_scale(const Mat4& a, const Mat4& b) {
    for (int row = 0; row < 3; ++row) {
        const float x = std::hypot(a[4*row], a[4*row+1], a[4*row+2]);
        const float y = std::hypot(b[4*row], b[4*row+1], b[4*row+2]);
        if (!(std::abs(x - y) <= 1e-3f * std::max(x, y))) return false;
    }
    return true;
}

float blade_length(const Blade& blade) {
    return std::hypot(blade.tip[0]-blade.base[0], blade.tip[1]-blade.base[1], blade.tip[2]-blade.base[2]);
}

Vec4 transform(const Mat4& m, const Vec4& v, float u) {
    Vec4 out{0, 0, 0, u};
    for (int i = 0; i != 3; ++i)
        out[i] = v[0] * m[i] + v[1] * m[4+i] + v[2] * m[8+i] + m[12+i];
    return out;
}
}  // namespace

Battle::Battle(const Scene& scene)
    : scene_(scene), motion_(scene), sockets_(scene.rigs.size()), units_(frame_capacity(scene)),
      extra_draws_(scene) {
    motion_.records.reserve(2);
    if (scene.profile.key) {
        validate_campaign(scene);
        placements_.resize(scene.instance_capacity);
        ranges_.resize(scene.crowd_count);
        pending_.reserve(scene.instance_capacity);
        prop_ranges_.resize(scene.crowd_count);
        veiled_.reserve(std::min<std::size_t>(scene.veils.size(), kMaxAttenuated));
    }
    for (std::size_t i = scene.profile.key ? 0 : 1; i < scene.rigs.size(); ++i)
        for (std::size_t j = 0; j < scene.rigs[i].sockets.size(); ++j)
            sockets_[i].push_back(socket_bind(scene.rigs[i], j));
}

void Battle::TrailChannel::clear() {
    if (!active) return;
    for (auto& swing : history) swing.signal.life = 0;
    active = false;
}

void Battle::TrailChannel::push(const Swing& next) {
    auto& swing = history[next.serial % trail_steps];
    const auto& prev = history[(next.serial - 1u) % trail_steps];
    swing = next;
    if (prev.signal.life && prev.serial == next.serial - 1u && prev.blade == swing.blade &&
        prev.signal.clip == swing.signal.clip && prev.signal.signal == swing.signal.signal &&
        prev.end == 1.f && swing.begin == 0.f) {
        swing.first_serial = prev.first_serial;
        swing.first_fraction = prev.first_fraction;
    }
    active = true;
}

void Battle::track_sword(const World& a, const World& b) {
    const auto& trail = scene_.trail;
    if (!trail.offset || scene_.profile.key) return;  // The campaign brings every swing in its Extras.
    if (a.weapon != b.weapon || !b.weapon || b.weapon > trail.blades.size() ||
        !trail_pair(a.trail, b.trail)) return;
    const auto window = trail_window(a.trail, b.trail);
    if (!window) return;
    const auto& left = a.hero.sample;
    const auto& right = b.hero.sample;
    inphyy_swing_.push({window->signal,
                     {fps60::Multiply(motion_.grip_bind, left.body[65]),
                      fps60::Multiply(motion_.grip_bind, right.body[65])},
                     {left.root, right.root}, &trail.blades[b.weapon - 1],
                     right.serial, right.serial, window->begin, window->end, window->begin});
}

void Battle::draw_sword(Frame& frame, const Picture& picture) {
    const auto offset = scene_.trail.offset;
    if (!offset || offset >= units_.size() || strips_per_channel > (units_.size() - offset) / 2) return;
    frame.meta[1] = static_cast<std::uint32_t>(max_bones + offset);
    draw_trail(inphyy_swing_, frame, picture);
}

void Battle::draw_trail(const TrailChannel& channel, Frame& frame, const Picture& picture) {
    if (!channel.active) return;
    const float f = float(picture.fraction_ns) / float(kStepNs);
    // Traverse from the blade back through the arc. Its current length and
    // opacity are shared by every segment, including during the decay.
    std::uint32_t first_serial{};
    bool new_arc = true;
    float gap{}, extent{}, opacity{};
    for (unsigned age = 0; age != trail_steps; ++age) {
        const auto serial = picture.serial - age;
        const auto& swing = channel.history[serial % trail_steps];
        const auto& signal = swing.signal;
        if (!signal.life || serial != swing.serial || age > signal.life) continue;
        const float t = float(age) + f;
        const float stop = std::min(t, swing.end);
        if (swing.begin >= stop) continue;
        if (new_arc || first_serial != swing.first_serial) {
            new_arc = false;
            first_serial = swing.first_serial;
            gap = t - stop;
            const float emitted = float(serial - first_serial) + stop - swing.first_fraction;
            extent = std::min(std::max(emitted, 1.f), float(signal.life) - gap);
            opacity = std::min(1.f, extent / (.3f * signal.life));
        }
        const float start = std::max(swing.begin, t - gap - extent);
        if (extent <= 0 || start >= stop) continue;
        auto tip = swing.blade->tip;
        const auto& base = swing.blade->base;
        const float length = blade_length(*swing.blade);
        if (length < 1.f) continue;
        for (int i = 0; i < 3; ++i)
            tip[i] += (tip[i]-base[i]) * ((signal.length + signal.reach) / length);
        auto blade = [&](float at) {
            const fps60::Turn turn{0, std::uint64_t(std::llround(at * float(kStepNs))), kStepNs};
            const auto grip = rigid(swing.grip[0], swing.grip[1], turn);
            // Inphyy's grip is local to her stored actor root.
            return fps60::Multiply(grip, rigid(swing.root[0], swing.root[1], turn));
        };
        // Prematurely stitching from the end of a previous attack leaves a
        // diagonal flash. Every strip here belongs to just one simulation pair.
        auto m = blade(start);
        float a = start;
        for (unsigned j = 1; j <= trail_parts && a < stop; ++j) {
            const float b = std::min(stop, float(j) / trail_parts);
            if (b <= a) continue;
            const auto next = blade(b);
            const float u = std::clamp((t-a-gap) / extent, 0.f, 1.f);
            const float v = std::clamp((t-b-gap) / extent, 0.f, 1.f);
            if (v < 1.f) {
                const Vec4 corners[] = {transform(m, base, u), transform(m, tip, u),
                                        transform(next, base, v), transform(next, tip, v)};
                const auto i = scene_.trail.offset + 2 * frame.meta[2]++;
                for (int k = 0; k < 4; ++k)
                    std::copy_n(corners[k].begin(), 4, units_[i].begin() + 4*k);
                units_[i+1] = {float(signal.kind), opacity};
            }
            m = next;
            a = b;
        }
    }
}

bool Battle::write_actor(const World& a, const World& b, const Member* p, const Member* q,
                         const fps60::Turn& turn, float f, bool same, std::uint32_t rig_index,
                         std::size_t palette, Picture& pic) {
    const auto* actor = turn.exact() ? q : p;
    const auto& rig = scene_.rigs[rig_index];
    const auto usable = [&](const Member& m, const World& source) {
        return m.joints == rig.joints && m.first <= source.matrices && source.matrices <= kMaxPalette &&
               m.joints <= source.matrices - m.first;
    };
    const auto& source = turn.exact() ? b : a;
    const bool posed = actor->joints && usable(*actor, source);
    auto& root = units_[palette];
    root = same ? rigid(p->root, q->root, turn) : actor->root;
    if (same && p->root != q->root) ++pic.moving;
    ++pic.actors;
    // A distant actor still has a live root. Its instance selects the idle
    // palette until the simulation supplies a bank of joints again.
    if (!posed) return false;
    const auto* src = source.palettes.data() + actor->first;
    const auto* left = src;
    const auto* right = src;
    const bool blend = same && usable(*p, a) && usable(*q, b) && !turn.exact() && turn.numerator;
    auto* out = units_.data() + palette + 1;
    // Apply deltas in joint space, then handle sockets as rigid transforms.
    if (blend) {
        left = a.palettes.data() + p->first;
        right = b.palettes.data() + q->first;
        for (std::size_t k = 0; k < rig.joints; ++k)
            for (int i = 0; i < 16; ++i)
                out[k][i] = left[k][i] + (right[k][i] - left[k][i]) * f;
    } else {
        std::copy_n(src, rig.joints, out);
    }
    for (std::size_t j = 0; j < rig.sockets.size(); ++j) {
        const auto joint = rig.sockets[j];
        const auto& bind = sockets_[rig_index][j];
        out[rig.joints+j] = blend ?
            rigid(fps60::Multiply(bind, left[joint]), fps60::Multiply(bind, right[joint]), turn) :
            fps60::Multiply(bind, src[joint]);
    }
    root[3] = 1.f;  // Consumed and cleared by mesh.glsl.
    ++pic.posed;
    return true;
}

void Battle::assemble(const World& a, const World& b, std::uint32_t fraction_ns, Frame& frame, Picture& pic) {
    const fps60::Turn turn{0, fraction_ns, kStepNs};
    if (scene_.profile.key) return assemble_campaign(a, b, turn, frame, pic);

    RosterWalk previous(a, std::numeric_limits<std::uint32_t>::max());
    RosterWalk current(b, std::numeric_limits<std::uint32_t>::max());
    const float f = float(fraction_ns) / float(kStepNs);
    for (const auto& soldier : scene_.soldiers) {
        const auto* p = previous.find(soldier);
        const auto* q = current.find(soldier);
        units_[soldier.palette] = {};
        if (soldier.bow_rig) units_[soldier.bow_palette] = {};
        const auto* actor = turn.exact() ? q : p;
        if (!actor) continue;
        const bool bow = soldier.bow_rig && actor->kind == 13;
        if (!bow && actor->kind != soldier.kind) {
            ++pic.omitted;
            continue;
        }
        const auto rig = bow ? soldier.bow_rig : soldier.rig;
        const auto palette = bow ? soldier.bow_palette : soldier.palette;
        write_actor(a, b, p, q, turn, f, same_actor(p, q), rig, palette, pic);
    }
    frame.meta[0] = scene_.unit_matrices;
    frame.meta[3] = turn.exact() ? b.weapon : a.weapon;
    frame.units = units_;
    draw_sword(frame, pic);
}

// The scenery that the game can change, as in the shown bank. Without `next` it
// is exact. A row without its matrices falls back to the pieces that never leave
// its place.
void Battle::plan_props(const World& shown, const World* next) {
    const auto& profile = scene_.profile;
    const auto& live = shown.props;
    prop_draws_.clear();
    prop_moves_.clear();
    prop_counts_ = {};
    veiled_.clear();
    std::ranges::fill(prop_ranges_, InstanceRange{});
    const std::array cones{OcclusionCone(shown.occlusion), OcclusionCone((next ? next : &shown)->occlusion)};
    // `opacity` has both ends of a fade, or nothing for the opaque range.
    const auto place = [&](std::uint32_t range, bool shadow, const Mat4& from, const Mat4& to, bool moving,
                           std::array<float, 2> opacity) {
        auto& draw = prop_draws_.emplace_back(range, shadow, kNone, from);
        if (opacity[0] > 0.f || opacity[1] > 0.f) draw.placement[11] = std::max(opacity[0], kLeastOpacity);
        if (moving || opacity[0] != opacity[1]) {
            draw.move = static_cast<std::uint32_t>(prop_moves_.size());
            prop_moves_.push_back({0, from, to, opacity});
        }
        ++prop_ranges_[range].count;
        prop_ranges_[range].shadowless += !shadow;
    };
    for (std::size_t i = 0; i < profile.prop_rows.size(); ++i) {
        const auto& row = profile.prop_rows[i];
        auto state = i < live.count ? live.rows[i] : PropState{};
        const auto count = profile.prop_poses(row, state.shown);
        const auto* poses = prop_matrices(live, state, count);
        if (state.shown > PropShown::hidden && count && !poses) state.shown = PropShown::remains;
        if (state.shown == PropShown::hidden) continue;
        const bool intact = state.shown == PropShown::intact;
        const auto index = intact ? row.intact : row.broken;
        if (index >= profile.prop_models.size()) {
            ++prop_counts_.omitted;
            continue;
        }
        const auto& model = profile.prop_models[index];

        // The same object in the same state can fade, and move if its pose goes on.
        const auto* after = next && i < next->props.count ? &next->props.rows[i] : nullptr;
        if (after && (after->object != state.object || after->shown != state.shown)) after = nullptr;
        const auto* target = after ? prop_matrices(next->props, *after, count) : nullptr;
        const bool moves = after && (!count || (poses && target)) && same_motion(model, state, *after) &&
                           (count || (model.clips && (state.clip != after->clip || state.frame != after->frame)));
        const bool remains = state.shown == PropShown::remains;
        std::array opacity{state.opacity, after ? after->opacity : state.opacity};
        if (remains) opacity = {1.f, 1.f};
        // A wreck loses its shadow before it fades. A rock keeps it.
        const bool shadow = row.shadow && (intact || (opacity[0] >= 1.f && opacity[1] >= 1.f));
        if (row.fades) {
            // The last alpha that an object receives in a step is this one.
            const auto& at = intact && poses ? *poses : row.root;
            for (std::size_t k = 0; k < 2; ++k)
                if (const float veil = cones[k](at[12], at[14], false); veil < 1.f && opacity[k] > 0.f)
                    opacity[k] = veil;
        }
        for (const auto& piece : std::span(profile.prop_pieces).subspan(model.first_piece, model.pieces)) {
            const bool fixed = !intact && state.shown != PropShown::broken && piece.keep;
            if (remains && !fixed) continue;
            // The camera only fades the main object, which the remains become at the end.
            const bool fades = (!fixed || remains) && !(opacity[0] >= 1.f && opacity[1] >= 1.f);
            if (fades && !(opacity[0] > 0.f) && !(opacity[1] > 0.f)) continue;
            const auto from = fixed ? row.root : prop_piece(profile, row, model, piece, state, poses);
            if (!bounded(from) || prop_draws_.size() == placements_.size()) {
                ++prop_counts_.omitted;
                continue;
            }
            auto to = moves && !fixed ? prop_piece(profile, row, model, piece, *after, target) : from;
            const bool moving = from != to && bounded(to) && nearby(from, to) && same_scale(from, to);
            if (!moving) to = from;
            const auto& batch = scene_.batches[piece.batch];
            place((fades ? batch.fade_crowd : batch.crowd) - 1u, fixed ? row.shadow : shadow, from, to, moving,
                  fades ? opacity : std::array<float, 2>{});
            prop_counts_.moving += moving;
            prop_counts_.fading += fades;
        }
    }
    prop_counts_.drawn = static_cast<std::uint32_t>(prop_draws_.size());

    if (cones[0] || cones[1]) {
        for (const auto& veil : scene_.veils) {
            const auto& at = veil.placement;
            const std::array opacity{cones[0](at[12], at[14], veil.cells), cones[1](at[12], at[14], veil.cells)};
            if (opacity[0] >= 1.f && opacity[1] >= 1.f) continue;
            // Without room the rest stay opaque.
            if (veiled_.size() == kMaxAttenuated || prop_draws_.size() == placements_.size()) break;
            veiled_.push_back(veil.instance);
            place(veil.range, false, at, at, false, opacity);
        }
    }

    // Group by range, with the pieces that cast a shadow first. The two cursors
    // end where the final counts are.
    prop_placements_.resize(prop_draws_.size());
    std::uint32_t first = 0;
    for (auto& range : prop_ranges_) {
        const auto count = range.count;
        range = {first, 0, count - range.shadowless};
        first += count;
    }
    for (const auto& draw : prop_draws_) {
        auto& range = prop_ranges_[draw.range];
        const auto slot = range.first + (draw.shadow ? range.count++ : range.shadowless++);
        prop_placements_[slot] = draw.placement;
        if (draw.move != kNone) prop_moves_[draw.move].slot = slot;
    }
    for (auto& range : prop_ranges_) {
        const auto casters = range.count;
        range.count = range.shadowless;
        range.shadowless -= casters;
    }
}

void Battle::props(const World& a, const World& b, const fps60::Turn& turn, Picture& pic) {
    const bool exact = turn.exact();
    const auto& shown = exact ? b : a;
    const std::pair pair{shown.hero.time_ns, exact ? 0 : b.hero.time_ns};
    if (pair != prop_pair_) {
        plan_props(shown, exact ? nullptr : &b);
        prop_pair_ = pair;
    }
    const float f = float(turn.numerator) / float(kStepNs);
    for (const auto& move : prop_moves_) {
        auto& placement = prop_placements_[move.slot];
        placement = rigid(move.from, move.to, turn);
        if (move.opacity[0] > 0.f || move.opacity[1] > 0.f)
            placement[11] = std::max(std::lerp(move.opacity[0], move.opacity[1], f), kLeastOpacity);
    }
    pic.props = prop_counts_;
    pic.veiled = static_cast<std::uint32_t>(veiled_.size());
}

// Actors and objects of an engine cutscene. Each part has its own root and
// palette in the bank. Returns the unit matrices in use after them.
std::size_t Battle::cinema(const World& a, const World& b, const fps60::Turn& turn,
                           std::size_t used, Picture& pic) {
    const bool exact = turn.exact();
    const auto& shown = exact ? b : a;
    const auto& models = scene_.profile.scene_models;
    const auto parts_of = [](const World& world) {
        return std::span(world.cinema.parts).first(std::min(world.cinema.count, kMaxCinemaParts));
    };
    const auto valid = [&](const World& world, const CinemaPart& part) {
        return part.model < models.size() && part.joints && part.joints == models[part.model].joints.size() &&
               world.matrices <= kMaxPalette && part.first <= world.matrices &&
               part.joints <= world.matrices - part.first && std::isfinite(part.opacity) && bounded(part.root) &&
               std::ranges::all_of(std::span(world.palettes).subspan(part.first, part.joints),
                                   [](const Mat4& m) { return bounded(m); });
    };
    pic.cinema_activation = shown.cinema.activation;
    pic.cinema_frame = shown.cinema.frame;
    const auto parts = parts_of(shown);
    const auto others = exact || a.cinema.activation != b.cinema.activation ? decltype(parts){} : parts_of(b);
    const float f = float(turn.numerator) / float(kStepNs);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (!valid(shown, part) || 1 + part.joints > units_.size() - used ||
            pending_.size() + prop_placements_.size() == placements_.size()) {
            ++pic.cinema.omitted;
            continue;
        }
        const auto same = [&](const CinemaPart& other) {
            return other.object == part.object && other.model == part.model;
        };
        auto match = i < others.size() && same(others[i]) ? others.begin() + i : std::ranges::find_if(others, same);
        const auto* from = shown.palettes.data() + part.first;
        const Mat4* to = nullptr;
        if (match != others.end() && !part.held && !match->held && valid(b, *match)) {
            to = b.palettes.data() + match->first;
            // Some roots stay at the origin of the scene, so the first joint tells.
            if (!nearby(fps60::Multiply(*from, part.root), fps60::Multiply(*to, match->root))) to = nullptr;
        }
        const float end = to ? match->opacity : part.opacity;
        const bool fades = part.opacity < 1.f || end < 1.f;
        if (!(part.opacity > 0.f) && !(end > 0.f)) continue;

        const auto& model = models[part.model];
        auto* const out = units_.data() + used;
        out[0] = to ? rigid(part.root, match->root, turn) : part.root;
        out[0][3] = 1.f;  // Selects the palette after it, as in write_actor().
        if (!to || !turn.numerator) {
            std::copy_n(from, part.joints, out + 1);
        } else if (model.role == SceneRole::rigid) {
            out[1] = rigid(*from, *to, turn);
        } else {
            for (std::size_t k = 0; k < part.joints; ++k)
                for (int j = 0; j < 16; ++j) out[1 + k][j] = std::lerp(from[k][j], to[k][j], f);
        }
        const auto range = model.range + (fades ? 1u : 0u);
        pending_.push_back({range, 0, static_cast<std::uint32_t>(max_bones + used),
                            fades ? std::max(std::lerp(part.opacity, end, f), kLeastOpacity) : 0.f});
        ++ranges_[range].count;
        used += 1 + part.joints;
        ++pic.cinema.drawn;
        pic.cinema.moving += to != nullptr;
        pic.cinema.fading += fades;
    }
    return used;
}

// Its material blends, so it always uses the fading range of its model, which has
// no other instance. Without a palette it keeps the rest pose.
std::size_t Battle::arrow(std::size_t used, Picture& pic) {
    const auto& pose = extras_.arrow();
    const auto* model = pose.on ? scene_.profile.scene_model(target_arrow_skin) : nullptr;
    if (!model || model->joints.size() != 1 || units_.size() - used < 2 || !bounded(pose.root) ||
        pending_.size() + prop_placements_.size() == placements_.size()) return used;
    units_[used] = pose.root;
    units_[used][3] = 1.f;  // Selects the palette after it, as in write_actor().
    units_[used + 1] = pose.joints ? pose.palette[0] : Mat4{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    pending_.push_back({model->range + 1, 0, static_cast<std::uint32_t>(max_bones + used), target_arrow_opacity});
    ++ranges_[model->range + 1].count;
    pic.elements.arrow = 1;
    return used + 2;
}

// 8221F558 poses the solid cloud and its points alike. Both roots go before the palette,
// where the solid one selects it. Past frame 200 the points grow and at 210 both fade.
std::size_t Battle::sparks(std::size_t used, const Mat4& camera) {
    spark_runs_.clear();
    const auto* model = scene_.spark_points[1] ? scene_.profile.scene_model(spark_skin) : nullptr;
    if (!model || model->joints.size() != spark_joints) return used;
    for (const auto& cloud : extras_.sparks()) {
        if (!(cloud.fade > 0.f)) continue;
        if (units_.size() - used < 2 + spark_joints || pending_.size() + prop_placements_.size() == placements_.size() ||
            !bounded(cloud.points) || !bounded(cloud.solid) ||
            !std::ranges::all_of(cloud.palette, [](const Mat4& m) { return bounded(m); })) continue;
        units_[used] = cloud.points;
        units_[used + 1] = cloud.solid;
        units_[used + 1][3] = 1.f;  // As in write_actor().
        std::ranges::copy(cloud.palette, units_.begin() + used + 2);
        const auto base = static_cast<std::uint32_t>(max_bones + used);
        const bool fades = cloud.fade < 1.f;
        const auto range = model->range + (fades ? 1u : 0u);
        // Whether it has a shadow is not known, so it has none.
        pending_.push_back({range, 0, base + 1, fades ? std::max(cloud.fade, kLeastOpacity) : 0.f, true});
        ++ranges_[range].count;
        ++ranges_[range].shadowless;
        const float size = 200000.f * (1.f + std::max(cloud.cursor - 200.f, 0.f) * .05f);
        // One point in 16 is enough to know how much of the image they cover.
        constexpr std::size_t stride = 16;
        const auto clip = fps60::Multiply(cloud.points, camera);
        float fill = 0.f;
        const auto points = std::span(scene_.vertices).subspan(scene_.spark_points[0], scene_.spark_points[1]);
        for (std::size_t i = 0; i < points.size(); i += stride) {
            const auto& p = points[i];
            Vec4 at{0, 0, 0, 1};
            for (std::size_t j = 0; j < 4; ++j) {
                if (!(p.weights[j] > 0.f)) continue;
                const auto place = transform(cloud.palette[std::min<std::size_t>(p.joints[j], spark_joints - 1)],
                                             {p.position[0], p.position[1], p.position[2]}, 1.f);
                for (std::size_t k = 0; k < 3; ++k) at[k] += p.weights[j] * place[k];
            }
            std::array<float, 4> c;
            for (std::size_t k = 0; k < 4; ++k) c[k] = clip[k] * at[0] + clip[4 + k] * at[1] + clip[8 + k] * at[2] + clip[12 + k];
            if (!(c[3] > 1.f) || std::abs(c[0]) > c[3] || std::abs(c[1]) > c[3]) continue;
            const float side = std::min(size / c[3], 255.f);
            fill += float(stride) * side * side;
        }
        spark_runs_.push_back({base, size, cloud.fade, fill});
        used += 2 + spark_joints;
    }
    return used;
}

void Battle::assemble_campaign(const World& a, const World& b, const fps60::Turn& turn,
                               Frame& frame, Picture& pic) {
    const bool exact = turn.exact();
    RosterWalk active(exact ? b : a, scene_.profile.groups);
    RosterWalk other(exact ? a : b, scene_.profile.groups);
    const float f = float(turn.numerator) / float(kStepNs);
    apply_atmosphere(a.atmosphere, b.atmosphere, f, exact, frame);
    // No actor draw when the displayed bank has no player. The live army still
    // uses its own palettes and roots.
    if (frame.draw_player) frame.meta[3] = exact ? b.weapon : a.weapon;
    std::size_t used = 0;
    std::fill(ranges_.begin(), ranges_.end(), InstanceRange{});
    pending_.clear();
    props(a, b, turn, pic);
    const auto room = placements_.size() - prop_placements_.size();

    for (; active.head(); active.advance()) {
        const auto& actor = *active.head();
        const auto* match = other.find(actor);
        const auto* p = exact ? match : &actor;
        const auto* q = exact ? &actor : match;
        const bool bubble = actor.kind == kRyvius && actor.slot % kRyviusSlots;
        const bool same = match && actor.squad == match->squad && same_actor(p, q) &&
                          (!bubble || q->phase > p->phase);
        const auto* type = scene_.profile.unit(actor.kind);
        if (!type) {
            ++pic.omitted;
            continue;
        }
        const auto& rig = scene_.rigs[type->rig];
        const auto& wardrobe = scene_.wardrobes[type - scene_.profile.types.data()];
        const auto& pieces = wardrobe.pieces;
        float opacity = 0.f;
        if (actor.kind != kRyvius) {
            opacity = actor.phase;
            if (same && !exact && turn.numerator && q->phase) {
                // The first fading step follows a fully opaque, zero-tagged one.
                const float start = p->phase ? p->phase : 1.f;
                opacity = std::lerp(start, q->phase, f);
            }
        }
        // 820954B0 and 8208DE98 turn off the shadow of a fallen unit (object+196) below
        // half its opacity. A thrown weapon keeps its own.
        const bool shadowless = opacity && !projectile_kind(actor.kind) && actor.phase && actor.phase < .5f;
        const std::size_t palette = actor.joints ? rig.joints + rig.sockets.size() : 0;
        if (1 + palette > units_.size() - used || pieces.size() > room - pending_.size()) {
            ++pic.omitted;
            continue;
        }
        const bool posed = write_actor(a, b, p, q, turn, f, same, type->rig, used, pic);

        // Neither the root nor its palette overlaps the optional trail region.
        const auto root = static_cast<std::uint32_t>(max_bones + used);
        used += 1 + (posed ? palette : 0);
        const Spread* spread = nullptr;
        if (actor.group < scene_.spreads.size() && actor.slot < scene_.spreads[actor.group].size())
            spread = &scene_.spreads[actor.group][actor.slot];
        for (std::uint32_t piece = 0; piece < pieces.size(); ++piece) {
            const auto& variants = pieces[piece];
            const auto worn = actor.variants[piece];
            const auto defaults = wardrobe.defaults[piece];
            const auto count = defaults && defaults < variants.size() ? defaults : variants.size();
            const auto choice = worn && worn <= variants.size()
                ? worn - 1u : (spread ? (*spread)[piece] : variant_seed(actor, piece)) % count;
            auto range = variants[choice];
            auto placement = root;
            if (!type->garments.empty() && wardrobe.cloth[piece]) {
                const auto spec = std::ranges::find(type->garments, piece, &GarmentSpec::piece);
                const auto& owner = exact ? b : a;
                const auto* part = spec == type->garments.end() ? nullptr : garment(owner, actor, *spec);
                if (part && part->hidden) continue;
                const auto* next = part && !exact && same ? garment(b, *q, *spec) : nullptr;
                // Without room for its own palette the piece follows the body.
                if (part && write_garment(owner, *part, b, next, turn, std::span(units_).subspan(used))) {
                    placement = static_cast<std::uint32_t>(max_bones + used);
                    used += 1 + part->joints;
                    range = wardrobe.cloth[piece] - 1u;
                    ++pic.garments;
                }
            }
            const auto fade = opacity ? scene_.fades[range] : 0u;
            if (fade) range = fade - 1;
            pending_.push_back({range, rig.base, placement, fade ? opacity : 0.f, shadowless});
            ++ranges_[range].count;
            ranges_[range].shadowless += shadowless;
        }
    }

    pic.omitted += active.skipped();
    used = cinema(a, b, turn, used, pic);
    // The original draw publishes the spin in the root. Interpolate only
    // the same live item in adjacent banks and never retain a collected one.
    const auto drops = [](const World& w) {
        return std::span(w.drops).first(std::min(kMaxDrops, w.drop_count));
    };
    const auto following = drops(b);
    for (const auto& drop : drops(exact ? b : a)) {
        if (used + 2 > units_.size() || pending_.size() >= room) break;
        if (drop.model >= scene_.profile.scene_models.size() || !bounded(drop.root)) continue;
        const auto& model = scene_.profile.scene_models[drop.model];
        if (model.role != SceneRole::rigid || model.joints.size() != 1) continue;
        auto& root = units_[used];
        root = drop.root;
        if (!exact && turn.numerator) {
            const auto match = std::ranges::lower_bound(following, drop.handle & 0xFFFFu, {},
                [](const Drop& item) { return item.handle & 0xFFFFu; });
            if (match != following.end() && match->handle == drop.handle && match->graphic == drop.graphic &&
                match->model == drop.model && bounded(match->root) && nearby(drop.root, match->root))
                root = rigid(drop.root, match->root, turn);
        }
        root[3] = 1.f;
        units_[used + 1] = Mat4{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        pending_.push_back({model.range, 0, static_cast<std::uint32_t>(max_bones + used), 0.f});
        ++ranges_[model.range].count;
        used += 2;
    }
    // Any of the two lenses gives the aspect, which only changes with the window.
    extras_.assemble(a, b, turn, {frame.right[0], frame.right[1], frame.right[2]},
                     {frame.up[0], frame.up[1], frame.up[2]}, (exact ? b : a).hero.sample.aspect);
    used = arrow(used, pic);
    used = sparks(used, frame.camera);

    // Prefix sums reserve one contiguous run per range. Reuse count as its
    // write cursor so the final ranges are ready for both Vulkan passes. The
    // scenery has ranges of its own, already complete. The units without a shadow
    // go last.
    std::uint32_t first = 0;
    for (std::size_t i = 0; i < ranges_.size(); ++i) {
        const auto& prop = prop_ranges_[i];
        const auto count = ranges_[i].count + prop.count;
        ranges_[i] = {first, prop.count, prop.shadowless + ranges_[i].shadowless};
        std::copy_n(prop_placements_.begin() + prop.first, prop.count, placements_.begin() + first);
        first += count;
    }
    for (const bool shadowless : {false, true})
        for (const auto& entry : pending_) {
            if (entry.shadowless != shadowless) continue;
            auto& range = ranges_[entry.range];
            Mat4 placement{};
            placement[3] = static_cast<float>(entry.idle_base);
            placement[7] = static_cast<float>(entry.root);
            placement[11] = entry.opacity;
            placement[15] = 1.f;
            placements_[range.first + range.count++] = placement;
        }
    if (pic.elements.arrow) {
        // The game has not been seen to give the arrow a shadow.
        auto& range = ranges_[scene_.profile.scene_model(target_arrow_skin)->range + 1];
        range.shadowless = range.count;
    }
    // Without persistent IDs a change of index may be a different light.
    // As with costumes, choose the bank that owns the displayed formation.
    const auto& lights = exact ? b.lights : a.lights;
    used += extra_draws_.write(extras_, lights, pic.elements.arrow, spark_runs_, frame,
                               std::span(units_).subspan(used), used);
    pic.elements = extra_draws_.counts();
    used += write_lights(lights, frame, std::span(units_).subspan(used), used);
    frame.meta[0] = static_cast<std::uint32_t>(used);
    frame.units = std::span<const Mat4>(units_).first(used);
    frame.placements = std::span<const Mat4>(placements_).first(first);
    frame.ranges = ranges_;
    frame.veiled = veiled_;
}

void Battle::effects(const MeshEmissions& batch, Frame& frame, Picture& pic) {
    pic.mesh_candidates = batch.candidates;
    pic.mesh_submitted = batch.submitted;
    pic.mesh_rejected = batch.rejected;
    pic.mesh_skipped = batch.skipped;
    pic.mesh_reasons = batch.reasons;
    pic.mesh_first_polygon = batch.first_polygon;
    pic.mesh_raster_seen = batch.raster_seen;
    pic.mesh_state = batch.state;
    const auto& models = scene_.profile.particles.meshes;
    const auto base = frame.units.size();
    if (!batch.count || batch.count > batch.list.size() ||
        base + 2 * batch.count > units_.size() || models.empty()) return;

    std::uint32_t count = 0, runs = 0;
    for (const auto& mesh : std::span(batch.list).first(batch.count)) {
        const auto& r = mesh.raster;
        const bool depth = (r.depth & 2u) != 0;
        const bool test = (r.color_control & 8u) != 0;
        const auto threshold = std::bit_cast<float>(r.alpha_ref);
        const auto blend = mesh.opaque ? ParticleBlend::alpha : ClassifyMeshBlend(r.blend);
        const auto sampling = mission::mesh_sampling::Classify(r.texture_fetch);
        if (mesh.model >= models.size() || (r.color_mask & 0xFFFFu) != 15u || (r.color_control & 16u) ||
            !mission::MeshDepth(r.depth, mesh.opaque) || (mesh.opaque && r.blend != mission::kBlendDisabled) ||
            (test && ((r.color_control & 7u) != 6u || !(threshold >= 0.f && threshold <= 1.f))) ||
            blend == ParticleBlend::unsupported ||
            (sampling & (mission::mesh_sampling::bad_address | mission::mesh_sampling::bad_filter))) {
            ++pic.mesh_skipped;
            continue;
        }
        // Xenos bit 2 chooses the front winding. Resolve the two cull bits
        // to screen winding before comparing draws or binding the pipeline.
        const auto faces = r.polygon & 3u;
        if (faces == 3) {
            ++pic.mesh_skipped;
            continue;
        }
        const auto cull = !faces ? EffectCull::none :
            ((faces == 1) == bool(r.polygon & 4u) ? EffectCull::clockwise : EffectCull::counter_clockwise);
        if (!runs || effect_runs_[runs-1].model != mesh.model ||
            effect_runs_[runs-1].blend != blend || effect_runs_[runs-1].depth != depth ||
            effect_runs_[runs-1].sampling != sampling || effect_runs_[runs-1].cull != cull ||
            effect_runs_[runs-1].opaque != mesh.opaque)
            effect_runs_[runs++] = {count, 0, mesh.model, blend, depth, sampling, cull, mesh.opaque};
        pic.mesh_opaque += mesh.opaque;
        ++effect_runs_[runs-1].count;
        units_[base + 2 * count] = mesh.world;
        units_[base + 2 * count + 1] = {mesh.color[0], mesh.color[1], mesh.color[2], mesh.color[3],
                                        test ? threshold : -1.f};
        ++count;
    }
    if (!count) return;
    frame.particles[2] = static_cast<std::uint32_t>(max_bones + base);
    frame.particles[3] = count;
    frame.effects_drawn = std::span(effect_runs_).first(runs);
    frame.units = std::span<const Mat4>(units_).first(base + 2 * count);
    frame.meta[0] = static_cast<std::uint32_t>(frame.units.size());
}

// Use the existing quad index buffer (0,2,1,1,2,3). Keep each original
// triangle's winding and diagonal, including QuadList's 0-to-2 diagonal.
// Rain uses just the first three indices and one instance per triangle.
void Battle::weather(const WeatherBatch& batch, Frame& frame, Picture& pic) {
    if (!batch.count || batch.count > batch.draws.size() || batch.used > batch.vertices.size()) return;
    constexpr std::array<unsigned, 4> triangle{0, 2, 1, 0};
    constexpr std::array<unsigned, 4> strip{0, 2, 1, 3};
    constexpr std::array<unsigned, 4> quad{1, 0, 2, 3};
    const auto& textures = scene_.profile.particles.textures;
    auto base = frame.units.size();
    std::uint32_t prefix = 0;
    std::uint32_t drawn = 0;
    for (std::uint32_t i = 0; i < batch.count; ++i) {
        const auto& draw = batch.draws[i];
        const bool rain = draw.kind == WeatherKind::rain, fog = draw.kind == WeatherKind::fog;
        const unsigned stride = rain ? 3 : 4;
        if (draw.first != prefix || !draw.count || draw.count > batch.used - prefix || draw.count % stride ||
            draw.texture >= textures.size() || textures[draw.texture].volume ||
            draw.kind > WeatherKind::fog || draw.clamp > 15 || draw.cull > 2 ||
            !WeatherBlend(draw.blend) || !std::isfinite(draw.threshold)) return;
        const auto count = draw.count / stride;
        if (base + 2 * count > units_.size()) return;
        frame.weather[i] = {draw.kind, draw.texture, static_cast<std::uint32_t>(max_bones + base),
                            count, draw.factor, draw.particle_info, draw.threshold, draw.blend,
                            static_cast<EffectCull>(draw.cull), draw.clamp, draw.depth};
        const auto& order = rain ? triangle : fog ? quad : strip;
        for (unsigned n = 0; n < count; ++n) {
            auto& position = units_[base++];
            auto& attributes = units_[base++];
            for (unsigned j = 0; j < 4; ++j) {
                const auto& p = batch.vertices[prefix + n * stride + order[j]];
                position[4*j] = p.x;
                position[4*j + 1] = p.y;
                position[4*j + 2] = p.z;
                position[4*j + 3] = p.u;
                attributes[4*j] = p.dx;
                attributes[4*j + 1] = p.dy;
                attributes[4*j + 2] = p.v;
                attributes[4*j + 3] = 0.f;
            }
        }
        prefix += draw.count;
        drawn |= 1u << static_cast<unsigned>(draw.kind);
    }
    if (prefix != batch.used) return;
    pic.emissions.weather.drawn = drawn;
    frame.weather_count = batch.count;
    frame.units = std::span<const Mat4>(units_).first(base);
    frame.meta[0] = static_cast<std::uint32_t>(base);
}

void Battle::particles(const Stream& stream, std::uint64_t now, Frame& frame, Picture& pic) {
    if (!scene_.particle_pack || pic.discrete || !stream.depth()) return;
    // D finishes the matching bank roughly 45 ms after U. Give the effects
    // two simulation steps, leaving the camera and poses on their own clock.
    // The three states belong to one uninterrupted visit and camera. If U
    // stalls, finish the two outstanding draws instead of freezing an old flash.
    const auto elapsed = now > phase_ ? now - phase_ : 0;
    const auto advance = static_cast<unsigned>(std::min<std::uint64_t>(elapsed / kStepNs, 2));
    const auto back = 2u - advance;
    if (back >= stream.depth()) return;
    const auto& state = stream.ago(back);
    if (!state.emissions.update_ns || state.emissions.update_ns != state.hero.time_ns ||
        state.emissions.generation != state.generation || state.map != scene_.profile.key) return;
    // Carry every tagged bank, including banks without visible quads. On a
    // discontinuity sample() starts with an invalid history key.
    frame.history = {1ull + state.generation, state.camera, state.hero.time_ns, state.hero.sample.serial};
    pic.emission_ns = state.hero.time_ns;
    pic.emission_serial = state.hero.sample.serial;
    pic.emission_phase_ns = static_cast<std::uint32_t>(std::min(elapsed - advance * kStepNs, kStepNs));
    static_assert(max_quads == EmitterBatch::capacity);
    const auto& textures = scene_.profile.particles.textures;

    // Use exactly this draw tag, including timestamp, visit, bank and camera.
    // Never fill a missing bank by replaying the last visible particles.
    stream.visit_emitters(state.emissions, [&](const EmitterBatch& batch) {
        pic.emission_state = 1u + static_cast<std::uint32_t>(batch.status);
        pic.emissions = batch.diagnostics;
        // The rigid world list finishes before the independent billboard pass.
        // D invalidates both on bank changes, but a missing billboard pass
        // must not hide an already validated mesh in this same list.
        effects(batch.meshes, frame, pic);
        if (batch.status != EmitterStatus::complete) return;
        if (batch.weather.count) weather(batch.weather, frame, pic);
        const auto used = frame.units.size();
        if (batch.count > batch.quads.size() ||
            batch.material_count > batch.materials.size() || batch.fade_count > batch.fades.size() ||
            used + 2 * batch.count > units_.size()) return;

        std::uint32_t count = 0, runs = 0;
        for (const auto& quad : std::span(batch.quads).first(batch.count)) {
            if (quad.raster_index >= batch.material_count) return;
            const auto& material = batch.materials[quad.raster_index];
            const auto texture = static_cast<unsigned>(quad.material);
            if (texture >= textures.size() || material.material != quad.material) return;
            const auto& r = material.raster;
            const auto blend = ClassifyEmitterBlend(r);
            // The final composite samples only RGB. The accumulated alpha of
            // the resolved target is never consumed by a subsequent draw.
            // WorldDepth already checked the direction of the guest projection.
            const auto z = r.depth & 0x77u;
            if (blend == ParticleBlend::unsupported || (r.color_mask & 7u) != 7u ||
                (z != 0x32u && z != 0x62u) || (r.color_control & 31u) != 14u ||
                !(std::abs(std::bit_cast<float>(r.alpha_ref) - 1.f / 255.f) <= 1e-6f)) {
                ++pic.skipped_quads;
                continue;
            }
            float alpha = quad.rgba[3];
            if (quad.depth_fade != kNoEmitterFade) {
                if (quad.depth_fade >= batch.fade_count) return;
                const auto& fade = batch.fades[quad.depth_fade];
                const auto& a = fade.anchor;
                const auto& m = frame.camera;
                const float z = m[3] * a[0] + m[7] * a[1] + m[11] * a[2] + m[15];
                if (!std::isfinite(z) || !(fade.far_z > fade.near_z)) return;
                const float ratio = (fade.far_z - z) / (fade.far_z - fade.near_z);
                alpha = quad.curve_alpha * (fade.base_alpha * std::min(1.f, ratio));
            }
            if (!quad.size || !bounded(alpha, 1e6f) || alpha <= 0.f || !bounded(quad.volume_z, 1e6f)) continue;
            auto& record = units_[used + 2 * count];
            record = {quad.center[0], quad.center[1], quad.center[2], quad.volume_z,
                      quad.rgba[0], quad.rgba[1], quad.rgba[2], alpha};
            auto& corners = units_[used + 2 * count + 1];
            for (unsigned i = 0; i < 4; ++i) {
                const float x = (i & 1) ? 1.f : -1.f, y = (i & 2) ? -1.f : 1.f;
                corners[4 * i]     = x * quad.right[0] + y * quad.up[0];
                corners[4 * i + 1] = x * quad.right[1] + y * quad.up[1];
                corners[4 * i + 2] = material.uv[i][0];
                corners[4 * i + 3] = material.uv[i][1];
            }
            if (!runs || particle_runs_[runs-1].texture != texture ||
                particle_runs_[runs-1].blend != blend || particle_runs_[runs-1].history != material.history ||
                particle_runs_[runs-1].repeat_history != material.repeat_history)
                particle_runs_[runs++] = {count, 0, texture, blend, material.history, material.repeat_history};
            ++particle_runs_[runs-1].count;
            ++count;
            // Low 31 entries stay individually identifiable. Bit 31 means
            // at least one additional material was present in this picture.
            pic.particle_mask |= 1u << std::min(texture, 31u);
            pic.volume_quads += textures[texture].volume;
        }
        if (!count) return;
        frame.particles[0] = static_cast<std::uint32_t>(max_bones + used);
        frame.particles[1] = count;
        frame.particles_drawn = std::span(particle_runs_).first(runs);
        frame.units = std::span<const Mat4>(units_).first(used + 2 * count);
        frame.meta[0] = static_cast<std::uint32_t>(frame.units.size());
    });
}

SampleResult Battle::build(Stream& stream, std::uint64_t now, Frame& frame, Picture& pic) {
    stream.take();
    if (!stream.depth()) return SampleResult::inactive;
    const auto& last = stream.ago(0);
    // The last bank of an earlier visit to this same map is not an image of
    // this one. Age and continuity never decide whether there is a scene.
    if (last.session != stream.session() || last.map != scene_.profile.key) return SampleResult::inactive;
    if (last.session != session_) {
        session_ = last.session;
        newest_ = phase_ = pair_end_ = visual_ = 0;
        origin_ = last.hero.time_ns;
        lost();
        inphyy_swing_.clear();
    }
    if (last.hero.time_ns != newest_) {
        newest_ = last.hero.time_ns;
        if (stream.depth() == 1 || !phase_) {
            phase_ = visual_ = newest_;
            pair_end_ = 0;
            inphyy_swing_.clear();
        } else {
            // Smooth launch jitter without changing the game's 25 ms step.
            // A large hitch cuts history rather than stretching one attack.
            const auto predicted = phase_ + kStepNs;
            const auto error = static_cast<std::int64_t>(newest_) - static_cast<std::int64_t>(predicted);
            const bool hitch = std::abs(error) >= 12'500'000;
            phase_ = hitch ? newest_ : predicted + std::clamp<std::int64_t>(error / 16, -250'000, 250'000);
        }
    }
    // Nothing moves until the next bank, so leave its last image alone. The
    // age is known only now: a fresh bank ends a hitch in this same paint.
    if (newest_ > now || (now - newest_ >= kMaxAgeNs && drawn_ns_ == phase_))
        return SampleResult::stalled;
    const auto desired = now > delay_ns ? now - delay_ns : 0;
    visual_ = std::min(phase_, std::max(visual_, desired));
    const auto distance = [](const World& world) {
        return DrawDistance::for_view(world.draw_distance, world.cinema.frame);
    };
    const auto compose = [&](const World& a, const World& b, std::uint32_t part) {
        const auto& shown = part == kStepNs ? b : a;
        pic.take = {shown.shot, shown.camera, shown.session, shown.generation};
        pic.take_ns = shown.hero.time_ns;
        assemble(a, b, part, frame, pic);
        const auto range = distance(shown);
        range.extend_fog(frame.fog_depth[0], frame.fog_depth[1]);
        frame.right[3] = range.scale - 1.f;
        frame.up[3] = range.bias;
        // The clock of the passes runs from the first endpoint, and restarts on
        // the bank that is drawn alone.
        const float t = float(part) / float(kStepNs);
        frame.screen = blend_screen(a.screen, b.screen, t);
        frame.screen.blur_tick = shown.screen.blur_tick;
        frame.screen.effect_tick = shown.screen.effect_tick;
        frame.step_age = part == kStepNs ? 0.f : t;
        particles(stream, now, frame, pic);
        return SampleResult::ok;
    };
    // The game turns the light at once, so its direction is never blended.
    const auto sun = [](const World& state) {
        return state.atmosphere.sun_valid ? &state.atmosphere.sun : nullptr;
    };
    // A missing update or a camera cut has no interpolable endpoints. Draw
    // one complete, current native snapshot rather than switching pipelines.
    auto discrete = [&](const World& state) {
        if (!motion_.single(state)) return SampleResult::pose;
        pair_end_ = 0;
        inphyy_swing_.clear();
        pic = {now, state.hero.time_ns, state.hero.sample.serial, std::uint32_t(kStepNs),
               0, 0, 0, desired > phase_ ? 1u : 0u, double(visual_ - origin_) * 1e-9, 1};
        frame = sample(scene_, Camera{}, pic.seconds, &motion_, true, 0., sun(state), distance(state));
        return compose(state, state, kStepNs);
    };
    if (stream.depth() == 1) return discrete(stream.ago(0));
    const unsigned back = stream.depth() >= 3 && visual_ < phase_ - kStepNs ? 1 : 0;
    const auto& a = stream.ago(back+1);
    const auto& b = stream.ago(back);
    const auto start = phase_ - (1 + back) * kStepNs;
    const auto part = static_cast<std::uint32_t>(visual_ > start ?
        std::min(visual_ - start, kStepNs) : 0);
    if (pair_end_ != b.hero.time_ns) {
        if (!motion_.pair(a, b)) return discrete(part == kStepNs ? b : a);
        // A trail survives neither a teleport nor another body.
        if (a.player == Presence::drawn && b.player == Presence::drawn &&
            a.hero.sample.identity == b.hero.sample.identity && nearby(a.hero.sample.root, b.hero.sample.root))
            track_sword(a, b);
        else inphyy_swing_.clear();
        pair_end_ = b.hero.time_ns;
    }
    pic = {now, b.hero.time_ns, b.hero.sample.serial, part, 0, 0, 0,
           desired > phase_ ? 1u : 0u, double(visual_ - origin_) * 1e-9};
    const auto& shown = part == kStepNs ? b : a;
    frame = sample(scene_, Camera{}, pic.seconds, &motion_, true, double(part)*1e-9,
                   sun(shown), distance(shown));
    return compose(a, b, part);
}

}  // namespace n3::vk_scene
