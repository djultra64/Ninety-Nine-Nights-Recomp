#pragma once

// Actors of an engine cutscene. The game animates them as ordinary graphic
// objects, so their finished roots and palettes are copied like those of the
// army, with the joints put by name in the order of the prepared model.
//
// Every model is a part of its own. A doubtful one repeats its last pose for a
// few banks and is then left out, without affecting the rest of the scene.
#include "mission_cloth.h"
#include "mission_player.h"
#include "mission_stream.h"
#include "mission_unit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>

namespace n3::mission {

// Written by the hooks of the two functions that define a shot: 8222CB10 starts
// a cutscene, and 82281A18 finds the camera event of a new frame. Both run in U
// before ready. A paused step calls neither, so it repeats the shot.
struct CinemaTake {
    std::atomic<std::uint32_t> activation{}, cut{UINT32_MAX};

    void start() noexcept {
        activation.fetch_add(1, std::memory_order_relaxed);
        cut.store(UINT32_MAX, std::memory_order_relaxed);
    }
};
inline CinemaTake cinema_take;

namespace detail {

inline constexpr std::uint32_t kMaxCinemaActors = 64;  // PFKED lists 23.
inline constexpr std::uint32_t kMaxLiveJoints = 256;

struct CinemaClock {
    std::uint32_t sequence{}, scene{}, frame{};
    bool active{};
    bool operator==(const CinemaClock&) const = default;
};

template<class Memory>
bool ReadCinemaClock(const Memory& read, std::uint32_t engine, CinemaClock& out) {
    return read.Word(screen_detail::kSequence, out.sequence) && out.sequence &&
           ReadByte(read, std::uint64_t{out.sequence} + 52, out.active) &&
           read.Word(std::uint64_t{out.sequence} + 112, out.frame) &&
           read.Word(std::uint64_t{engine} + 66404, out.scene);
}

// The actors are the values of a guest std::map at +312. Its order is of no use
// here, so the tree is walked from the root. False if any node was lost.
template<class Memory>
bool ListCinemaActors(const Memory& read, std::uint32_t scene,
                      std::array<std::uint32_t, kMaxCinemaActors>& actors, std::uint32_t& count) {
    std::uint32_t head, size;
    std::array<std::uint32_t, kMaxCinemaActors + 1> stack;
    count = 0;
    if (!read.Word(std::uint64_t{scene} + 316, head) || !head ||
        !read.Word(std::uint64_t{scene} + 320, size) || !read.Word(std::uint64_t{head} + 4, stack[0])) return false;
    bool whole = true;
    for (std::uint32_t depth = 1; depth;) {
        const std::uint64_t node = stack[--depth];
        std::uint32_t left, right, actor;
        bool nil;
        if (!node || !ReadByte(read, node + 45, nil)) {
            whole = false;
            continue;
        }
        if (nil) continue;
        if (count == actors.size()) return false;  // Also the way out of a cycle.
        if (!read.Word(node, left) || !read.Word(node + 8, right) || !read.Word(node + 40, actor) || !actor) {
            whole = false;
            continue;
        }
        actors[count++] = actor;
        stack[depth++] = right;
        stack[depth++] = left;
    }
    return whole && count == size;
}

// Live index of every joint of a model, or null if one is missing. The names of
// a rig never change during a scene, so each pair is resolved only once.
template<class NameAt>
const std::uint8_t* JointOrder(const SceneModel& model, std::uint32_t activation, std::uint32_t rig,
                               std::uint32_t live, NameAt name_at) {
    struct Order {
        const SceneModel* model{};
        std::uint32_t activation{}, rig{}, live{};
        std::array<std::uint8_t, kMaxSceneJoints> from{};
    };
    static_assert(kMaxLiveJoints <= 256);
    thread_local std::array<Order, kMaxCinemaParts> orders;
    thread_local std::size_t next;
    for (const auto& o : orders)
        if (o.rig == rig && o.model == &model && o.activation == activation && o.live == live) return o.from.data();

    auto& order = orders[next];
    order = {};
    std::array<bool, kMaxSceneJoints> found{};
    std::size_t missing = model.joints.size();
    if (missing > found.size()) return nullptr;
    for (std::uint32_t i = 0; i < live && missing; ++i) {
        Name name{};
        if (!name_at(i, name)) continue;
        const auto at = static_cast<std::size_t>(std::ranges::find(model.joints, name) - model.joints.begin());
        if (at == model.joints.size() || found[at]) continue;
        found[at] = true;
        order.from[at] = static_cast<std::uint8_t>(i);
        --missing;
    }
    if (missing) return nullptr;
    order.model = &model;
    order.activation = activation;
    order.rig = rig;
    order.live = live;
    next = (next + 1) % orders.size();
    return order.from.data();
}

template<class Memory>
struct CinemaCopy {
    const Memory& read;
    const UnitStep& step;
    const Profile& profile;
    const World* last;  // Null unless it shows this same activation.
    World& world;
    Observed& obs;
    ObjectSet done{};  // Objects already decided, drawn or not.

