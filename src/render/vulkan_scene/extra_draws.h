#pragma once

// GPU records of the ground marks and the elements of extras.h. One matrix or a
// part of it per quad, whose corners extras.vert builds. Header only, like extras.h.
#include "extras.h"
#include "scene.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace n3::vk_scene {

inline constexpr std::string_view target_arrow_skin = "MN_ENEMY_TARGET_ARROW.SKIN";
inline constexpr float target_arrow_opacity = .8f;  // Of its own material, which blends.

struct ExtraCounts {
    std::uint32_t light_marks{}, rings{}, arrow{}, ribbons{}, blades{}, sprites{}, shafts{}, stones{}, flare{};
    std::uint32_t sparks{}, liquids{};
    std::uint32_t dropped{};  // Left out of this picture, for the causes of the mask.
    std::uint64_t causes{};   // Bits of ExtraDraws::causes().
    bool rejected{};          // The renderer refused the picture with all of them.

    // Those of the lists of extra draws, without the arrow and the flare.
    std::uint32_t listed() const { return light_marks + rings + ribbons + blades + sprites + shafts + stones + sparks + liquids; }
};

class ExtraDraws {
public:
    explicit ExtraDraws(const Scene& scene) : scene_(scene) {
        if (!scene.profile.key || !scene.particle_pack) return;
        std::string missing;
        const auto find = [&](std::string_view name) {
            const auto found = particle_texture(scene, name);
            if (!found) (missing += ' ') += name;
            return found;
        };
        glow_ = find("GLOW256");
        rings_ = {find("GUARDIAN"), find("GUARDIANTARGET")};
        for (std::size_t i = 0; i < shafts_.size(); ++i) shafts_[i] = find(shaft_textures[i]).has_value();
        stones_ = find("STONES16_N");
        cloud_ = find(spark_texture);
        liquids_ = {find("SWIZZLE_VOL"), find("DIFFUSE4WATER")};
        flare_ = true;
        for (const auto name : flare_textures) flare_ &= find(name).has_value();
        if (scene.ground.heights.empty()) missing += " (terrain grid)";
        if (!scene.profile.scene_model(target_arrow_skin)) (missing += ' ') += target_arrow_skin;
        if (!missing.empty()) std::fprintf(stderr, "N3 elements of the campaign not drawn, missing:%s\n", missing.c_str());
        marks_.reserve(3);
    }

    const ExtraCounts& counts() const { return counts_; }

    // Every distinct element left out and why, as "ribbon:blend:ARROWLINE.DDS:0/4/1".
    // The log has each one once, and the bits of a picture name its own.
    static constexpr std::size_t max_causes = 64;
    std::string causes(std::uint64_t mask) const {
        std::string out;
        for (std::size_t i = 0; i < causes_.size(); ++i)
            if (mask >> i & 1) (out += out.empty() ? "" : "|") += causes_[i];
        return out;
    }

    // Returns the matrices written to `out`, which starts at `base` in Frame::units.
    // `arrow` tells whether the arrow of the target, a model, found its place, and
    // `sparks` has the clouds that found theirs.
    std::size_t write(const Extras& extras, const mission::LocalLights& lights, bool arrow,
                      std::span<const SparkRun> sparks, Frame& frame, std::span<Mat4> out, std::size_t base) {
        marks_.clear();
        ordered_.clear();
        runs_.clear();
        counts_ = {};
        frame.sparks_drawn = {};
        for (const auto& loss : extras.losses()) lose(loss.what, loss.count);
        for (std::uint64_t left = extras.unknown_classes(); left; left &= left - 1)
            lose("effect:class:" + std::to_string(std::countr_zero(left)));
        counts_.arrow = arrow;
        if (extras.arrow().on && !arrow)
            lose(scene_.profile.scene_model(target_arrow_skin) ? "arrow:room" : "arrow:model");
        out_ = out;
        base_ = base;
        used_ = 0;
        cells_ = 0;
        if (scene_.particle_pack) {
            ground(extras, lights, frame.camera);
            ribbons(extras);
            sprites(extras);
            shafts(extras, frame.eye_time);
            stones(extras);
            clouds(extras, sparks, frame);
            liquids(extras, frame.camera);
            frame.flare = flare(extras.flare());
        } else {
            const auto asked = extras.rings().size() + extras.ribbons().size() + extras.sprite_runs().size() +
                               extras.shafts().size() + extras.rays().size() + extras.stones().size() +
                               extras.sparks().size() + extras.liquids().size() +
                               extras.flare().on;
            if (asked) lose("all:pack", static_cast<std::uint32_t>(asked));
        }
        std::ranges::stable_sort(ordered_, {}, &std::pair<std::uint32_t, ExtraRun>::first);
        for (const auto& [order, run] : ordered_) runs_.push_back(run);
        frame.marks_drawn = marks_;
        frame.extras_drawn = runs_;
        return used_;
    }

private:
    using V = std::array<float, 3>;

