#include "motion.h"

#include "fps60/mission_stream.h"
#include "fps60/pose.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace n3::vk_scene {
namespace {
using namespace n3::mission;
using fps60::Multiply;

bool identity_within_tolerance(const Mat4& m) {
    for (int i = 0; i != 16; ++i)
        if (!(std::abs(m[i] - (i%5 == 0)) <= .002f)) return false;
    return true;
}

Mat4 inverse_rigid(const Mat4& m) {
    Mat4 result{};
    for (int i = 0; i != 3; ++i) {
        for (int j = 0; j != 3; ++j) {
            result[4*i+j] = m[4*j+i];
            result[12+i] -= m[4*i+j] * m[12+j];
        }
    }
    result[15] = 1;
    return result;
}

bool all_bounded(std::span<const Mat4> list) {
    return std::ranges::all_of(list, [](const Mat4& m) { return bounded(m); });
}

Mat4 inverse_affine(const Mat4& m) {
    if (!bounded(m)) throw std::runtime_error("Invalid socket transform");
    const double a = m[0], b = m[1], c = m[2];
    const double d = m[4], e = m[5], f = m[6];
    const double g = m[8], h = m[9], i = m[10];
    const double adjugate[] = {
        e*i-f*h, c*h-b*i, b*f-c*e,
        f*g-d*i, a*i-c*g, c*d-a*f,
        d*h-e*g, b*g-a*h, a*e-b*d,
    };
    const double det = a*adjugate[0] + b*adjugate[3] + c*adjugate[6];
    const double volume = std::hypot(a, b, c) * std::hypot(d, e, f) * std::hypot(g, h, i);
    if (!(std::abs(det) > volume * 1e-8)) throw std::runtime_error("Singular socket transform");

    Mat4 inverse{};
    for (int col = 0; col != 3; ++col) {
        double translation = 0;
        for (int row = 0; row != 3; ++row) {
            const double value = adjugate[3*row+col] / det;
            if (std::abs(value) > std::numeric_limits<float>::max())
                throw std::runtime_error("Unrepresentable socket inverse");
            inverse[4*row+col] = static_cast<float>(value);
            translation -= m[12+row] * value;
        }
        if (std::abs(translation) > std::numeric_limits<float>::max())
            throw std::runtime_error("Unrepresentable socket offset");
        inverse[12+col] = static_cast<float>(translation);
    }
    inverse[15] = 1;
    if (!identity_within_tolerance(Multiply(m, inverse)) ||
        !identity_within_tolerance(Multiply(inverse, m)))
        throw std::runtime_error("Unstable socket inverse");
    return inverse;
}

bool valid_view(const Record& record) {
    const auto& s = record.sample;
    return record.status == Status::ok && s.identity && !(s.flags & ~7u) && bounded(s.root) &&
           (!(s.flags & kCameraValid) || bounded_camera(s));
}

bool valid_sample(const Record& record) {
    const auto& s = record.sample;
    return valid_view(record) && all_bounded(s.body) &&
           (!(s.flags & kHairValid) || (bounded(s.hair_root) && all_bounded(s.hair))) &&
           (!(s.flags & kMantleValid) || (bounded(s.mantle_root) && all_bounded(s.mantle)));
}

PlayerView player_view(const Sample& s) {
    return {s.serial, s.identity, s.flags, s.fov, s.near_z, s.far_z, s.aspect, s.mode, s.camera, s.root};
}

bool nearby(const Mat4& x, const Mat4& y) {
    return std::hypot(x[12]-y[12], x[13]-y[13], x[14]-y[14]) < 500.f;
}

bool continuous(const Mat4& x, const Mat4& y) {
    return fps60::InterpolateJoint({{}, x}, {{}, y}, {0, 1, 2}).has_value();
}

// The row Gram matrix is invariant under a rigid rotation. A change of
// scale, shear or handedness takes effect at the new simulation step.
bool same_weapon_shape(const Mat4& a, const Mat4& b) {
    for (int row = 0; row < 3; ++row) {
        for (int other = 0; other <= row; ++other) {
            double x = 0, y = 0;
            for (int k = 0; k < 3; ++k) {
                x += double(a[4*row+k]) * a[4*other+k];
                y += double(b[4*row+k]) * b[4*other+k];
            }
            if (std::abs(x-y) > 1e-5 * std::max({1., std::abs(x), std::abs(y)})) return false;
        }
    }
    return true;
}

constexpr std::uint32_t bit(std::size_t i) { return std::uint32_t{1} << i; }

bool adjacent_step(const Record& a, const Record& b) {
    return b.time_ns > a.time_ns && b.time_ns - a.time_ns <= 100'000'000 &&
           a.sample.serial + 1u == b.sample.serial && a.sample.identity == b.sample.identity &&
           a.sample.flags == b.sample.flags;
}

bool adjacent_camera(const Sample& from, const Sample& to) {
    // For two orthonormal camera poses, trace(Ra^T Rb) = 1 + 2*cos(angle).
    double trace = 0;
    for (int row = 0; row < 3; ++row)
        for (int k = 0; k < 3; ++k) trace += from.camera[4*row+k] * to.camera[4*row+k];
    return nearby(from.camera, to.camera) && continuous(from.camera, to.camera) &&
           trace >= 1. + 2.*std::cos(std::numbers::pi / 6.) &&
           std::abs(from.fov - to.fov) <= std::numbers::pi / 18. &&
           std::abs(from.aspect - to.aspect) <= 1e-6f * to.aspect;
}

bool adjacent_view(const Record& a, const Record& b) {
    if (!adjacent_step(a, b)) return false;
    const auto& from = a.sample;
    const auto& to = b.sample;
    return nearby(from.root, to.root) && continuous(from.root, to.root) &&
           (!(from.flags & kCameraValid) || adjacent_camera(from, to));
}

bool adjacent(const Record& a, const Record& b, const Mat4& grip) {
    return adjacent_view(a, b) &&
           continuous(Multiply(grip, a.sample.body[65]), Multiply(grip, b.sample.body[65])) &&
           (!(a.sample.flags & kHairValid) || continuous(a.sample.hair_root, b.sample.hair_root)) &&
           (!(a.sample.flags & kMantleValid) || continuous(a.sample.mantle_root, b.sample.mantle_root));
}

// Matching actor lifetime, consecutive step and the same bone slot have
// already been established for both endpoints. No screen-space history.
// Without a turn, or across a reflection, the first endpoint is drawn as is.
Mat4 blend(const Mat4& a, const Mat4& b, const fps60::Turn& turn) {
    return fps60::InterpolateJoint({{}, a}, {{}, b}, turn).value_or(a);
}

Mat4 skin_delta(const Mat4& a, const Mat4& b, float f) {
    Mat4 out;
    for (int i = 0; i != 16; ++i) out[i] = std::lerp(a[i], b[i], f);
    return out;
}

Mat4 relative(Mat4 root, const Vec4& origin) {
    for (int i = 0; i < 3; ++i) root[12+i] -= origin[i];
    return root;
}
}  // namespace