    bool Fits(std::uint32_t joints) const {
        return world.cinema.count < kMaxCinemaParts && joints <= kMaxPalette - world.matrices;
    }

    std::uint32_t Append(CinemaPart part) {
        part.first = world.matrices;
        world.matrices += part.joints;
        world.cinema.parts[world.cinema.count] = part;
        return world.cinema.count++;
    }

    void Omit(bool actor) {
        ++obs.cinema_omitted;
        obs.cinema_actors += actor;
    }

    std::uint32_t Hold(std::uint32_t id) {
        if (!last) return kNone;
        const auto old = std::span(last->cinema.parts).first(last->cinema.count);
        const auto it = std::ranges::find(old, id, &CinemaPart::object);
        if (it == old.end() || it->held >= kMaxHeld || !Fits(it->joints)) return kNone;
        auto part = *it;
        part.held = NextHeld(it->held);
        if (it->parent != kNone) {
            const auto now = std::span(world.cinema.parts).first(world.cinema.count);
            const auto parent = std::ranges::find(now, old[it->parent].object, &CinemaPart::object);
            part.parent = parent == now.end() ? kNone : static_cast<std::uint32_t>(parent - now.begin());
        }
        std::copy_n(last->palettes.begin() + it->first, it->joints, world.palettes.begin() + world.matrices);
        ++obs.cinema_held;
        return Append(part);
    }

    std::uint32_t HoldOrOmit(std::uint32_t id, bool actor) {
        const auto held = Hold(id);
        if (held == kNone) Omit(actor);
        return held;
    }

    // Outside of the camera lists there is no palette, and the roots of the
    // children are meaningless. Only a list that could not be read is doubtful.
    std::uint32_t Unposed(std::uint32_t id) {
        const auto held = step.partial ? Hold(id) : kNone;
        if (held == kNone) {
            ++obs.cinema_unposed;
            Omit(false);  // The game does not draw it either.
        }
        return held;
    }

    template<class NameAt>
    Status Copy(const SceneModel& model, std::uint32_t rig, std::uint32_t live, std::uint32_t object,
                NameAt name_at) {
        if (!live || live > kMaxLiveJoints) return Status::bad_skeleton;
        const auto* from = JointOrder(model, world.cinema.activation, rig, live, name_at);
        if (!from) return Status::bad_skeleton;
        thread_local std::array<Matrix, kMaxLiveJoints> pose;
        std::uint32_t source;
        bool finite;
        if (!read.Word(std::uint64_t{object} + 376 + 4 * step.step.bank, source)) return Status::unreadable;
        if (!source) return Status::no_pose;
        if (!ReadMatrices(read, source, pose.data(), live, finite)) return Status::unreadable;
        for (std::size_t i = 0; i < model.joints.size(); ++i) {  // An unused joint may be anything.
            const auto& joint = pose[from[i]];
            if (!bounded(joint)) return Status::not_finite;
            world.palettes[world.matrices + i] = joint;
        }
        return Status::ok;
    }

    Status CopyBody(const SceneModel& model, std::uint32_t object) {
        std::uint32_t rig, live, nodes;
        if (!read.Word(std::uint64_t{object} + 220, rig)) return Status::unreadable;
        if (!rig || !read.Word(std::uint64_t{rig} + 12, live) ||
            !read.Word(std::uint64_t{rig} + 20, nodes) || !nodes) return Status::bad_skeleton;
        return Copy(model, rig, live, object, [&](std::uint32_t i, Name& name) {
            std::uint32_t node;
            return read.Word(std::uint64_t{nodes} + 4 * i, node) && node && ReadAssetName(read, node + 21, name);
        });
    }

