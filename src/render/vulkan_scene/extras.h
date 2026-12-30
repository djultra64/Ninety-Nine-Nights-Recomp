#pragma once

// The elements of mission_extras.h at the instant of one picture. Everything is
// in world space and expanded as far as the CPU has to: the renderer only builds
// corners. Header only, so that the check can drive it without a Battle.
#include "fps60/mission_stream.h"
#include "fps60/pose.h"
#include "fps60/timeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace n3::vk_scene {

// Draw order among ribbons, sprites, shafts and flare: ascending. All of them
// follow the ground marks, which follow the opaque scene.
constexpr std::uint32_t extra_order(std::uint8_t priority, std::uint16_t slot) {
    return std::uint32_t{priority} << 16 | slot;
}

struct GroundRing {
    float x, z, radius;
    std::uint32_t target;  // 1 for GUARDIANTARGET, 0 for GUARDIAN.
};

struct TargetArrowPose {
    bool on{};
    std::uint32_t joints{};
    mission::Matrix root{};
    std::array<mission::Matrix, mission::TargetArrow::kJoints> palette{};
};

// One cross section. Corners at position + side * (v - .5) * width, for v = 0 and 1,
// with side = normalize(cross(eye - position, tangent)).
struct RibbonSection {
    std::array<float, 3> position;
    float age;  // In steps. Negative ahead of the clock.
    std::array<float, 3> tangent;
    float reserved{};
};
// Of a blade: the base, the texture coordinate from 0 at the weapon, and the tip.
static_assert(sizeof(RibbonSection) == 32);

struct RibbonRun {
    std::uint32_t first{}, count{};  // Sections of one triangle strip.
    std::uint32_t order{};
    mission::Name texture{}, normals{};  // The normals are those of a blade.
    mission::StripBlend blend{};
    bool animated{}, blade{};
    float width{}, life{}, rate{};  // u = clamp(age, 0, life) * rate
    float alpha{}, depth{};         // Volume coordinate of an animated ribbon, in [0, 1).
    std::array<float, 2> ripple{};  // Scale and offset of a blade's u in its refraction.
};

// Something of the game that this picture does not show, and why.
struct Loss {
    const char* what;
    std::uint32_t count;
};

struct SpriteRun {
    std::uint32_t first{}, count{};  // In Extras::sprites.
    std::uint32_t order{};
    mission::Name texture{};
    mission::StripBlend blend{};
    float radius{}, alpha{};
};

struct FlarePiece {
    std::uint32_t texture;  // 0 to 3 for FLARE1 to FLARE4.
    std::array<float, 2> centre;
    float size;
    std::array<float, 3> colour;
};

struct FlareStreak {
    float size, alpha;
};

// Positions and sizes in units of half the screen width, X to the right and Y
// upwards. NDC is {x, y * aspect}, with the sign of Y that the viewport needs.
struct FlareView {
    static constexpr std::uint32_t kPieces = 9, kStreaks = 20;
    bool on{};
    std::uint32_t order{};
    std::array<float, 2> sun{};
    float aspect{}, ratio{}, glare{};  // Alpha of a piece: tex.a * (ratio * visibility - glare).
    std::uint32_t pieces{};
    std::array<FlarePiece, kPieces> piece{};
    std::array<FlareStreak, kStreaks> streak{};
};

// The disc itself is SUN, and its visible part is what the streaks enlarge.
inline constexpr std::array<float, 3> flare_disc_colour{.96862745f, .96862745f, .90196078f};
inline constexpr float flare_disc_size = .1f;

class Extras {
public:
    static constexpr std::uint32_t kSections = 16384;