Mat4 socket_bind(const Rig& rig, std::size_t slot) {
    // The file stores row-vector transforms: P = inverse_bind * joint.
    // The socket's joint frame resolves bind = joint * inverse(P).
    const auto& delta = rig.poses.at(rig.sockets.at(slot));
    // Keep the original bind for deltas accepted by the rigid check in V4.
    const auto rigid = inverse_rigid(delta);
    const auto inverse = identity_within_tolerance(Multiply(delta, rigid)) ? rigid : inverse_affine(delta);
    return Multiply(rig.poses.at(rig.joints + slot), inverse);
}

Motion::Motion(const Scene& scene) {
    const auto& rig = scene.rigs.front();
    const auto& spec = scene.profile.player;
    if (!spec.type || spec.type == 1002) {
        const auto& delta = rig.poses.at(rig.sockets.at(0));
        const auto inverse = inverse_rigid(delta);
        if (!identity_within_tolerance(Multiply(delta, inverse)))
            throw std::runtime_error("Invalid grip transform");
        grip_bind = Multiply(rig.poses.at(rig.joints), inverse);
        return;
    }

    if (spec.type < 1001 || spec.type > 1007 || spec.sockets || !rig.sockets.empty() ||
        rig.base || rig.phases != 1 || !spec.joints || spec.joints != rig.joints ||
        rig.size > kPlayerMatrices || rig.size > scene.bone_count ||
        spec.weapons.size() > kMaxWeapons || spec.weapons.size() > rig.size ||
        spec.pieces.size() > kMaxPieces)
        throw std::runtime_error("Invalid live player rig");

    joints_ = spec.joints;
    pieces_ = spec.pieces.size();
    weapons_ = spec.weapons.size();
    weapon_first_ = rig.size - weapons_;
    std::size_t next = joints_;
    for (std::size_t i = 0; i < pieces_; ++i) {
        const auto& p = spec.pieces[i];
        if (p.first != next || p.first > weapon_first_ || !p.count ||
            p.count > weapon_first_ - p.first || p.parent >= joints_)
            throw std::runtime_error("Invalid live player piece layout");
        layout_[i] = {p.first, p.count, p.parent};
        next += p.count;
    }
    if (next != weapon_first_) throw std::runtime_error("Invalid live player weapon layout");
}