    std::uint32_t here() const { return static_cast<std::uint32_t>(max_bones + base_ + used_); }

    // Room for whole matrices, or null.
    Mat4* take(std::size_t count) {
        if (count > out_.size() - used_) return nullptr;
        auto* const at = out_.data() + used_;
        used_ += count;
        return at;
    }

    void add(std::uint32_t order, const ExtraRun& run) { ordered_.emplace_back(order, run); }

    // Whether no plane of the camera leaves the whole box outside.
    static bool reaches(const Mat4& m, const V& low, const V& high) {
        for (int plane = 0; plane < 5; ++plane) {
            std::array<float, 4> p;
            for (int i = 0; i < 4; ++i) {
                const float w = m[4*i + 3];
                p[i] = plane == 4 ? w : w + (plane & 1 ? -1.f : 1.f) * m[4*i + plane / 2];
            }
            float most = p[3];
            for (int i = 0; i < 3; ++i) most += std::max(p[i] * low[i], p[i] * high[i]);
            if (most < 0.f) return false;
        }
        return true;
    }

    // The game lays a texture on the vertices of the terrain around the centre,
    // two units above them. Texture coordinates outside of [0, 1] stay empty.
    bool mark(const Mat4& camera, float x, float z, float radius, const V& colour) {
        const auto& land = scene_.ground;
        if (!(radius > 0.f && radius < 1e5f) || !(std::abs(x) < 1e6f) || !(std::abs(z) < 1e6f)) return false;
        const auto limits = [&](float centre, std::uint32_t cells) {
            return std::pair{std::max(static_cast<int>((centre - radius) / Ground::step), 0),
                             std::min(static_cast<int>((centre + radius) / Ground::step) + 1, static_cast<int>(cells))};
        };
        const auto [x0, x1] = limits(x, land.width);
        const auto [z0, z1] = limits(z, land.height);
        if (x0 >= x1 || z0 >= z1) return false;
        float low = land.vertex(x0, z0), high = low;
        for (int j = z0; j <= z1; ++j)
            for (int i = x0; i <= x1; ++i) {
                low = std::min(low, land.vertex(i, j));
                high = std::max(high, land.vertex(i, j));
            }
        if (!reaches(camera, {float(x0) * Ground::step, low, float(z0) * Ground::step},
                     {float(x1) * Ground::step, high + 2.f, float(z1) * Ground::step})) return false;
        const auto count = static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(z1 - z0);
        Mat4* at = cells_ + count <= max_mark_cells ? take(count) : nullptr;
        if (!at) {
            lose("mark:room");
            return false;
        }
        cells_ += count;
        for (int j = z0; j < z1; ++j)
            for (int i = x0; i < x1; ++i)
                *at++ = {float(i) * Ground::step, float(j) * Ground::step, Ground::step, .5f / radius,
                         land.vertex(i, j), land.vertex(i + 1, j), land.vertex(i, j + 1), land.vertex(i + 1, j + 1),
                         x, z, 0.f, 0.f, colour[0], colour[1], colour[2], 1.f};
        return true;
    }