    // The physics writes these in the order of the string table of the BM, and
    // stamps the serial of the banks that it has finished.
    Status CopyCloth(const SceneModel& model, std::uint32_t object) {
        const std::uint64_t at = object;
        std::uint32_t table, serial, mesh;
        std::array<std::uint32_t, 2> names, joints;
        if (!read.Word(at, table) || !read.Word(at + 1384, serial) || !read.Word(at + 144, mesh) || !mesh ||
            !ReadWords(read, std::uint64_t{mesh} + 152, names) || !ReadWords(read, at + 964, joints))
            return Status::unreadable;
        if (serial != step.step.serial) return Status::stale_serial;
        const auto live = (names[1] - names[0]) / 28;
        if (table != 0x82051200 || !names[0] || names[1] < names[0] || (names[1] - names[0]) % 28 ||
            !joints[0] || joints[1] < joints[0] || joints[1] - joints[0] != 4 * live) return Status::bad_skeleton;
        return Copy(model, mesh, live, object, [&](std::uint32_t i, Name& name) {
            const auto record = names[0] + 28 * i;
            std::uint32_t reserved, text = record + 4;
            return read.Word(std::uint64_t{record} + 24, reserved) &&
                   (reserved < 16 || read.Word(text, text)) && ReadAssetName(read, text, name);
        });
    }

    std::uint32_t ReadPart(std::uint32_t id, std::uint32_t object, std::uint32_t type, std::uint32_t parent) {
        const std::uint64_t at = object;
        const bool cloth = type == kClothObject;
        std::uint32_t skin, mesh, entry, path;
        bool hidden = false;
        Name name{};
        if (!read.Word(at + 4, skin) || !read.Word(at + 144, mesh) ||
            (cloth && !ReadByte(read, at + 1417, hidden))) return HoldOrOmit(id, !cloth);
        if (hidden || !mesh || skin == UINT32_MAX) return kNone;  // The game draws nothing.
        if (skin >= 3000 || !read.Word(std::uint64_t{step.step.engine} + 51768 + 4 * skin, entry) || !entry ||
            !read.Word(entry, path) || !ReadAssetName(read, path, name)) return HoldOrOmit(id, !cloth);
        const auto* model = profile.scene_model(name_of(name));
        if (!model) {
            if (!obs.cinema_missing[0]) obs.cinema_missing = name;
            ++obs.cinema_unknown;
            Omit(!cloth);
            return kNone;
        }
        CinemaPart part{.model = static_cast<std::uint32_t>(model - profile.scene_models.data()), .object = id,
                        .joints = static_cast<std::uint32_t>(model->joints.size()), .parent = parent};
        if (!Fits(part.joints)) {
            Omit(!cloth);
            return kNone;
        }
        part.opacity = ReadOpacity(read, at);
        if (part.opacity == 0) return kNone;

        const auto palette = std::span(world.palettes).subspan(world.matrices, part.joints);
        auto status = Status::ok;
        switch (model->role) {
        case SceneRole::rigid:
            palette[0] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            break;
        case SceneRole::body:
            status = type == 1 ? CopyBody(*model, object) : Status::bad_skeleton;
            break;
        case SceneRole::cloth:
            status = cloth ? CopyCloth(*model, object) : Status::bad_skeleton;
            break;
        }
        bool finite;
        if (status == Status::ok && (!ReadMatrices(read, at + 16 + 64 * step.step.bank, &part.root, 1, finite) ||
                                     !finite)) status = Status::not_finite;
        if (status != Status::ok && model->role == SceneRole::cloth && parent != kNone) {
            // Without its physics the cloth follows the joint that holds it.
            const auto& wearer = world.cinema.parts[parent];
            if (model->anchor < wearer.joints) {
                std::ranges::fill(palette, world.palettes[wearer.first + model->anchor]);
                part.root = wearer.root;
                part.held = wearer.held;
                status = Status::ok;
            }
        }
        if (status == Status::ok) return Append(part);
        if (status != Status::bad_skeleton) return HoldOrOmit(id, !cloth);
        ++obs.cinema_joints;
        Omit(!cloth);
        return kNone;
    }

    // Weapons, hair and cloth. The parent alone draws them.
    void ReadChild(std::uint32_t id, std::uint32_t parent, bool posed) {
        if (id >= step.objects.count || done.Has(id)) return;
        done.Add(id);
        std::uint32_t object, type;
        bool enabled;
        if (!Resolve(read, step.objects, id, object) || !read.Word(std::uint64_t{object} + 12, type) ||
            !ReadByte(read, std::uint64_t{object} + 152, enabled)) {
            (void)HoldOrOmit(id, true);
        } else if (enabled && (type <= 1 || type == kClothObject)) {
            if (posed) (void)ReadPart(id, object, type, parent);
            else (void)Unposed(id);
        }
    }