bool Motion::single(const Record& record) {
    if (joints_ || !valid_sample(record)) return false;
    records.assign(1, record);
    worlds_ = 0;
    duration = 0;
    return true;
}

bool Motion::pair(const Record& a, const Record& b) {
    if (joints_ || !valid_sample(a) || !valid_sample(b) || !adjacent(a, b, grip_bind)) return false;
    records.resize(2);
    records[0] = a;
    records[1] = b;
    worlds_ = 0;
    duration = .025;
    return true;
}

// The producer applies the same ranges. This barrier leaves out one element
// at a time, and never makes an accepted camera depend on the player.
void Motion::save(const World& world, std::size_t index) {
    auto& target = live_[index];
    const auto& s = world.hero.sample;
    const auto& p = world.parts;
    target.player = player_view(s);
    target.body = Body::absent;
    target.cinema = world.shot >> 63;  // See read_cinema_shot().
    target.worn = target.valid = target.visible = 0;
    if (world.player == Presence::absent || !bounded(s.root)) {
        target.player.root = {};
        return;
    }

    // A sprite has no palette of its own, only one kept from the same body.
    const bool palette = world.player == Presence::drawn || world.held.player;
    target.body = Body::rest;
    if (!joints_) {
        if (!palette || !all_bounded(s.body)) return;
        target.body = Body::posed;
        if ((s.flags & kHairValid) && bounded(s.hair_root) && all_bounded(s.hair)) target.valid |= kHairValid;
        if ((s.flags & kMantleValid) && bounded(s.mantle_root) && all_bounded(s.mantle))
            target.valid |= kMantleValid;
        // Do not keep a reference: Stream may recycle the bank of this sample.
        records.resize(2);
        records[index] = world.hero;
        return;
    }

    const auto matrices = std::span(p.matrices);
    for (std::size_t i = 0; i < weapons_; ++i) {
        // Graphics slot zero is valid. The visibility bit owns the entry.
        if (!(p.visible & bit(i)) || p.identities[i] == std::numeric_limits<std::uint32_t>::max() ||
            !bounded(p.weapons[i])) continue;
        target.visible |= bit(i);
        target.identities[i] = p.identities[i];
        target.matrices[weapon_first_+i] = p.weapons[i];
    }
    if (!palette || !all_bounded(matrices.first(joints_))) return;
    target.body = Body::posed;
    target.worn = p.worn;
    std::ranges::copy(matrices.first(joints_), target.matrices.begin());
    for (std::size_t i = 0; i < pieces_; ++i) {
        const auto piece = matrices.subspan(layout_[i].first, layout_[i].count);
        if (!(p.worn & p.valid & bit(i)) || !bounded(p.roots[i]) || !all_bounded(piece)) continue;
        target.valid |= bit(i);
        target.roots[i] = p.roots[i];
        std::ranges::copy(piece, target.matrices.begin() + layout_[i].first);
    }
}