    void ground(const Extras& extras, const mission::LocalLights& lights, const Mat4& camera) {
        const bool lit = lights.valid && lights.count && lights.count <= lights.list.size();
        const auto rings_of = [&](std::uint32_t target) {
            return static_cast<std::uint32_t>(std::ranges::count(extras.rings(), target, &GroundRing::target));
        };
        if (scene_.ground.heights.empty()) {
            if (lit || !extras.rings().empty())
                lose("mark:terrain", static_cast<std::uint32_t>(extras.rings().size()) + lit);
            return;
        }
        ExtraRun run{.blend = *extra_blend({0, 6, 1})};
        run.push.shape = ExtraShape::mark;
        const auto group = [&](const std::optional<std::uint32_t>& texture, const char* name, std::uint32_t wanted,
                               auto&& each) {
            if (!wanted) return;
            if (!texture) {
                lose(std::string("mark:texture:") + name, wanted);
                return;
            }
            run.push.base = here();
            run.texture = *texture;
            const auto start = used_;
            each();
            run.count = static_cast<std::uint32_t>(used_ - start);
            if (run.count) marks_.push_back(run);
        };
        // A lamp lights the ground with a patch of its own, where its sphere cuts it.
        group(glow_, "GLOW256", lit, [&] {
            for (const auto& light : std::span(lights.list).first(lights.count)) {
                const auto [x, y, z, radius] = light.position;
                if (!(std::abs(x) < 1e6f && std::abs(z) < 1e6f)) continue;
                const float height = y - scene_.ground.at(x, z);
                if (!(height > 0.f && height < radius)) continue;
                V colour;
                for (std::size_t i = 0; i < 3; ++i)
                    colour[i] = std::clamp(light.color[i] * (1.f - height / radius), 0.f, 1.f);
                counts_.light_marks += mark(camera, x, z, std::sqrt(radius * radius - height * height), colour);
            }
        });
        for (const std::uint32_t target : {1u, 0u})
            group(rings_[target], target ? "GUARDIANTARGET" : "GUARDIAN", rings_of(target), [&] {
                for (const auto& ring : extras.rings())
                    if (ring.target == target)
                        counts_.rings += mark(camera, ring.x, ring.z, ring.radius, {1.f, 1.f, 1.f});
            });
    }

    // The texture of a name kept by the game, if it has the wanted dimension.
    std::optional<std::uint32_t> named(const char* element, const mission::Name& name,
                                       std::optional<bool> volume = std::nullopt) {
        const auto found = particle_texture(scene_, mission::name_of(name));
        if (found && (!volume || scene_.profile.particles.textures[*found].volume == *volume)) return found;
        lose(std::string(element) + (found ? ":dimension:" : ":texture:") + std::string(mission::name_of(name)));
        return std::nullopt;
    }

    std::optional<std::uint8_t> blend(const char* element, const mission::Name& name, const mission::StripBlend& value) {
        const auto found = extra_blend(value);
        if (!found) lose(std::string(element) + ":blend:" + std::string(mission::name_of(name)) + ':' +
                         std::to_string(value.op) + '/' + std::to_string(value.source) + '/' +
                         std::to_string(value.target));
        return found;
    }