    std::span<const GroundRing> rings() const { return std::span(rings_).first(ring_count_); }
    const TargetArrowPose& arrow() const { return arrow_; }
    std::span<const RibbonSection> sections() const { return sections_; }
    std::span<const RibbonRun> ribbons() const { return ribbons_; }
    // Valid until the next build of the same Battle.
    std::span<const std::array<float, 3>> sprites() const { return sprites_; }
    std::span<const SpriteRun> sprite_runs() const { return sprite_runs_; }
    std::span<const mission::LightShaft> shafts() const { return shafts_; }
    std::span<const mission::SunRay> rays() const { return rays_; }
    std::uint32_t shaft_order() const { return shaft_order_; }
    const FlareView& flare() const { return flare_; }
    std::span<const mission::StoneField> stones() const { return std::span(stones_).first(stone_count_); }
    std::span<const mission::SparkCloud> sparks() const { return std::span(sparks_).first(spark_count_); }
    std::span<const mission::Liquid> liquids() const { return std::span(liquids_).first(liquid_count_); }
    std::span<const std::array<float, 3>> liquid_points() const { return liquid_points_; }
    std::span<const Loss> losses() const { return losses_; }
    std::uint64_t unknown_classes() const { return unknown_classes_; }  // As in mission::Extras.

    void clear() {
        ring_count_ = shaft_order_ = stone_count_ = spark_count_ = liquid_count_ = 0;
        liquid_points_.clear();
        losses_.clear();
        unknown_classes_ = 0;
        arrow_.on = false;
        arrow_.joints = 0;
        sections_.clear();
        ribbons_.clear();
        sprites_ = {};
        sprite_runs_.clear();
        shafts_ = {};
        rays_ = {};
        flare_ = {};
    }

    // The set of elements is that of the displayed bank, as for the actors.
    void assemble(const mission::World& a, const mission::World& b, const fps60::Turn& turn,
                  std::array<float, 3> right, std::array<float, 3> up, float aspect) {
        clear();
        const bool exact = turn.exact();
        const float f = turn.denominator ? float(turn.numerator) / float(turn.denominator) : 0.f;
        const auto& shown = exact ? b : a;
        const auto* next = exact || !turn.numerator || &a == &b ? nullptr : &b;
        marks(shown.extras.marks, next ? &next->extras.marks : nullptr, f);
        arrow(shown.extras.arrow, next ? &next->extras.arrow : nullptr, turn, f);
        losses(shown.extras);
        lines(shown.extras.lines, next ? &next->extras.lines : nullptr, f);
        blades(shown.extras.blades, next ? &next->extras.blades : nullptr, f);
        std::ranges::stable_sort(ribbons_, {}, &RibbonRun::order);
        for (const auto& s : std::span(shown.extras.sprites.list).first(shown.extras.sprites.count))
            sprite_runs_.push_back({s.first, s.count, extra_order(s.priority, s.slot), s.texture, s.blend,
                                    s.radius, s.alpha});
        std::ranges::stable_sort(sprite_runs_, {}, &SpriteRun::order);
        sprites_ = std::span(shown.extras.sprites.points).first(shown.extras.sprites.used);
        const auto& light = shown.extras.shafts;
        shafts_ = std::span(light.list).first(light.count);
        if (light.rays_on) rays_ = light.rays;
        shaft_order_ = extra_order(light.priority, light.slot);
        stones(shown.extras.stones, next ? &next->extras.stones : nullptr, f);
        sparks(shown.extras.sparks, next ? &next->extras.sparks : nullptr, turn, f);
        liquids(shown.extras.liquids, next ? &next->extras.liquids : nullptr, f);
        if (shown.extras.flare.on) flare(shown.extras.flare, right, up, aspect);
    }

private:
    using V = std::array<float, 3>;