    // False if part of the scene could not be enumerated.
    bool ReadActors(std::uint32_t scene) {
        std::array<std::uint32_t, kMaxCinemaActors> actors;
        std::uint32_t count;
        if (!step.ready) return false;
        bool whole = ListCinemaActors(read, scene, actors, count);

        struct Listed { std::uint32_t id, object, type; };
        std::array<Listed, kMaxCinemaActors> list;
        std::size_t size = 0;
        ObjectSet known{};
        for (const auto actor : std::span(actors).first(count)) {
            Listed a{};
            bool enabled;
            if (!read.Word(std::uint64_t{actor} + 2816, a.id)) {
                whole = false;
                continue;
            }
            if (a.id >> 28 || known.Has(a.id)) continue;  // The top bits are set without an object.
            known.Add(a.id);
            if (!step.published.Has(a.id)) {  // Hidden, unless a parent draws it.
                list[size++] = {a.id, 0, kNone};
                continue;
            }
            if (!Resolve(read, step.objects, a.id, a.object) || !read.Word(std::uint64_t{a.object} + 12, a.type) ||
                !ReadByte(read, std::uint64_t{a.object} + 152, enabled)) {
                whole = false;
                continue;
            }
            if (!enabled || a.type > 1) a.object = 0;
            list[size++] = a;
        }

        for (const auto& a : std::span(list).first(size)) {
            if (a.type != 1 || !a.object || done.Has(a.id)) continue;
            done.Add(a.id);
            const bool posed = step.posed.Has(a.id) && !IsDistantSprite(read, step.step, a.object);
            const auto body = posed ? ReadPart(a.id, a.object, a.type, kNone) : Unposed(a.id);
            PlayerAttachmentGraph graph;
            if (ReadPlayerAttachmentGraph(read, a.object, graph) != Status::ok) {
                whole = false;
                continue;
            }
            for (const auto child : std::span(graph.children).first(graph.count)) ReadChild(child, body, posed);
        }

        // Objects of their own. A link clears +155 when the draw thread applies
        // it (8229D598). Until then the weapon still lies at its authored place.
        ObjectSet linking{};
        std::array<std::uint32_t, 2> queue;
        if (ReadWords(read, ClothGraphQueue(step.step), queue) && queue[0] && queue[1] >= queue[0] &&
            (queue[1] - queue[0]) % 20 == 0 && (queue[1] - queue[0]) / 4 <= kVectorWords)
            (void)VisitPlayerCommands(read, queue[0], queue[1], [&](const auto& command) {
                if (std::byteswap(command[0]) == 16) linking.Add(std::byteswap(command[3]));
                return Status::ok;
            });
        for (const auto& a : std::span(list).first(size)) {
            if (done.Has(a.id)) continue;
            bool alone;
            if (!a.object) {
                done.Add(a.id);
            } else if (!ReadByte(read, std::uint64_t{a.object} + 155, alone)) {
                whole = false;
            } else if (alone) {
                done.Add(a.id);
                if (!linking.Has(a.id)) (void)ReadPart(a.id, a.object, a.type, kNone);
            } else if (whole) {
                (void)Unposed(a.id);  // Its parent is not in the scene.
            }
        }
        return whole;
    }
};

// Fills World::cinema, and appends its palettes after those of the army. If the
// scene changes during the copy, both counts go back to where they started.
// `last` is Stream::last(), of this same map.
template<class Memory>
void ReadCinema(const Memory& read, const UnitStep& step, const Profile& profile, const World* last,
                World& world, Observed& obs) {
    auto& cinema = world.cinema;
    cinema.first = world.matrices;
    CinemaClock clock, after;
    if (!ReadCinemaClock(read, step.step.engine, clock) || !clock.active || !clock.scene) return;
    cinema.activation = cinema_take.activation.load(std::memory_order_relaxed);
    cinema.frame = static_cast<std::int32_t>(clock.frame);
    if (last && last->cinema.activation != cinema.activation) last = nullptr;

    CinemaCopy<Memory> copy{read, step, profile, last, world, obs};
    if (!copy.ReadActors(clock.scene)) {
        if (last) for (const auto& part : std::span(last->cinema.parts).first(last->cinema.count))
            if (!copy.done.Has(part.object))
                (void)copy.HoldOrOmit(part.object, profile.scene_models[part.model].role != SceneRole::cloth);
        if (!obs.cinema_held && !obs.cinema_actors) ++obs.cinema_actors;  // At least the one that was lost.
    }
    Step end{};
    if (!ReadCinemaClock(read, step.step.engine, after) || after != clock ||
        ReadStep(read, end) != Status::ok || end != step.step) {
        world.matrices = cinema.first;
        cinema.count = 0;
    }
    obs.cinema_parts = cinema.count;
}

}  // namespace detail
}  // namespace n3::mission