bool Motion::single(const World& world) {
    const auto& s = world.hero.sample;
    if (!(s.flags & kCameraValid) || !bounded_camera(s)) return false;
    save(world, 0);
    worlds_ = 1;
    blend_body_ = false;
    blend_pieces_ = blend_weapons_ = 0;
    duration = 0;
    return true;
}

// Stream has already matched the visit, camera object, serial and time of two
// banks in its history. The camera alone decides whether the world continues.
// The player may appear, leave or jump between them, and then only the player
// is drawn without interpolation.
bool Motion::pair(const World& a, const World& b) {
    const auto& from = a.hero.sample;
    const auto& to = b.hero.sample;
    if (a.shot != b.shot || !(from.flags & to.flags & kCameraValid) ||
        !bounded_camera(from) || !bounded_camera(to) || !adjacent_camera(from, to)) return false;
    save(a, 0);
    save(b, 1);
    worlds_ = 2;
    duration = .025;

    const auto& x = live_[0];
    const auto& y = live_[1];
    blend_body_ = x.body != Body::absent && x.body == y.body && from.identity == to.identity &&
                  !a.held.player && !b.held.player &&
                  nearby(x.player.root, y.player.root) && continuous(x.player.root, y.player.root);
    blend_pieces_ = blend_weapons_ = 0;
    if (!blend_body_ || a.held.equipment || b.held.equipment) return true;
    const auto joined = [](const Mat4& p, const Mat4& q) { return nearby(p, q) && continuous(p, q); };
    if (!joints_) {
        const auto both = x.valid & y.valid;
        if ((both & kHairValid) && joined(from.hair_root, to.hair_root)) blend_pieces_ |= kHairValid;
        if ((both & kMantleValid) && joined(from.mantle_root, to.mantle_root)) blend_pieces_ |= kMantleValid;
        return true;
    }
    for (std::size_t i = 0; i < pieces_; ++i)
        if ((x.valid & y.valid & bit(i)) && joined(x.roots[i], y.roots[i])) blend_pieces_ |= bit(i);
    for (std::size_t i = 0; i < weapons_; ++i) {
        const auto& p = x.matrices[weapon_first_+i];
        const auto& q = y.matrices[weapon_first_+i];
        if ((x.visible & y.visible & bit(i)) && x.identities[i] == y.identities[i] &&
            joined(p, q) && same_weapon_shape(p, q)) blend_weapons_ |= bit(i);
    }
    return true;
}

Motion Motion::load(const std::filesystem::path& path, const Scene& scene) {
    Motion clip(scene);
    if (clip.joints_) throw std::runtime_error("Private motion clips require the original player rig");
    const auto bytes = std::filesystem::file_size(path);
    if (!bytes || bytes % sizeof(Record) || bytes > kLimit * sizeof(Record))
        throw std::runtime_error("Invalid private motion clip length");
    std::vector<Record> input(bytes / sizeof(Record));
    if (!std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(input.data()), bytes))
        throw std::runtime_error("Cannot read private motion clip");

    // Take the longest uninterrupted series. Never bridge cuts or guess
    // matrices for a frame when the actor was not visible.
    std::size_t length = 0, best = 0, end = 0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i].magic != kMagic) throw std::runtime_error("Invalid mission sample magic");
        if (!valid_sample(input[i])) {
            length = 0;
            continue;
        }
        length = length && adjacent(input[i-1], input[i], clip.grip_bind) ? length+1 : 1;
        if (length > best) { best = length; end = i+1; }
    }
    if (best < 2) throw std::runtime_error("No contiguous player movement in this capture");
    clip.records.assign(input.begin() + (end-best), input.begin() + end);
    clip.skipped = input.size() - best;
    // The guest advances by 25 ms per mission step. Host arrival times include
    // scheduling noise and backpressure and are used only for gap detection.
    clip.duration = (best-1) * .025;
    return clip;
}