    void lose(std::string cause, std::uint32_t count = 1) {
        counts_.dropped += count;
        // The names come from the game's own memory, and this goes to a CSV.
        for (auto& c : cause)
            if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && c != '/' &&
                c != ':' && c != '.' && c != '-') c = '_';
        auto at = std::ranges::find(causes_, cause);
        if (at == causes_.end()) {
            if (causes_.size() == max_causes) at = causes_.end() - 1;  // The last one also stands for the rest.
            else {
                std::fprintf(stderr, "N3 element of the campaign not drawn: %s\n", cause.c_str());
                at = causes_.insert(causes_.end(), std::move(cause));
            }
        }
        counts_.causes |= std::uint64_t{1} << (at - causes_.begin());
    }

    void ribbons(const Extras& extras) {
        const auto sections = extras.sections();
        if (extras.ribbons().empty()) return;
        const auto base = here();
        auto* const at = take((sections.size() + 1) / 2);
        if (!at) {
            lose("ribbon:room", static_cast<std::uint32_t>(extras.ribbons().size()));
            return;
        }
        std::memcpy(at, sections.data(), sections.size_bytes());
        for (const auto& strip : extras.ribbons()) {
            const char* const element = strip.blade ? "blade" : "ribbon";
            const auto texture = named(element, strip.texture, strip.animated);
            const auto mixed = texture ? blend(element, strip.texture, strip.blend) : std::nullopt;
            if (!mixed) continue;
            if (strip.blade) {
                ExtraRun run{.first = 3 * strip.first, .count = 3 * (strip.count - 1), .texture = *texture,
                             .blend = *mixed};
                run.push = {ExtraShape::blade, base, {}, {{{0.f, 0.f, 0.f, strip.alpha}}}};
                add(strip.order, run);
                ++counts_.blades;
                // 82208998 refracts the background with every blade before the first element.
                // The effect keeps the opacity of the last blade drawn, here that of its own.
                if (const auto normals = named("blade:normals", strip.normals, false)) {
                    run.texture = *normals;
                    run.blend = *extra_blend({0, 6, 7});
                    run.push.shape = ExtraShape::ripple;
                    run.push.values[0] = {strip.ripple[0], strip.ripple[1], 0.f, strip.alpha};
                    runs_.push_back(run);
                }
                continue;
            }
            ExtraRun run{.first = strip.first, .count = strip.count - 1, .texture = *texture, .blend = *mixed};
            run.push = {ExtraShape::ribbon, base, {}, {{{strip.width, strip.life, strip.rate, strip.alpha},
                                                       {strip.depth, strip.animated ? 1.f : 0.f}}}};
            add(strip.order, run);
            ++counts_.ribbons;
        }
    }

    void sprites(const Extras& extras) {
        const auto points = extras.sprites();
        if (extras.sprite_runs().empty()) return;
        const auto base = here();
        auto* const at = take((points.size() + 3) / 4);
        if (!at) {
            lose("sprite:room", static_cast<std::uint32_t>(extras.sprite_runs().size()));
            return;
        }
        for (std::size_t i = 0; i < points.size(); ++i)
            std::ranges::copy(points[i], at[i / 4].begin() + 4 * (i % 4));
        for (const auto& group : extras.sprite_runs()) {
            const auto texture = named("sprite", group.texture);
            const auto mixed = texture ? blend("sprite", group.texture, group.blend) : std::nullopt;
            if (!mixed) continue;
            ExtraRun run{.first = group.first, .count = group.count, .texture = *texture, .blend = *mixed};
            run.push = {ExtraShape::sprite, base, {}, {{{group.radius, group.alpha}}}};
            add(group.order, run);
            counts_.sprites += group.count;
        }
    }

    // Both blends of the shafts are one over premultiplied colours, so that the
    // whole list is a single draw in its own order.
    void shafts(const Extras& extras, const Vec4& eye) {
        const auto trees = extras.shafts();
        const auto rays = extras.rays();
        if (trees.empty() && rays.empty()) return;
        const auto base = here();
        const auto start = used_;
        std::uint32_t count = 0;
        Mat4* at = nullptr;
        const auto put = [&](const V& from, const V& along, float width, std::uint32_t texture, bool additive) {
            if (texture >= shafts_.size() || !shafts_[texture]) {
                lose("shaft:texture:" + std::to_string(texture));
                return;
            }
            if (!(count % 2) && !(at = take(1))) {
                lose("shaft:room");
                return;
            }
            const std::array<float, 8> record{from[0], from[1], from[2], width, along[0], along[1], along[2],
                                              float(texture + (additive ? 4 : 0))};
            std::ranges::copy(record, at->begin() + 8 * (count++ % 2));
        };
        for (const auto& shaft : trees) {
            V along;
            for (std::size_t i = 0; i < 3; ++i) along[i] = shaft.direction[i] * shaft.length;
            put(shaft.position, along, shaft.width, shaft.texture, !(std::fmod(shaft.position[0], 1.f) > .5f));
        }
        for (std::size_t n = 0; n < rays.size(); ++n) {
            V from, along;
            for (std::size_t i = 0; i < 3; ++i) {
                from[i] = eye[i] + rays[n].from[i];
                along[i] = rays[n].to[i] - rays[n].from[i];
            }
            put(from, along, rays[n].width, n % 2 ? 3 : 2, true);
        }
        if (used_ == start) return;
        ExtraRun run{.count = count, .blend = *extra_blend({0, 1, 7})};
        run.push.shape = ExtraShape::shaft;
        run.push.base = base;
        add(extras.shaft_order(), run);
        counts_.shafts = count;
    }

    void stones(const Extras& extras) {
        for (const auto& field : extras.stones()) {
            if (!stones_) {
                lose("stones:texture");
                continue;
            }
            for (std::uint32_t i = 0; i < field.layers.size(); ++i) {
                const auto& layer = field.layers[i];
                if (!layer.count) continue;
                ExtraRun run{.count = layer.count * layer.count, .texture = *stones_,
                             .blend = *extra_blend({0, 6, 7}), .solid = true};
                // The base only seeds the scatter, which has to stay the same in every image.
                run.push = {ExtraShape::stones, 2u * field.slot + i, {}, {{
                    {field.centre[0], field.centre[1], field.centre[2], float(layer.count)},
                    {field.inhale[0], field.inhale[1], field.inhale[2], field.state == 3 ? field.pull : 0.f},
                    {layer.jitter[0], layer.jitter[1], layer.size[0], layer.size[1]},
                    {layer.extent, layer.lift}}}};
                add(extra_order(field.priority, field.slot), run);
                counts_.stones += run.count;
            }
        }
    }

    // The points are an object of the scene and not of the effect manager, so they have no order here.
    void clouds(const Extras& extras, std::span<const SparkRun> placed, Frame& frame) {
        const auto seen = static_cast<std::uint32_t>(
            std::ranges::count_if(extras.sparks(), [](const auto& cloud) { return cloud.fade > 0.f; }));
        if (seen > placed.size())
            lose(scene_.spark_points[1] ? "spark:room" : "spark:model", seen - static_cast<std::uint32_t>(placed.size()));
        if (placed.empty()) return;
        if (!cloud_ || !scene_.profile.particles.textures[*cloud_].volume) {
            lose(std::string(cloud_ ? "spark:dimension:" : "spark:texture:") + std::string(spark_texture));
            return;
        }
        frame.sparks_drawn = placed;
        counts_.sparks = static_cast<std::uint32_t>(placed.size());
    }

    // The points, four per matrix. Each quad is a cell, and the shader makes its normals.
    void liquids(const Extras& extras, const Mat4& camera) {
        for (const auto& sheet : extras.liquids()) {
            // 8221C088 fades each kind in its last draws.
            const float left = sheet.life - sheet.elapsed;
            const float alpha = sheet.flat ? (left < 20.f ? left * .05f : 1.f) : left < 50.f ? left * .02f : 1.f;
            const auto points = extras.liquid_points().subspan(sheet.first, std::size_t{sheet.side} * sheet.side);
            V low = points.front(), high = low;
            for (const auto& p : points)
                for (std::size_t i = 0; i < 3; ++i) {
                    low[i] = std::min(low[i], p[i]);
                    high[i] = std::max(high[i], p[i]);
                }
            if (!(alpha > 0.f) || !reaches(camera, low, high)) continue;
            const char* const name = sheet.flat ? "DIFFUSE4WATER" : "SWIZZLE_VOL";
            const auto texture = liquids_[sheet.flat];
            if (!texture || scene_.profile.particles.textures[*texture].volume == sheet.flat) {
                lose(std::string(texture ? "liquid:dimension:" : "liquid:texture:") + name);
                continue;
            }
            const auto base = here();
            auto* const at = take((points.size() + 3) / 4);
            if (!at) {
                lose("liquid:room");
                continue;
            }
            for (std::size_t i = 0; i < points.size(); ++i)
                std::ranges::copy(points[i], at[i / 4].begin() + 4 * (i % 4));
            ExtraRun run{.count = (sheet.side - 1) * (sheet.side - 1), .texture = *texture,
                         .blend = *extra_blend({0, 6, 7})};
            run.push = {sheet.flat ? ExtraShape::water : ExtraShape::liquid, base, {},
                        {{{float(sheet.side), alpha}}}};
            add(extra_order(sheet.priority, sheet.slot), run);
            ++counts_.liquids;
        }
    }

    // A header and two pieces per matrix. Zero without a flare.
    std::uint32_t flare(const FlareView& view) {
        if (!view.on) return 0;
        if (!flare_) {
            lose("flare:texture");
            return 0;
        }
        const auto base = here();
        auto* const at = take(1 + (FlareView::kPieces + 1) / 2);
        if (!at) {
            lose("flare:room");
            return 0;
        }
        std::fill_n(at, 1 + (FlareView::kPieces + 1) / 2, Mat4{});
        at[0] = {view.sun[0], view.sun[1], view.aspect, view.ratio, view.glare, view.streak.back().size,
                 float(view.pieces), 0.f, flare_disc_colour[0], flare_disc_colour[1], flare_disc_colour[2],
                 flare_disc_size};
        for (std::uint32_t i = 0; i < view.pieces; ++i) {
            const auto& piece = view.piece[i];
            const std::array<float, 8> record{piece.centre[0], piece.centre[1], piece.size, float(piece.texture + 1),
                                              piece.colour[0], piece.colour[1], piece.colour[2], 1.f};
            std::ranges::copy(record, at[1 + i / 2].begin() + 8 * (i % 2));
        }
        counts_.flare = 1;
        return base;
    }

    const Scene& scene_;
    std::optional<std::uint32_t> glow_, stones_, cloud_;
    std::array<std::optional<std::uint32_t>, 2> liquids_{};  // By Liquid::flat.
    std::array<std::optional<std::uint32_t>, 2> rings_{};
    std::array<bool, shaft_textures.size()> shafts_{};
    bool flare_{};
    std::vector<std::string> causes_;
    ExtraCounts counts_{};
    std::span<Mat4> out_{};
    std::size_t base_{}, used_{}, cells_{};
    std::vector<ExtraRun> marks_, runs_;
    std::vector<std::pair<std::uint32_t, ExtraRun>> ordered_;
};

static_assert(sizeof(RibbonSection) * 2 == sizeof(Mat4) && max_ribbon_sections == Extras::kSections);

}  // namespace n3::vk_scene