    static V mix(const V& a, const V& b, float t) {
        return {std::lerp(a[0], b[0], t), std::lerp(a[1], b[1], t), std::lerp(a[2], b[2], t)};
    }
    static V minus(const V& a, const V& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
    static float length(const V& a) { return std::sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]); }
    static bool close(const V& a, const V& b) { return length(minus(a, b)) < 500.f; }

    void lose(const char* what, std::uint32_t count = 1) {
        if (count) losses_.push_back({what, count});
    }

    void losses(const mission::Extras& all) {
        unknown_classes_ = all.unknown_classes;
        const auto& f = all.faults;
        lose("mark:unreadable", f.ground);
        lose("arrow:unreadable", f.arrow);
        lose("ribbon:unreadable", f.lines);
        lose("blade:unreadable", f.blades);
        lose("sprite:unreadable", f.sprites);
        // Bit by bit, as mission::ShaftFault. The last three are of the streaks.
        constexpr std::array shaft_causes{
            "shaft:list", "shaft:record", "shaft:count", "shaft:texture_index", "shaft:size", "shaft:direction",
            "shaft:place", "shaft:full_bank", "shaft:ray_state", "shaft:ray_ends", "shaft:ray_width"};
        for (std::size_t i = 0; i < shaft_causes.size(); ++i) lose(shaft_causes[i], all.shafts.faults >> i & 1);
        lose("flare:unreadable", f.flare);
        lose("stones:unreadable", f.stones);
        lose("spark:unreadable", f.sparks);
        lose("liquid:unreadable", f.liquids);
        lose("ribbon:full_bank", all.lines.dropped);
        lose("blade:full_bank", all.blades.dropped);
        lose("sprite:full_bank", all.sprites.dropped);
        lose("stones:full_bank", all.stones.dropped);
        lose("spark:full_bank", all.sparks.dropped);
        lose("liquid:full_bank", all.liquids.dropped);
    }

    // The curve of 823B3CB0, with the directions as tangents over the whole segment.
    static V curve(const mission::LinePoint& a, const mission::LinePoint& b, float s) {
        const float s2 = s*s, s3 = s2*s;
        V out;
        for (std::size_t i = 0; i < 3; ++i)
            out[i] = (2*s3 - 3*s2 + 1) * a.position[i] + (s3 - 2*s2 + s) * a.direction[i] +
                     (3*s2 - 2*s3) * b.position[i] + (s3 - s2) * b.direction[i];
        return out;
    }

    // The ring moves on the line of the root of its actor.
    void marks(const mission::GroundMarks& shown, const mission::GroundMarks* next, float f) {
        const auto count = std::min<std::uint32_t>(shown.count, rings_.size());
        std::size_t hint = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto& from = shown.list[i];
            GroundRing ring{from.x, from.z, from.radius, i < shown.targets};
            if (next && next->count) {
                // Both lists keep the order of the squads.
                for (std::size_t tries = 0; tries < next->count; ++tries, ++hint) {
                    const auto& to = next->list[hint % next->count];
                    if (to.handle != from.handle) continue;
                    const float dx = to.x - from.x, dz = to.z - from.z;
                    if (dx*dx + dz*dz < 500.f*500.f) {
                        ring.x += dx * f;
                        ring.z += dz * f;
                    }
                    ++hint;
                    break;
                }
            }
            rings_[ring_count_++] = ring;
        }
    }

    void arrow(const mission::TargetArrow& shown, const mission::TargetArrow* next, const fps60::Turn& turn, float f) {
        if (!shown.on) return;
        arrow_.on = true;
        arrow_.root = shown.root;
        arrow_.joints = shown.joints;
        std::copy_n(shown.palette.begin(), shown.joints, arrow_.palette.begin());
        // Another squad is another place, not a path.
        if (!next || !next->on || next->object != shown.object ||
            !close({shown.root[12], shown.root[13], shown.root[14]}, {next->root[12], next->root[13], next->root[14]}))
            return;
        arrow_.root = fps60::InterpolateJoint({{}, shown.root}, {{}, next->root}, turn).value_or(shown.root);
        if (next->joints != shown.joints) return;
        for (std::uint32_t j = 0; j < shown.joints; ++j)
            for (std::size_t k = 0; k < 16; ++k)
                arrow_.palette[j][k] = std::lerp(shown.palette[j][k], next->palette[j][k], f);
    }

    void lines(const mission::LineBatch& shown, const mission::LineBatch* next, float f) {
        for (const auto& line : std::span(shown.list).first(shown.count)) {
            const mission::Line* later = nullptr;
            if (next)
                for (const auto& other : std::span(next->list).first(next->count))
                    if (other.slot == line.slot && other.born == line.born && other.kind == line.kind &&
                        other.texture == line.texture) later = &other;
            const auto first = sections_.size();
            RibbonRun run{.first = static_cast<std::uint32_t>(first), .order = extra_order(line.priority, line.slot),
                          .texture = line.texture, .blend = line.blend, .animated = line.animated,
                          .width = line.width, .alpha = line.alpha};
            const auto here = std::span(shown.points).subspan(line.first, line.count);
            const auto there = later ? std::span(next->points).subspan(later->first, later->count) : here;
            if (line.kind == mission::LineKind::trail) trail(line, here, later, there, f, run);
            else batch(line, here, later, there, f, run);
            run.count = static_cast<std::uint32_t>(sections_.size() - first);
            if (run.count < 2 || sections_.size() > kSections) {
                if (run.count >= 2) lose("ribbon:sections");
                sections_.resize(first);
                continue;
            }
            tangents(std::span(sections_).subspan(first));
            ribbons_.push_back(run);
        }
    }

    // 823B3DE8.
    static V spline(const V& before, const V& from, const V& to, const V& after, float t) {
        const float t2 = t*t, t3 = t2*t;
        V out;
        for (std::size_t i = 0; i < 3; ++i)
            out[i] = .5f * ((2*t2 - t3 - t) * before[i] + (3*t3 - 5*t2 + 2) * from[i] +
                            (4*t2 - 3*t3 + t) * to[i] + (t3 - t2) * after[i]);
        return out;
    }

    void blades(const mission::BladeTrails& shown, const mission::BladeTrails* next, float f) {
        const auto same = [](const mission::BladeTrail& a, const mission::BladeTrail& b) {
            return a.slot == b.slot && a.start == b.start;
        };
        const auto shown_list = std::span(shown.list).first(shown.count);
        const auto ticks = next ? next->now - shown.now : 0;
        if (ticks > 4) next = nullptr;  // Another scene, or a clock that went back.
        const float clock = next ? f * float(ticks) : 0.f;
        const auto next_list = next ? std::span(next->list).first(next->count) : shown_list.first(0);
        // The next step already has the points on the way to it.
        for (const auto& trail : shown_list) {
            const auto later = std::ranges::find_if(next_list, [&](const auto& other) { return same(trail, other); });
            blade(later == next_list.end() ? trail : *later, shown.now, clock);
        }
        for (const auto& trail : next_list)
            if (std::ranges::none_of(shown_list, [&](const auto& other) { return same(trail, other); }))
                blade(trail, shown.now, clock);
    }

    // 822170D0 and 82217E30. Every point brings up to 40 pieces of a spline, of base and
    // tip apart, and the length of the blade is that of the point. The texture covers what
    // is left of the swing, from the newest point back. `clock` counts from `base`.
    void blade(const mission::BladeTrail& trail, std::uint32_t base, float clock) {
        const auto points = std::span(trail.points).first(trail.count);
        if (points.size() < 2 || !(trail.life > 0.f)) return;
        const auto since = [&](std::uint32_t tick) { return static_cast<float>(static_cast<std::int32_t>(tick - base)); };
        const float newest = std::min(since(points.back().tick), clock), start = since(trail.start);
        const float window = clock - start <= trail.life ? std::max(newest - start, 1.f)
                                                         : trail.life - (clock - newest);
        if (!(window > 0.f)) return;
        const auto first = sections_.size();
        bool open = false;
        for (std::size_t i = 1; i < points.size(); ++i) {
            const auto& from = points[i - 1];
            const auto& to = points[i];
            const auto& before = points[i > 1 ? i - 2 : 0];
            const float begin = since(from.tick), span = std::max(since(to.tick) - begin, 1e-3f);
            const float low = std::max((newest - window - begin) / span, 0.f);
            const float high = std::min((newest - begin) / span, 1.f);
            if (!(low < high)) continue;
            const float size = length(minus(to.tip, to.base));
            const auto emit = [&](float s) {
                const auto root = spline(before.base, from.base, to.base, to.next_base, s);
                auto tip = s > 0.f ? spline(before.tip, from.tip, to.tip, to.next_tip, s) : from.tip;
                const auto along = minus(tip, root);
                if (const float reach = length(along); s > 0.f && reach > 1e-6f)
                    for (std::size_t k = 0; k < 3; ++k) tip[k] = root[k] + along[k] * (size / reach);
                sections_.push_back({root, std::clamp((newest - begin - s * span) / window, 0.f, 1.f), tip});
            };
            if (!open) emit(low);
            open = true;
            const int n = static_cast<int>(std::min(length(minus(to.tip, from.tip)) * .1f, 39.f)) + 1;
            for (int j = 1; j <= n; ++j) {
                const float s = float(j) / float(n);
                if (s <= low) continue;
                emit(std::min(s, high));
                if (s >= high) break;
            }
        }
        const auto count = static_cast<std::uint32_t>(sections_.size() - first);
        if (count < 2 || sections_.size() > kSections) {
            if (count >= 2) lose("blade:sections");
            sections_.resize(first);
            return;
        }
        // 82217528 counts the ages of the refraction from the clock, not from the newest point.
        const float elapsed = std::clamp(clock - start, 1.f, trail.life);
        ribbons_.push_back({.first = static_cast<std::uint32_t>(first), .count = count,
                            .order = extra_order(trail.priority, trail.slot), .texture = trail.texture,
                            .normals = trail.normals, .blend = trail.blend, .blade = true,
                            .alpha = std::min(1.f, window / (.3f * trail.life)),
                            .ripple = {window / elapsed, (clock - newest) / elapsed}});
    }

    static void tangents(std::span<RibbonSection> strip) {
        const auto last = strip.size() - 1;
        for (std::size_t i = 0; i <= last; ++i)
            strip[i].tangent = minus(strip[std::min(i + 1, last)].position, strip[i ? i - 1 : 0].position);
    }

    static int pieces(const V& a, const V& b, float step) {
        return static_cast<int>(std::min(length(minus(b, a)) / step, 4.f)) + 1;
    }

    // Between two steps the ribbon is that of the second one, with its newest
    // segment drawn up to the present and the points that it loses still going.
    void trail(const mission::Line& line, std::span<const mission::LinePoint> here, const mission::Line* later,
               std::span<const mission::LinePoint> there, float f, RibbonRun& run) {
        std::array<mission::LinePoint, mission::LineBatch::kLinePoints + 1> points;
        const auto age = [](std::uint32_t a, std::uint32_t b) { return static_cast<float>(static_cast<std::int32_t>(a - b)); };
        const auto same = [](const mission::LinePoint& a, const mission::LinePoint& b) { return a.position == b.position; };
        // Times count from the clock of the first step.
        const float head = age(line.stamp, line.pushed);
        float clock = 0.f, low = head - float(here.size() - 1), high = head, life = line.life;
        std::size_t count = here.size();
        float newest = head;
        const auto moved = later ? later->pushed - line.pushed : 0;
        const bool grown = later && moved == 1 && there.size() >= 2 && same(there[there.size() - 2], here.back()) &&
                           close(there.back().position, here.back().position);
        const bool still = later && !moved && there.size() == here.size() && same(there.back(), here.back());
        std::ranges::copy(here, points.begin());
        if (grown) {
            points[count++] = there.back();
            const float ahead = age(later->stamp, line.pushed);
            newest = ahead;
            clock = f;
            low = std::lerp(low, ahead - float(there.size() - 1), f);
            high = std::lerp(high, ahead, f);
        }
        if (grown || still) life = std::lerp(life, later->life, f);
        run.life = life;
        run.rate = 1.f / life;
        if (line.animated) {
            const double at = (double(line.pushed) + clock) / line.period;
            run.depth = static_cast<float>(at - std::floor(at));
        }
        const float oldest = newest - float(count - 1);
        const auto emit = [&](std::size_t i, float s) {
            sections_.push_back({curve(points[i], points[i + 1], s), clock - (oldest + float(i) + s), {}});
        };
        bool open = false;
        for (std::size_t i = 0; i + 1 < count; ++i) {
            const float begin = oldest + float(i);
            const float from = std::max(low - begin, 0.f), to = std::min(high - begin, 1.f);
            if (from >= 1.f || to <= 0.f) continue;
            if (!open) emit(i, from);
            open = true;
            const int n = pieces(points[i].position, points[i + 1].position, line.step);
            for (int j = 1; j <= n; ++j) {
                const float s = float(j) / float(n);
                if (s <= from) continue;
                emit(i, std::min(s, to));
                if (s >= to) break;
            }
        }
    }

    // 82204E28. The texture runs along the length, from the last point to the first.
    void batch(const mission::Line& line, std::span<const mission::LinePoint> here, const mission::Line* later,
               std::span<const mission::LinePoint> there, float f, RibbonRun& run) {
        std::array<mission::LinePoint, mission::LineBatch::kLinePoints> points;
        const auto count = here.size();
        std::ranges::copy(here, points.begin());
        if (later && there.size() == count && close(here.front().position, there.front().position) &&
            close(here.back().position, there.back().position))
            for (std::size_t i = 0; i < count; ++i) points[i].position = mix(here[i].position, there[i].position, f);
        float total = 0.f;
        for (std::size_t i = 0; i < count; ++i) {
            points[i].direction = minus(points[std::min(i + 1, count - 1)].position, points[i ? i - 1 : 0].position);
            if (i) total += length(minus(points[i].position, points[i - 1].position));
        }
        const float life = line.normalized ? 1.f : total;
        if (!(life > 0.f)) return;
        run.life = life;
        run.rate = line.normalized ? 1.f : .025f;
        const float unit = 1.f / float(line.capacity);
        sections_.push_back({points[0].position, life, {}});
        for (std::size_t i = 1; i < count; ++i) {
            const int n = pieces(points[i - 1].position, points[i].position, line.step);
            for (int j = 1; j <= n; ++j) {
                const float s = float(j) / float(n);
                sections_.push_back({curve(points[i - 1], points[i], s), life - (float(i) + s) * unit * life, {}});
            }
        }
    }

    void stones(const mission::StoneFields& shown, const mission::StoneFields* next, float f) {
        for (const auto& from : std::span(shown.list).first(shown.count)) {
            auto& field = stones_[stone_count_++] = from;
            if (!next) continue;
            for (const auto& to : std::span(next->list).first(next->count)) {
                if (to.slot != from.slot || to.centre != from.centre) continue;
                field.pull = std::lerp(from.pull, to.pull, f);
                for (std::size_t i = 0; i < 2; ++i)
                    field.layers[i].lift = std::lerp(from.layers[i].lift, to.layers[i].lift, f);
            }
        }
    }

    void sparks(const mission::SparkClouds& shown, const mission::SparkClouds* next, const fps60::Turn& turn, float f) {
        for (const auto& from : std::span(shown.list).first(shown.count)) {
            auto& cloud = sparks_[spark_count_++] = from;
            if (!next) continue;
            for (const auto& to : std::span(next->list).first(next->count)) {
                if (to.slot != from.slot || to.object != from.object || to.cursor < from.cursor ||
                    to.cursor > from.cursor + 1.5f) continue;
                cloud.cursor = std::lerp(from.cursor, to.cursor, f);
                cloud.fade = std::lerp(from.fade, to.fade, f);
                cloud.points = fps60::InterpolateJoint({{}, from.points}, {{}, to.points}, turn).value_or(from.points);
                cloud.solid = fps60::InterpolateJoint({{}, from.solid}, {{}, to.solid}, turn).value_or(from.solid);
                for (std::size_t j = 0; j < cloud.palette.size(); ++j)
                    for (std::size_t k = 0; k < 16; ++k)
                        cloud.palette[j][k] = std::lerp(from.palette[j][k], to.palette[j][k], f);
            }
        }
    }

    void liquids(const mission::Liquids& shown, const mission::Liquids* next, float f) {
        for (const auto& from : std::span(shown.list).first(shown.count)) {
            auto& sheet = liquids_[liquid_count_++] = from;
            const auto here = std::span(shown.points).subspan(from.first, std::size_t{from.side} * from.side);
            sheet.first = static_cast<std::uint32_t>(liquid_points_.size());
            liquid_points_.insert(liquid_points_.end(), here.begin(), here.end());
            if (!next) continue;
            for (const auto& to : std::span(next->list).first(next->count)) {
                if (to.slot != from.slot || to.flat != from.flat || to.side != from.side || to.life != from.life ||
                    to.elapsed < from.elapsed || to.elapsed > from.elapsed + 1.5f) continue;
                sheet.elapsed = std::lerp(from.elapsed, to.elapsed, f);
                for (std::size_t i = 0; i < here.size(); ++i)
                    liquid_points_[sheet.first + i] = mix(here[i], next->points[to.first + i], f);
            }
        }
    }

    // 82200CF0. The visibility of the disc is only known on the GPU.
    void flare(const mission::LensFlare& lens, const V& right, const V& up, float aspect) {
        struct Row { std::uint32_t texture; float size; V colour; float factor; };
        constexpr V green{.023f, .63f, .118f}, brown{.32f, .157f, .04f}, olive{.16f, .24f, .04f};
        static constexpr std::array<Row, FlareView::kPieces> rows{{
            {0, .15f, green, .75f}, {1, .30f, green, .51f}, {2, .15f, brown, .42f},
            {0, .20f, brown, .33f}, {1, .25f, brown, .11f}, {2, .30f, brown, -.22f},
            {3, .15f, olive, -.45f}, {1, .40f, olive, -.60f}, {2, .20f, olive, -.80f},
        }};
        const auto dot = [](const V& a, const V& b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; };
        const V ahead{right[1]*up[2] - right[2]*up[1], right[2]*up[0] - right[0]*up[2], right[0]*up[1] - right[1]*up[0]};
        const float cosine = dot(lens.sun, ahead);
        if (!(cosine > 0.f) || !(aspect > 0.f)) return;
        constexpr float diagonal = 1.41421356f, edge = flare_disc_size * .5f;
        const float x = 1.7320508f * dot(lens.sun, right), y = 1.7320508f * dot(lens.sun, up);
        if (std::abs(x) - edge >= 1.f || std::abs(y) - edge >= 1.f / aspect) return;
        flare_.on = true;
        flare_.order = extra_order(lens.priority, lens.slot);
        flare_.sun = {x, y};
        flare_.aspect = aspect;
        flare_.ratio = (diagonal - std::sqrt(x*x + y*y)) / diagonal;
        flare_.glare = std::pow(cosine, 50.f);
        const float cos2 = cosine * cosine;
        for (std::uint32_t i = 0; i < FlareView::kStreaks; ++i)
            flare_.streak[i] = {std::lerp(flare_disc_size, 1.f, float(i + 1) / 20.f) * cos2,
                                .06f * cos2 * cos2 * float(20 - i) / 20.f};
        for (const auto& row : rows) {
            const float size = std::min(row.size * flare_.ratio, .3f);
            if (!(size > 1e-5f)) continue;
            flare_.piece[flare_.pieces++] = {row.texture, {x * row.factor, y * row.factor}, size, row.colour};
        }
    }

    std::array<GroundRing, 256> rings_{};
    std::array<mission::StoneField, mission::StoneFields::kFields> stones_{};
    std::array<mission::SparkCloud, mission::SparkClouds::kClouds> sparks_{};
    std::array<mission::Liquid, mission::Liquids::kLiquids> liquids_{};
    std::vector<std::array<float, 3>> liquid_points_;
    std::uint32_t ring_count_{}, shaft_order_{}, stone_count_{}, spark_count_{}, liquid_count_{};
    std::uint64_t unknown_classes_{};
    std::vector<Loss> losses_;
    TargetArrowPose arrow_{};
    std::vector<RibbonSection> sections_;
    std::vector<RibbonRun> ribbons_;
    std::vector<SpriteRun> sprite_runs_;
    std::span<const std::array<float, 3>> sprites_{};
    std::span<const mission::LightShaft> shafts_{};
    std::span<const mission::SunRay> rays_{};
    FlareView flare_{};
};

}  // namespace n3::vk_scene