void Motion::append(const Record& record) {
    if (joints_ || record.magic != kMagic || !valid_sample(record) ||
        (!records.empty() && !adjacent(records.back(), record, grip_bind)))
        throw std::runtime_error("Missing or discontinuous live mission step");
    records.push_back(record);
    worlds_ = 0;
    duration = (records.size()-1) * .025;
}

#ifdef __linux__
Follow::Follow(const std::filesystem::path& path, const Scene& scene) : motion(scene), path_(path) {
    if (!path.is_absolute() || std::filesystem::exists(path))
        throw std::runtime_error("Live input must be a new absolute path");
    motion.records.reserve(kLimit);
}

Follow::~Follow() { if (fd_ >= 0) ::close(fd_); }

bool Follow::update() {
    if (fd_ < 0) {
        fd_ = ::open(path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd_ < 0 && errno == ENOENT) return false;
        struct stat info{};
        if (fd_ < 0 || ::fstat(fd_, &info) || !S_ISREG(info.st_mode))
            throw std::runtime_error("Cannot read live motion file");
    }
    while (motion.records.size() < kLimit) {
        Record record;
        const auto offset = static_cast<off_t>(motion.records.size() * sizeof(Record));
        const auto n = ::pread(fd_, &record, sizeof(record), offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::runtime_error("Error reading live motion file");
        // The producer might be part-way through a record. Read the entire
        // record again from this offset next frame, never a partially new pose.
        if (n != sizeof(record)) break;
        motion.append(record);
    }
    return motion.records.size() >= 3;
}
#endif

PlayerPose Motion::at(double seconds) const {
    const auto count = worlds_ ? worlds_ : records.size();
    if (!count) throw std::runtime_error("No player motion sample");
    const auto time = std::uint64_t(std::llround(seconds * 1e9));
    const auto first = std::min<std::size_t>(time / kStepNs, count - 1);
    const auto fraction = first + 1 == count ? 0 : time % kStepNs;
    const auto second = fraction ? first + 1 : first;
    const auto view = [&](std::size_t index) {
        return worlds_ ? live_[index].player : player_view(records[index].sample);
    };
    const auto a = view(first);
    const bool interpolate = !worlds_ || blend_body_;
    PlayerPose result{a, first, second, interpolate ? fraction : 0,
                      worlds_ ? live_[first].body : Body::posed, worlds_ && live_[first].cinema};
    if (!fraction) return result;

    const auto b = view(second);
    const fps60::Turn turn{0, fraction, kStepNs};
    auto& out = result.player;
    const float f = float(fraction) / float(kStepNs);
    if (interpolate) out.root = blend(a.root, b.root, turn);
    if (out.flags & kCameraValid) {
        out.camera = blend(a.camera, b.camera, turn);
        out.fov = std::lerp(a.fov, b.fov, f);
        out.near_z = std::lerp(a.near_z, b.near_z, f);
        out.far_z = std::lerp(a.far_z, b.far_z, f);
        out.aspect = std::lerp(a.aspect, b.aspect, f);
    }
    return result;
}

void Motion::pose(const Scene& scene, const PlayerPose& sample, Frame& frame) const {
    frame.draw_player = sample.body != Body::absent;
    if (!frame.draw_player) return;
    if (sample.body == Body::rest) {
        // The caller has written the idle palette, relative to the actor.
        const auto root = relative(sample.player.root, scene.origin);
        const auto size = joints_ ? weapon_first_ : scene.rigs.front().size;
        for (std::size_t i = 0; i < size; ++i) frame.bones[i] = Multiply(frame.bones[i], root);
        pose_weapons(scene, sample, frame);
        return;
    }
    if (joints_) {
        pose_live(scene, sample, frame);
        return;
    }

    const auto& a = records[sample.first].sample;
    const auto& b = records[sample.second].sample;
    const fps60::Turn turn{0, sample.fraction_ns, kStepNs};
    const float f = float(turn.numerator) / float(kStepNs);
    const auto root = relative(sample.player.root, scene.origin);
    // Skinning stores inverse-bind * world deltas. The grip stays rigid.
    for (std::size_t i = 0; i < kBody; ++i)
        frame.bones[i] = Multiply(turn.numerator ? skin_delta(a.body[i], b.body[i], f) : a.body[i], root);
    frame.bones[kBody] = Multiply(blend(Multiply(grip_bind, a.body[65]), Multiply(grip_bind, b.body[65]), turn),
                                  root);
    // A clip has been checked as a whole. Each live bank decides piece by piece.
    const auto valid = worlds_ ? live_[sample.first].valid : a.flags;
    const auto joined = worlds_ ? blend_pieces_ : a.flags;
    auto cloth = [&](std::size_t start, const auto& first, const auto& second, const Mat4& root_a,
                     const Mat4& root_b, std::uint32_t piece, std::size_t parent) {
        if (!(valid & piece)) {
            std::fill_n(frame.bones.begin() + start, first.size(), frame.bones[parent]);
            return;
        }
        const bool interpolate = turn.numerator && (joined & piece);
        const auto base = relative(interpolate ? blend(root_a, root_b, turn) : root_a, scene.origin);
        for (std::size_t i = 0; i < first.size(); ++i)
            frame.bones[start+i] = Multiply(interpolate ? skin_delta(first[i], second[i], f) : first[i], base);
    };
    cloth(kBody+1, a.hair, b.hair, a.hair_root, b.hair_root, kHairValid, 6);
    cloth(kBody+1+kHair, a.mantle, b.mantle, a.mantle_root, b.mantle_root, kMantleValid, 1);
}

void Motion::pose_live(const Scene& scene, const PlayerPose& sample, Frame& frame) const {
    const auto& a = live_[sample.first];
    const auto& b = live_[sample.second];
    const fps60::Turn turn{0, sample.fraction_ns, kStepNs};
    const float f = float(turn.numerator) / float(kStepNs);
    const auto root = relative(sample.player.root, scene.origin);
    auto skin = [&](std::size_t first, std::size_t count, const Mat4& base, bool interpolate) {
        for (std::size_t i = first; i < first + count; ++i)
            frame.bones[i] = Multiply(interpolate ? skin_delta(a.matrices[i], b.matrices[i], f)
                                                  : a.matrices[i], base);
    };
    skin(0, joints_, root, turn.numerator != 0);
    for (std::size_t i = 0; i < pieces_; ++i) {
        const auto& p = layout_[i];
        if (!(a.valid & bit(i))) {
            // A missing cloth simulation can use its support bone. A removed
            // piece has no draw, even if the previous endpoint wore it.
            std::fill_n(frame.bones.begin() + p.first, p.count,
                        (a.worn & bit(i)) ? frame.bones[p.parent] : Mat4{});
            continue;
        }
        const bool interpolate = turn.numerator && (blend_pieces_ & bit(i));
        const auto base = relative(interpolate ? blend(a.roots[i], b.roots[i], turn) : a.roots[i],
                                   scene.origin);
        skin(p.first, p.count, base, interpolate);
    }
    pose_weapons(scene, sample, frame);
}

void Motion::pose_weapons(const Scene& scene, const PlayerPose& sample, Frame& frame) const {
    const auto& a = live_[sample.first];
    const auto& b = live_[sample.second];
    const fps60::Turn turn{0, sample.fraction_ns, kStepNs};
    for (std::size_t i = 0; i < weapons_; ++i) {
        const auto j = weapon_first_ + i;
        if (!(a.visible & bit(i))) {
            frame.bones[j] = {};
            continue;
        }
        // The mesh instance adds scene.origin. The weapon is already in
        // world space and does not inherit the player's body transform.
        frame.bones[j] = relative((blend_weapons_ & bit(i)) ? blend(a.matrices[j], b.matrices[j], turn)
                                                            : a.matrices[j], scene.origin);
    }
}

}  // namespace n3::vk_scene
