#include "scene.h"
#include "fps60/mission_stream.h"

#include <zlib.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace n3::vk_scene {
namespace {

static_assert(std::endian::native == std::endian::little);
static_assert(offsetof(Vertex, joints) == 40);

constexpr std::string_view campaign_version = "N3VKS011";
constexpr Mat4 identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class Reader {
public:
    explicit Reader(const std::filesystem::path& path, bool allow_gzip = false)
        : file_(path, std::ios::binary), left_(std::filesystem::file_size(path)) {
        require(file_ && left_ <= limit, "Invalid private scene file or file size");
        if (!allow_gzip || left_ < 2) return;
        std::array<unsigned char, 2> magic{};
        require(bool(file_.read(reinterpret_cast<char*>(magic.data()), magic.size())),
                "Truncated scene signature");
        require(bool(file_.seekg(0)), "Cannot rewind scene file");
        if (magic != std::array<unsigned char, 2>{0x1f, 0x8b}) return;

        compressed_.resize(block);
        decoded_.resize(block);
        // The gzip wrapper verifies its header and CRC32/ISIZE trailer. Use
        // inflate directly so extra compressed bytes cannot be ignored.
        require(inflateInit2(&zip_, MAX_WBITS + 16) == Z_OK, "Cannot initialise scene inflater");
        gzip_ = true;
        left_ = limit;
    }

    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() {
        if (gzip_) inflateEnd(&zip_);
    }

    void check(std::size_t bytes) const {
        require(bytes <= left_, gzip_ ? "Expanded gzip scene exceeds 512 MiB"
                                      : "Scene record exceeds file size (truncated)");
    }

    void read(void* dest, std::size_t bytes) {
        check(bytes);
        left_ -= bytes;
        if (!bytes) return;
        if (!gzip_) {
            require(bool(file_.read(static_cast<char*>(dest), bytes)), "Short scene record");
            return;
        }

        auto* out = static_cast<unsigned char*>(dest);
        while (bytes) {
            if (cursor_ == end_) refill();
            require(cursor_ != end_, "Truncated scene record inside gzip");
            const auto n = std::min(bytes, end_ - cursor_);
            std::memcpy(out, decoded_.data() + cursor_, n);
            cursor_ += n;
            out += n;
            bytes -= n;
        }
    }

    template<typename T> T get() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value;
        read(&value, sizeof(value));
        return value;
    }

    bool empty() {
        if (!gzip_) return !left_ && physical_end();
        if (cursor_ == end_) refill();
        return cursor_ == end_ && finished_;
    }

private:
    static constexpr std::uintmax_t limit = 512ull << 20;
    static constexpr unsigned block = 256u << 10;

    bool physical_end() {
        const auto next = file_.peek();
        require(!file_.bad() && (next != std::char_traits<char>::eof() || file_.eof()),
                "Cannot check the end of the scene file");
        return next == std::char_traits<char>::eof();
    }

    void refill() {
        if (finished_) return;

        cursor_ = 0;
        zip_.next_out = decoded_.data();
        zip_.avail_out = block;
        while (zip_.avail_out) {
            if (!zip_.avail_in && !file_.eof()) {
                file_.read(reinterpret_cast<char*>(compressed_.data()), compressed_.size());
                require(!file_.bad() && (!file_.fail() || file_.eof()), "Cannot read gzip scene");
                zip_.next_in = compressed_.data();
                zip_.avail_in = static_cast<unsigned>(file_.gcount());
                compressed_bytes_ += zip_.avail_in;
                require(compressed_bytes_ <= limit, "Compressed gzip scene exceeds 512 MiB");
            }
            const auto before_in = zip_.avail_in;
            const auto before_out = zip_.avail_out;
            const auto code = inflate(&zip_, Z_NO_FLUSH);
            if (code == Z_STREAM_END) {
                require(!zip_.avail_in && physical_end(), "Trailing bytes after gzip scene member");
                finished_ = true;
                break;
            }
            if (code != Z_OK && code != Z_BUF_ERROR) {
                throw std::runtime_error(std::string("Invalid gzip scene: ") +
                                         (zip_.msg ? zip_.msg : "decompression failed"));
            }
            require(before_in != zip_.avail_in || before_out != zip_.avail_out,
                    "Truncated gzip scene or missing integrity trailer");
        }
        end_ = block - zip_.avail_out;
        expanded_ += end_;
        require(expanded_ <= limit, "Expanded gzip scene exceeds 512 MiB");
    }

    std::ifstream file_;
    std::uintmax_t left_;
    std::uintmax_t compressed_bytes_{}, expanded_{};
    std::vector<unsigned char> compressed_, decoded_;
    z_stream zip_{};
    std::size_t cursor_{}, end_{};
    bool gzip_{}, finished_{};
};

bool finite(const auto& v) {
    return std::all_of(std::begin(v), std::end(v), [](float f) { return std::isfinite(f); });
}

std::uint32_t read_batch(Reader& in, Scene& scene, std::uint32_t texture_base = 0,
                         bool campaign = false) {
    const auto kind = in.get<Kind>();
    const auto count = in.get<std::uint32_t>();
    const auto indices = in.get<std::uint32_t>();
    const auto instances = in.get<std::uint32_t>();
    const bool geometry = kind <= Kind::sky || (campaign && (kind == Kind::water || kind == Kind::lava));
    require(geometry && count && indices && !(indices % 3) && instances, "Invalid geometry batch");
    require(scene.vertices.size() + count <= 4000000 && scene.indices.size() + indices <= 12000000 &&
            scene.instances.size() + instances <= 1000000, "Scene geometry too large");
    const auto first = static_cast<std::uint32_t>(scene.vertices.size());
    const auto first_index = static_cast<std::uint32_t>(scene.indices.size());
    const auto first_instance = static_cast<std::uint32_t>(scene.instances.size());
    auto textures = in.get<std::array<std::uint32_t, 7>>();
    for (auto& i : textures) {
        require(std::uint64_t{texture_base} + i < scene.images.size(), "Texture not found");
        i += texture_base;
    }

    const auto vertex_bytes = kind == Kind::actor ? sizeof(Vertex) : offsetof(Vertex, joints);
    in.check(count * vertex_bytes + indices * sizeof(std::uint32_t) + instances * sizeof(Mat4));
    scene.vertices.resize(first + count);
    auto vertices = std::span(scene.vertices).subspan(first);
    for (auto& v : vertices) {
        in.read(&v, offsetof(Vertex, joints));
        require(finite(v.position) && finite(v.normal) && finite(v.uv), "Non-finite vertex");
    }
    std::uint32_t last_joint = 0;
    if (kind == Kind::actor) {
        for (auto& v : vertices) {
            in.read(v.joints, sizeof(v.joints));
            in.read(v.weights, sizeof(v.weights));
            float total = 0;
            for (int j = 0; j != 4; ++j) {
                require(v.joints[j] < scene.bone_count && v.weights[j] >= 0, "Invalid skin data");
                last_joint = std::max(last_joint, std::uint32_t(v.joints[j]));
                total += v.weights[j];
            }
            require(std::abs(total - 1.f) < .001f, "Unnormalized weights");
        }
    }
    scene.indices.resize(first_index + indices);
    auto ids = std::span(scene.indices).subspan(first_index);
    in.read(ids.data(), ids.size_bytes());
    for (auto& i : ids) {
        require(i < count, "Invalid triangle index");
        i += first;
    }
    for (std::uint32_t i = 0; i != instances; ++i) {
        auto instance = in.get<Mat4>();
        require(finite(instance), "Invalid placement");
        if (kind == Kind::actor) {
            const float base = instance[3];
            require(base >= 0 && base == std::floor(base) && base + last_joint < scene.bone_count,
                    "Invalid skin palette offset");
            require(instance[7] >= 0 && instance[7] <= 1024 && instance[7] == std::floor(instance[7]),
                    "Invalid unit index");
        }
        scene.instances.push_back(instance);
    }
    scene.batches.push_back({kind, first_index, indices, first_instance, instances, textures});
    return last_joint;
}

void read_roster(Reader& in, Scene& scene, const std::vector<std::uint32_t>& largest, bool live) {
    const auto count = in.get<std::uint32_t>();
    require(count == 587 && scene.rigs.size() == 4, "Unexpected VF_IN formation");
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto [group, slot, kind, rig] = in.get<std::array<std::uint32_t, 4>>();
        require(group < 29 && slot < 4096 && rig && rig < scene.rigs.size(), "Invalid soldier entry");
        if (i) {
            const auto& last = scene.soldiers.back();
            require(std::pair{group, slot} > std::pair{last.group, last.slot}, "Unordered soldier slots");
        }
        scene.soldiers.push_back({group, slot, kind, rig, scene.unit_matrices});
        scene.unit_matrices += 1 + scene.rigs[rig].size;
    }
    for (auto& rig : scene.rigs) {
        rig.joints = in.get<std::uint32_t>();
        const auto n = in.get<std::uint32_t>();
        const bool hero = &rig == scene.rigs.data();
        require(rig.joints && rig.joints <= 91 && n <= 4 &&
                (hero ? (rig.joints == 75 && n == 1) : (rig.joints + n == rig.size)),
                "Invalid rigid sockets");
        for (std::uint32_t i = 0; i < n; ++i) {
            auto joint = in.get<std::uint32_t>();
            require(joint < rig.joints && (!hero || joint == 65), "Socket outside skeleton");
            rig.sockets.push_back(joint);
        }
    }
    // The file gives the default class. During the mission the player can
    // choose an archer squad for either guardian slot. Give those 18 slots
    // an alternative set of complete archer parts at upload time. Only one
    // root per guardian will ever be visible. Reuse existing materials and
    // meshes, keeping their original batch count, without changing the viewer.
    std::vector<std::uint32_t> bow_copies(count);
    if (live) {
        std::size_t source = 0;
        unsigned guards = 0;
        for (auto& soldier : scene.soldiers) {
            if (soldier.group != 1 && soldier.group != 25) continue;
            while (source < count && scene.soldiers[source].kind != 13) ++source;
            require(source < count && soldier.kind == 7 && soldier.slot < 9, "Invalid guardian selection");
            soldier.bow_rig = scene.soldiers[source].rig;
            soldier.bow_palette = scene.unit_matrices;
            scene.unit_matrices += 1 + scene.rigs[soldier.bow_rig].size;
            bow_copies[source++] = static_cast<std::uint32_t>(max_bones + soldier.bow_palette);
            ++guards;
        }
        require(guards == 18, "Missing playable guardian squad");
    }
    std::vector<bool> used(count);
    for (std::size_t b = 0; b < largest.size(); ++b) {
        auto& batch = scene.batches[b];
        if (batch.kind != Kind::actor) continue;
        const auto instances = std::span(scene.instances).subspan(batch.first_instance, batch.instance_count);
        std::vector<Mat4> bows;
        for (auto& m : instances) {
            const auto id = static_cast<std::uint32_t>(m[7]);
            require(id <= count, "Missing soldier");
            const auto& rig = scene.rigs[id ? scene.soldiers[id-1].rig : 0];
            const auto base = static_cast<std::uint32_t>(m[3]);
            require(base >= rig.base && base < rig.base + rig.phases * rig.size &&
                    (base - rig.base) % rig.size == 0 && largest[b] < rig.size, "Inconsistent unit rig");
            if (!id) continue;
            used[id-1] = true;
            // Convert the exported index once, so the GPU can address all
            // pieces directly without another lookup for each vertex.
            m[7] = static_cast<float>(max_bones + scene.soldiers[id-1].palette);
            if (bow_copies[id-1]) {
                bows.push_back(m);
                bows.back()[7] = static_cast<float>(bow_copies[id-1]);
            }
        }
        if (!bows.empty()) {
            bows.insert(bows.begin(), instances.begin(), instances.end());
            batch.first_instance = static_cast<std::uint32_t>(scene.instances.size());
            batch.instance_count = static_cast<std::uint32_t>(bows.size());
            scene.instances.insert(scene.instances.end(), bows.begin(), bows.end());
        }
    }
    require(std::find(used.begin(), used.end(), false) == used.end(), "Empty soldier slot");
}

template<std::size_t N>
std::string_view padded_name(const std::array<char, N>& bytes) {
    const auto zero = std::find(bytes.begin(), bytes.end(), '\0');
    require(std::all_of(zero, bytes.end(), [](char c) { return c == '\0'; }), "Invalid name padding");
    return {bytes.data(), static_cast<std::size_t>(zero - bytes.begin())};
}

mission::Name asset_name(Reader& in, std::string_view extension = {}) {
    const auto bytes = in.get<mission::Name>();
    const auto name = padded_name(bytes);
    require(name.size() < bytes.size() && name.ends_with(extension) &&
            std::ranges::all_of(name, [](char c) {
                return c >= 32 && c <= 126 && c != '/' && c != '\\';
            }), "Invalid asset name in campaign profile");
    return bytes;
}

mission::Name asset_key(Reader& in, std::string_view extension = {}) {
    const auto name = asset_name(in, extension);
    require(name[0] && std::ranges::none_of(name, [](char c) { return c >= 'a' && c <= 'z'; }),
            "Invalid asset key");
    return name;
}

void read_campaign_rig_layout(Reader& in, Scene& scene) {
    for (auto& rig : scene.rigs) {
        rig.joints = in.get<std::uint32_t>();
        const auto sockets = in.get<std::uint32_t>();
        require(rig.joints && rig.joints <= rig.size && sockets <= 32 &&
                sockets <= rig.size - rig.joints, "Invalid campaign rig layout");
        rig.sockets.reserve(sockets);
        for (std::uint32_t i = 0; i < sockets; ++i) {
            const auto joint = in.get<std::uint32_t>();
            require(joint < rig.joints, "Campaign socket outside its skeleton");
            rig.sockets.push_back(joint);
        }
    }
}

void read_campaign_map(Reader& in, Scene& scene) {
    auto& profile = scene.profile;
    const auto name = in.get<std::array<char, 8>>();
    profile.key = mission::map_key(padded_name(name));
    require(profile.key != 0, "Invalid BSMAP key in campaign profile");

    for (auto* light : {&scene.direct, &scene.ambient}) {
        const auto rgb = in.get<std::array<float, 3>>();
        require(std::ranges::all_of(rgb, [](float c) { return c >= 0 && c <= 4; }),
                "Invalid campaign light colour");
        *light = {rgb[0], rgb[1], rgb[2], 0};
    }

    const auto [r, g, b, near_z, far_z] = in.get<std::array<float, 5>>();
    require(r >= 0 && r <= 1 && g >= 0 && g <= 1 && b >= 0 && b <= 1 &&
            near_z >= 0 && far_z <= 1'000'000 && far_z - near_z >= 1,
            "Invalid campaign fog");
    scene.fog = {r, g, b, 0};
    scene.fog_depth = {far_z, 1.f / (far_z - near_z), 0, 0};

    profile.groups = in.get<std::uint32_t>();
    require(profile.groups && profile.groups <= 1024, "Invalid campaign group count");
    profile.group_ids.reserve(profile.groups);
    scene.spreads.reserve(profile.groups);
    std::uint32_t total_slots = 0;
    for (std::uint32_t group = 0; group < profile.groups; ++group) {
        const auto [id, slots] = in.get<std::array<std::uint32_t, 2>>();
        require(slots && slots <= 4096 && slots <= 65536 - total_slots,
                "Campaign group slot budget exceeded");
        total_slots += slots;
        in.check(slots * sizeof(Spread));
        profile.group_ids.push_back(id);
        auto& spreads = scene.spreads.emplace_back(slots);
        in.read(spreads.data(), spreads.size() * sizeof(Spread));
    }
}

void read_campaign_types(Reader& in, Scene& scene, std::size_t initial_batches) {
    auto& types = scene.profile.types;
    const auto count = in.get<std::uint32_t>();
    require(count <= initial_batches, "Too many campaign unit types");
    in.check(count * (4 * sizeof(std::uint32_t) + sizeof(mission::Name)));
    types.reserve(count);
    std::array<mission::Name, 32> rig_names{};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto [kind, actor_class, joints, rig] = in.get<std::array<std::uint32_t, 4>>();
        const bool wreck = kind == mission::kBrokenCatapult;
        const bool shot = mission::rigid_effect_kind(kind);
        const bool job = mission::second_job(kind);
        require(kind < 0x40000000u || wreck || shot || job, "Unknown campaign model role");
        const auto skeleton = asset_name(in, wreck || shot ? ".BM" : ".BA");
        if (job) {
            const auto change = mission::kSecondJobs[kind - mission::kFirstJobModel];
            const auto* source = scene.profile.unit(change.source);
            const auto* target = scene.profile.unit(change.target);
            require(source && source->actor_class == change.actor_class &&
                    actor_class == source->actor_class && target && !target->actor_class &&
                    source->rig != rig && source->skeleton != skeleton &&
                    target->rig == rig && target->joints == joints && target->skeleton == skeleton,
                    "Unexpected second job rig or actor class");
        }
        if (wreck) {
            const auto* original = scene.profile.unit(32);
            require(original && original->actor_class == 4 && actor_class == 4 && joints == 14 &&
                    original->rig != rig && mission::name_of(skeleton) == "C_DS_CAT_BR.BM",
                    "Unexpected breakable object");
        }
        if (shot) {
            using namespace mission;
            constexpr std::array<std::string_view, kThrowLast - kShotBase> models{
                "C_LS_AR1_WA2.BM", "C_DS_GB1_WA2.BM", "C_DS_CAT_WS1.BM",
                "WATERBOMBSPHERE.BM", "WATERBOMBSPHERE.BM",
                "P_MP_TR06_W.BM", "P_PL_ET13_W1.BM", "P_PL_ET14_W1.BM"};
            constexpr std::array classes{kArrowClass, kArrowClass, kCatapultShotClass,
                                         kWaterBombClass, kRyviusClass,
                                         kThrowClass, kThrowClass, kThrowClass};
            static_assert(classes.size() == models.size());
            const auto index = kind - kShotBase - 1;
            require(joints == 1 && rig + 1u == scene.rigs.size() &&
                    mission::name_of(skeleton) == models[index] && actor_class == classes[index],
                    "Unexpected projectile model");
        }
        require(kind <= INT32_MAX && (types.empty() || types.back().kind < kind),
                "Campaign unit types are unordered or repeated");
        require(rig && rig < scene.rigs.size(), "Campaign unit has no troop rig");
        const auto& layout = scene.rigs[rig];
        require(joints == layout.joints && layout.size == joints + layout.sockets.size(),
                "Campaign unit joint count does not match its rig");
        auto& name = rig_names[rig];
        if (shot || wreck) {
            require(layout.frames == 1 && layout.sockets.empty() && layout.phases == 1,
                    "Unexpected model substitution rig");
        }
        // Projectiles and the companion share a single identity rig. A normal BA must never
        // alias that rig or a physics-driven replacement.
        const bool rigid_pair = shot && i && mission::rigid_effect_kind(types.back().kind) &&
                                types.back().rig == rig;
        require(name.front() == '\0' || name == skeleton || rigid_pair, "Conflicting campaign rigs");
        name = skeleton;
        types.push_back({kind, actor_class, joints, rig, skeleton});
    }
    for (std::size_t i = 1; i < scene.rigs.size(); ++i) {
        require(rig_names[i].front() != '\0', "Unused campaign troop rig");
    }
}

void read_campaign_player(Reader& in, Scene& scene) {
    auto& hero = scene.profile.player;
    const auto& rig = scene.rigs.front();
    hero.model = asset_name(in, ".BM");
    hero.skeleton = asset_name(in, ".BA");
    hero.type = in.get<std::uint32_t>();
    hero.joints = rig.joints;
    hero.sockets = static_cast<std::uint32_t>(rig.sockets.size());
    require(hero.type >= 1001 && hero.type <= 1007 && rig.size <= mission::kPlayerMatrices,
            "Invalid campaign player type or rig");

    const bool inphyy = hero.type == 1002;
    require(!inphyy || (mission::name_of(hero.model) == "C_LP_KF1.BM" &&
                        mission::name_of(hero.skeleton) == "C_LP_KF1.BA"),
            "Unexpected Inphyy model or skeleton");
    require(inphyy ? (hero.joints == 75 && rig.size == 178 && hero.sockets == 1 &&
                      rig.sockets.front() == 65) : !hero.sockets,
            "Unexpected campaign player sockets");

    const auto count = in.get<std::uint32_t>();
    require(count <= mission::kMaxPieces && (!inphyy || count == 2),
            "Invalid campaign player piece count");
    hero.pieces.reserve(count);
    std::uint32_t next = hero.joints + hero.sockets;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto model = asset_name(in, ".BM");
        const auto [first, joints, parent] = in.get<std::array<std::uint32_t, 3>>();
        require(first == next && joints && joints <= rig.size - next && parent < hero.joints &&
                (!inphyy || joints == (i == 0 ? 15u : 87u)), "Invalid campaign player piece range");
        hero.pieces.push_back({model, first, joints, parent});
        next += joints;
    }

    const auto weapons = in.get<std::uint32_t>();
    require(weapons <= mission::kMaxWeapons && weapons == rig.size - next &&
            (!inphyy || !weapons), "Invalid campaign player weapon range");
    hero.weapons.reserve(weapons);
    for (std::uint32_t i = 0; i < weapons; ++i) hero.weapons.push_back(asset_name(in, ".BM"));
}

// Returns the first batch after those of the troops.
std::uint32_t read_campaign_bindings(Reader& in, Scene& scene, std::span<const std::uint32_t> largest) {
    const auto [first_troop, bindings] = in.get<std::array<std::uint32_t, 2>>();
    require(first_troop <= largest.size() && bindings <= largest.size() - first_troop,
            "Campaign troop bindings exceed the geometry batches");
    in.check(bindings * 5 * sizeof(std::uint32_t));

    auto hero_placement = identity;
    std::copy_n(scene.origin.begin(), 3, hero_placement.begin() + 12);
    const auto& hero = scene.rigs.front();
    bool has_body = false;
    for (std::uint32_t b = 0; b < first_troop; ++b) {
        const auto& batch = scene.batches[b];
        if (batch.kind != Kind::actor) continue;
        require(batch.instance_count == 1 && scene.instances[batch.first_instance] == hero_placement &&
                largest[b] < hero.size, "Invalid campaign player geometry or placement");
        has_body |= largest[b] < hero.joints;
    }
    require(has_body, "Missing campaign player body");

    const auto& types = scene.profile.types;
    scene.wardrobes.resize(types.size());
    constexpr std::uint32_t missing = UINT32_MAX;
    for (std::uint32_t i = 0; i < bindings; ++i) {
        const auto [index, kind, piece, variant, variants] = in.get<std::array<std::uint32_t, 5>>();
        require(index == first_troop + i && piece < 32 && variants && variants <= 64 && variant < variants,
                "Invalid campaign troop batch binding");
        const auto* type = scene.profile.unit(kind);
        require(type != nullptr, "Campaign troop batch has no unit type");
        auto& batch = scene.batches[index];
        require(batch.kind == Kind::actor && batch.instance_count == 1 &&
                scene.instances[batch.first_instance] == identity && largest[index] < scene.rigs[type->rig].size,
                "Invalid campaign troop geometry or placeholder");

        auto& wardrobe = scene.wardrobes[type - types.data()];
        auto& pieces = wardrobe.pieces;
        if (kind == mission::kBrokenCatapult || mission::rigid_effect_kind(kind))
            require(piece == 0 && variants == 1, "Unexpected attachments on a replacement");
        if (kind == mission::kWaterBomb || kind == mission::kRyvius) {
            const auto& maps = batch.textures;
            const bool companion = kind == mission::kRyvius;
            require(pieces.empty() && batch.index_count == 960 * 3 &&
                    scene.images[maps[0]].layers == 6, "Invalid sphere or reflection cube");
            if (companion)
                require(scene.images[maps[1]].depth == 8 && scene.images[maps[2]].depth == 4,
                        "Missing companion volumes");
            for (std::size_t j = companion ? 3 : 1; j < maps.size(); ++j)
                require(maps[j] == maps[0], "Unexpected sphere texture");
            batch.kind = companion ? Kind::ryvius : Kind::waterglass;
        }
        if (piece >= pieces.size()) pieces.resize(piece + 1);
        auto& ranges = pieces[piece];
        if (ranges.empty()) ranges.resize(variants, missing);
        require(ranges.size() == variants, "Inconsistent campaign troop variant count");
        auto& range = ranges[variant];
        if (range == missing) range = scene.crowd_count++;
        batch.crowd = range + 1;
    }

    std::uint32_t max_pieces = 1, max_sockets = 0;
    for (std::size_t i = 0; i < types.size(); ++i) {
        const auto& pieces = scene.wardrobes[i].pieces;
        require(!pieces.empty(), "Missing campaign troop pieces");
        for (const auto& variants : pieces) {
            require(!variants.empty() && std::ranges::find(variants, missing) == variants.end(),
                    "Gap in campaign troop pieces or variants");
        }
        max_pieces = std::max(max_pieces, static_cast<std::uint32_t>(pieces.size()));
        max_sockets = std::max(max_sockets, static_cast<std::uint32_t>(scene.rigs[types[i].rig].sockets.size()));
    }
    scene.instance_capacity = mission::kMaxUnits * max_pieces;
    scene.unit_matrices = mission::kMaxPalette + mission::kMaxUnits * (1 + max_sockets);
    return first_troop + bindings;
}

// Every object that the game can change. Its pieces have a pair of instance
// ranges each, and the baked placement is only an identity placeholder.
void read_props(Reader& in, Scene& scene) {
    using mission::PropClass;
    auto& profile = scene.profile;
    const auto [count, models, pieces, rows, matrices] = in.get<std::array<std::uint32_t, 5>>();
    require(count <= 65536 && models <= mission::kMaxPropModels && pieces <= scene.batches.size() &&
            rows <= std::min(count, mission::kMaxProps) && matrices <= mission::kMaxPropMatrices,
            "Live object table exceeds its limits");
    profile.prop_count = count;

    std::uint32_t next = 0;
    for (std::uint32_t i = 0; i < models; ++i) {
        auto& model = profile.prop_models.emplace_back();
        model.name = asset_name(in, ".BM");
        model.joints = in.get<std::uint32_t>();
        model.clips = in.get<std::uint32_t>();
        model.frames = in.get<std::array<std::uint32_t, 4>>();
        model.matrix = in.get<std::uint32_t>();
        model.moving = in.get<std::uint32_t>();
        std::uint32_t frames = 0;
        for (std::uint32_t clip = 0; clip < model.frames.size(); ++clip) {
            require(model.frames[clip] <= UINT16_MAX && (model.frames[clip] != 0) == (clip < model.clips),
                    "Invalid live object clips");
            frames += model.frames[clip];
        }
        require(model.joints <= 512 && model.clips <= model.frames.size() && model.matrix == next &&
                (model.clips ? model.moving <= matrices : !model.moving) &&
                std::uint64_t{frames} * model.moving <= matrices - next, "Invalid live object model");
        next += frames * model.moving;
    }
    require(next == matrices, "Unused live object poses");

    std::uint32_t model = 0;
    for (std::uint32_t i = 0; i < pieces; ++i) {
        const auto [owner, index, joint, keep] = in.get<std::array<std::uint32_t, 4>>();
        require(owner < models && (i ? owner == model || owner == model + 1 : !owner) && keep <= 1,
                "Live object pieces are out of order");
        model = owner;
        auto& spec = profile.prop_models[owner];
        if (!spec.pieces++) spec.first_piece = i;
        require(joint == mission::kNone || joint < (spec.clips ? spec.moving : spec.joints),
                "Live object piece has no joint");
        require(index < scene.batches.size() && (!i || index > profile.prop_pieces.back().batch),
                "Invalid or repeated live object batch");
        auto& batch = scene.batches[index];
        require(batch.kind == Kind::prop && !batch.crowd && batch.instance_count == 1 &&
                scene.instances[batch.first_instance] == identity, "Invalid live object geometry");
        batch.crowd = ++scene.crowd_count;
        batch.fade_crowd = ++scene.crowd_count;
        profile.prop_pieces.push_back({index, joint, keep != 0});
    }
    require(!models || model + 1 == models, "Live object model has no pieces");

    const auto owned = [&](const mission::PropModel& m) {
        return std::span(profile.prop_pieces).subspan(m.first_piece, m.pieces);
    };
    std::uint32_t poses = 0;
    for (std::uint32_t i = 0; i < rows; ++i) {
        const auto [ordinal, kind, mode, intact, broken, flags] = in.get<std::array<std::uint32_t, 6>>();
        const auto root = in.get<Mat4>();
        const auto type = static_cast<PropClass>(kind);
        const bool breaks = type == PropClass::breakable || type == PropClass::mill;
        require(ordinal < count && (!i || ordinal > profile.prop_rows.back().ordinal) &&
                type >= PropClass::breakable && type <= PropClass::mill &&
                mode <= (breaks ? mission::kPropStone : 0) && flags <= 3 && mission::bounded(root),
                "Invalid live object row");
        require(intact < models && (breaks ? broken < models : broken == mission::kNone),
                "Live object row has no model");
        const auto& whole = profile.prop_models[intact];
        const auto clips = type == PropClass::door || type == PropClass::trap ? 4u :
                           type == PropClass::mill ? 1u : 0u;
        require(whole.clips == clips, "Unexpected clips in a live object");
        if (!clips)
            require(std::ranges::all_of(owned(whole), [](const auto& p) { return p.joint == mission::kNone; }),
                    "Intact object with loose pieces");
        auto placements = whole.pieces;
        if (breaks) {
            const auto& wreck = profile.prop_models[broken];
            require(!wreck.clips, "Animated wreck");
            // Room for a fixed piece that stays while its loose copy fades.
            placements = std::max(placements, wreck.pieces + static_cast<std::uint32_t>(
                std::ranges::count(owned(wreck), true, &mission::PropPiece::keep)));
        }
        scene.instance_capacity += placements;
        const mission::PropRow row{ordinal, type, mode, intact, broken,
                                   (flags & 1) != 0, (flags & 2) != 0, root};
        poses += std::max(profile.prop_poses(row, mission::PropShown::intact),
                          profile.prop_poses(row, mission::PropShown::broken));
        profile.prop_rows.push_back(row);
    }
    require(poses <= mission::kMaxPropPoses, "Too many joints in the wrecks of a map");

    profile.prop_matrices.resize(matrices);
    in.read(profile.prop_matrices.data(), matrices * sizeof(Mat4));
    require(std::ranges::all_of(profile.prop_matrices, [](const Mat4& m) { return mission::bounded(m); }),
            "Invalid live object pose");
}

// Models of the engine cutscenes. Their batches close the geometry of the file.
void read_scene_models(Reader& in, Scene& scene, std::span<const std::uint32_t> largest,
                       std::span<const std::uint32_t> vertex_starts, std::uint32_t next) {
    using mission::SceneRole;
    auto& models = scene.profile.scene_models;
    const auto count = in.get<std::uint32_t>();
    require(count <= mission::kMaxSceneModels, "Too many cutscene models");
    for (std::uint32_t i = 0; i < count; ++i) {
        mission::SceneModel model;
        model.skin = asset_key(in, ".SKIN");
        model.model = asset_key(in, ".BM");
        model.role = in.get<SceneRole>();
        const auto joints = in.get<std::uint32_t>();
        model.anchor = in.get<std::uint32_t>();
        const auto [first, batches] = in.get<std::array<std::uint32_t, 2>>();
        const bool rigid = model.role == SceneRole::rigid, cloth = model.role == SceneRole::cloth;
        require((rigid || cloth || model.role == SceneRole::body) &&
                (!i || mission::name_of(models.back().skin) < mission::name_of(model.skin)) &&
                joints && joints <= (rigid ? 1 : mission::kMaxSceneJoints) &&
                (cloth ? model.anchor < mission::kMaxSceneJoints : model.anchor == mission::kNone),
                "Invalid cutscene model");
        for (std::uint32_t j = 0; j < joints; ++j) {
            const auto name = rigid ? asset_name(in) : asset_key(in);
            require(rigid ? !name[0] : std::ranges::find(model.joints, name) == model.joints.end(),
                    "Invalid cutscene joint order");
            model.joints.push_back(name);
        }
        require(first == next && batches && batches <= largest.size() - next, "Invalid cutscene batches");
        model.range = scene.crowd_count;
        scene.crowd_count += 2;
        for (; next < first + batches; ++next) {
            auto& batch = scene.batches[next];
            require(batch.kind == Kind::actor && !batch.crowd && batch.instance_count == 1 &&
                    scene.instances[batch.first_instance] == identity && largest[next] < joints,
                    "Invalid cutscene geometry");
            batch.crowd = model.range + 1;
            batch.fade_crowd = model.range + 2;
            const auto& maps = batch.textures;
            if (scene.images[maps[0]].layers != 6) continue;
            // An orb of the epilogues. Its record holds the four weights of its shader.
            require(scene.images[maps[1]].volume && scene.images[maps[2]].volume &&
                    std::ranges::all_of(std::span{maps}.subspan(3), [&](auto i) { return i == maps[0]; }) &&
                    batch.finish == Finish::ambient && batch.material.parameters[2] <= 1.f, "Invalid orb material");
            batch.kind = Kind::orb;
            batch.translucent = batch.material.parameters[2] > 0.f;
        }
        // The points of the wind orb go over the vertices of the solid cloud, so they need one mesh.
        if (mission::name_of(model.skin) == spark_skin && batches == 1 && joints == spark_joints) {
            scene.spark_points = {vertex_starts[first], vertex_starts[next] - vertex_starts[first]};
            scene.instance_capacity += mission::SparkClouds::kClouds;
            scene.unit_matrices += mission::SparkClouds::kClouds * (2 + spark_joints);
        }
        models.push_back(std::move(model));
    }
    require(next == largest.size(), "Geometry without an owner");
    if (!count) return;
    // One more for the arrow over the target squad, with a root and a single joint.
    scene.instance_capacity += mission::kMaxCinemaParts + 1 + mission::kMaxDrops;
    scene.unit_matrices += 2 * mission::kMaxDrops;  // One root and one rigid joint.
    scene.unit_matrices += mission::kMaxCinemaParts + 2;  // Roots. The palettes share the limit of the army.
}

// One authored record, for a batch of any lit kind.
void read_material(Reader& in, const Scene& scene, Batch& batch, std::span<const bool, 2> cubes) {
    const auto flags = in.get<std::uint32_t>();
    const bool blend = (flags & 1u) != 0;
    const auto finish = static_cast<Finish>(flags >> 1);
    const auto [opacity, power] = in.get<std::array<float, 2>>();
    require(finish != Finish::standard && finish <= Finish::reflect_morph &&
            opacity >= 0.f && opacity <= 1.f && (blend || opacity == 1.f) &&
            power >= 0.f && power <= 128.f && (power > 0.f) == (finish >= Finish::specular),
            "Invalid material record");
    const bool lava = finish == Finish::magma || finish == Finish::sway, actor = batch.kind == Kind::actor;
    require(lava ? batch.kind == Kind::lava : batch.kind == Kind::prop || (actor && !blend),
            "Material incompatible with mesh");
    const auto& maps = batch.textures;
    require(power == 0.f || maps[0] != maps[1], "Missing specular mask");
    require(!actor || !bumped(finish) || (maps[2] != maps[0] && maps[2] != maps[1]), "Missing actor normal map");
    batch.finish = finish;
    batch.translucent = blend;
    batch.opacity = opacity;
    batch.specular_power = power;
    auto& light = batch.material;
    light.ambient = in.get<Vec4>();
    light.diffuse = in.get<Vec4>();
    light.specular = in.get<Vec4>();
    const auto [strength, fog] = in.get<std::array<float, 2>>();
    const auto colour = [](const Vec4& value) {
        return std::ranges::all_of(value, [](float x) { return x >= 0.f && x <= 8.f; });
    };
    require(colour(light.ambient) && colour(light.diffuse) && colour(light.specular) &&
            strength >= 0.f && strength <= 256.f && fog > 0.f && fog <= 8.f,
            "Invalid material coefficients");
    const float cube = light.specular[3];
    require(reflective(finish) ? cube == 2.f || (cube == 0.f && cubes[0]) || (cube == 1.f && cubes[1])
                               : cube == 2.f, "Missing reflection cube");
    light.parameters = {scene.baked_scale[0], scene.baked_scale[1], strength, fog};
}

void read_materials(Reader& in, Scene& scene, std::uint32_t stored_batches) {
    const auto specular = in.get<Vec4>();
    const auto rgb = std::span{specular}.first<3>();
    require(specular[3] == 1.f && std::ranges::all_of(rgb, [](float c) { return c >= 0.f && c <= 4.f; }),
            "Invalid map specular colour");
    scene.specular = specular;
    const auto [u, v] = scene.baked_scale = in.get<std::array<float, 2>>();
    require(u > 0.f && u <= .005f && v > 0.f && v <= .005f, "Invalid light map scale");
    std::array<bool, 2> cubes{};
    for (unsigned i = 0; i != 2; ++i) {
        const auto cube = in.get<std::uint32_t>();
        require(cube <= scene.images.size() && (!cube || scene.images[cube - 1].layers == 6),
                "Invalid reflection cube");
        if (cube) scene.environment_cubes[i] = cube - 1;
        cubes[i] = cube != 0;
    }
    const auto count = in.get<std::uint32_t>();
    require(count <= stored_batches, "Too many material records");
    std::uint32_t next = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto index = in.get<std::uint32_t>();
        require(index >= next && index < stored_batches, "Repeated material record");
        read_material(in, scene, scene.batches[index], cubes);
        next = index + 1;
    }
}

// Everything the sun of the map lights also reads the light map of its terrain.
void share_light_map(Scene& scene) {
    const auto terrain = std::ranges::find(scene.batches, Kind::terrain, &Batch::kind);
    require(terrain != scene.batches.end(), "No light map for the scene");
    for (auto& batch : scene.batches) {
        if (batch.kind == Kind::grass)
            batch.material.parameters = {scene.baked_scale[0], scene.baked_scale[1], 0, 1};
        if (batch.kind == Kind::grass || (batch.finish != Finish::standard && batch.kind != Kind::orb))
            batch.textures[6] = terrain->textures[6];
    }
}

// The terrain is a regular grid from the origin, one row after another. Only the
// marks on it need the heights, so another shape leaves them out.
void read_ground(Scene& scene) {
    constexpr float step = Ground::step;
    const auto terrain = std::ranges::find(scene.batches, Kind::terrain, &Batch::kind);
    const auto indices = std::span(scene.indices).subspan(terrain->first_index, terrain->index_count);
    const auto [low, high] = std::ranges::minmax(indices);
    const auto width = static_cast<std::uint32_t>(std::lround(1.f / (scene.baked_scale[0] * step)));
    const auto height = static_cast<std::uint32_t>(std::lround(1.f / (scene.baked_scale[1] * step)));
    const auto vertices = std::span(scene.vertices).subspan(low, high - low + 1);
    if (vertices.size() != std::uint64_t{width + 1} * (height + 1)) return;
    std::vector<float> heights;
    heights.reserve(vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& p = vertices[i].position;
        if (p[0] != float(i % (width + 1)) * step || p[2] != float(i / (width + 1)) * step) return;
        heights.push_back(p[1]);
    }
    scene.ground = {width, height, std::move(heights)};
}

// V4 has no material records, so its meshes keep only their diffuse map.
void plain_materials(Scene& scene) {
    const auto terrain = std::ranges::find(scene.batches, Kind::terrain, &Batch::kind);
    require(terrain != scene.batches.end(), "Missing terrain");
    float width = 0, height = 0;
    for (auto i : std::span(scene.indices).subspan(terrain->first_index, terrain->index_count)) {
        width = std::max(width, scene.vertices[i].position[0]);
        height = std::max(height, scene.vertices[i].position[2]);
    }
    require(width >= 200.f && height >= 200.f, "Invalid terrain size");
    scene.baked_scale = {1.f / width, 1.f / height};
    for (auto& batch : scene.batches) {
        if (batch.kind != Kind::prop && batch.kind != Kind::actor) continue;
        batch.finish = Finish::diffuse;
        batch.material.parameters = {scene.baked_scale[0], scene.baked_scale[1], 0, 1};
    }
}

// The spare W of the first column says how a fixed object fades in front of the
// player, plus 4 if it casts no shadow. A surface that already blends keeps its
// authored opacity.
void read_veils(Scene& scene) {
    for (auto& batch : scene.batches) {
        if (batch.kind != Kind::prop || batch.crowd) continue;
        for (std::uint32_t i = batch.first_instance; i < batch.first_instance + batch.instance_count; ++i) {
            auto& placement = scene.instances[i];
            auto code = std::exchange(placement[3], 0.f);
            // Every instance of a batch is the same object.
            if (i == batch.first_instance) batch.shadowless = code >= 4.f;
            if (batch.shadowless) code -= 4.f;
            require(code == 0.f || code == 1.f || code == 2.f, "Invalid attenuation of a fixed object");
            if (code == 0.f || batch.translucent) continue;
            if (!batch.fade_crowd) batch.fade_crowd = ++scene.crowd_count;
            scene.veils.push_back({i, batch.fade_crowd - 1, code == 1.f, placement});
        }
    }
    scene.instance_capacity += std::min(static_cast<std::uint32_t>(scene.veils.size()), mission::kMaxAttenuated);
}

// Every mesh of the units can fade. The models of the scenes already have a pair.
void pair_unit_ranges(Scene& scene) {
    scene.fades.assign(scene.crowd_count, 0);
    for (auto& batch : scene.batches) {
        if (batch.kind != Kind::actor || !batch.crowd || batch.fade_crowd) continue;
        auto& fade = scene.fades[batch.crowd - 1];
        if (!fade) fade = ++scene.crowd_count;
        batch.fade_crowd = fade;
    }
}

std::uint32_t read_campaign_profile(Reader& in, Scene& scene, std::span<const std::uint32_t> largest) {
    read_campaign_rig_layout(in, scene);
    read_campaign_map(in, scene);
    read_campaign_types(in, scene, largest.size());
    read_campaign_player(in, scene);
    // Only VigkVagk throws. The three rigid shots must match the
    // hand models in inventory order.
    const auto& profile = scene.profile;
    if (!profile.types.empty() && mission::throw_kind(profile.types.back().kind)) {
        const auto& hero = profile.player;
        require(hero.type == 1004 && hero.weapons.size() == mission::kThrowLast - mission::kThrowFirst + 1,
                "Invalid throwing inventory");
        for (auto kind = mission::kThrowFirst; kind <= mission::kThrowLast; ++kind) {
            const auto* shot = profile.unit(kind);
            require(shot && shot->skeleton == hero.weapons[kind - mission::kThrowFirst],
                    "Thrown object does not match held weapon");
        }
    }
    return read_campaign_bindings(in, scene, largest);
}

// The validated ranges already bound both dimensions. No independent
// counts can cause a name table to claim a different wardrobe or huge size.
void read_skin_names(Reader& in, Scene& scene) {
    for (std::size_t i = 0; i < scene.profile.types.size(); ++i) {
        const auto& pieces = scene.wardrobes[i].pieces;
        auto& skins = scene.profile.types[i].skins;
        const auto mask = in.get<std::uint32_t>();
        require(!(std::uint64_t(mask) >> pieces.size()), "Invalid SKIN selection mask");
        for (std::size_t p = 0; p < pieces.size(); ++p) {
            if (!(mask & (1u << p))) continue;
            require(pieces[p].size() >= 2, "Missing SKIN alternatives");
            if (skins.empty()) skins.resize(pieces.size());
            auto& names = skins[p];
            names.reserve(pieces[p].size());
            for (std::size_t n = 0; n < pieces[p].size(); ++n)
                names.push_back(asset_name(in, ".SKIN"));
            // The importer lists the original numbered models before the
            // alternative colour sets. Keep their previous slot distribution.
            const auto first_colour = std::ranges::find_if(names, [](const mission::Name& name) {
                const auto path = mission::name_of(name);
                return path.ends_with("_B.SKIN") || path.ends_with("_C.SKIN") || path.ends_with("_D.SKIN");
            });
            if (first_colour != names.begin() && first_colour != names.end())
                scene.wardrobes[i].defaults[p] = static_cast<std::uint8_t>(first_colour - names.begin());
        }
    }
}

Batch read_grass(Reader& in, Scene& scene, std::uint32_t count, std::uint32_t atlas) {
    in.check(count * 12 * sizeof(float));
    const auto first = static_cast<std::uint32_t>(scene.vertices.size());
    const auto start = static_cast<std::uint32_t>(scene.indices.size());
    const auto base = static_cast<std::uint32_t>(scene.instances.size());
    const auto& image = scene.images[atlas];
    require(image.width && image.height, "Invalid grass atlas dimensions");
    for (int i = 0; i != 4; ++i) {
        Vertex vertex{};
        vertex.normal[0] = .5f / static_cast<float>(image.width);
        vertex.normal[1] = .5f / static_cast<float>(image.height);
        vertex.uv[0] = float(i & 1);
        vertex.uv[1] = float(i >> 1);
        scene.vertices.push_back(vertex);
    }
    for (auto i : {0, 2, 1, 1, 2, 3}) scene.indices.push_back(first + i);
    for (std::uint32_t i = 0; i != count; ++i) {
        Mat4 data{};
        in.read(data.data(), 12 * sizeof(float));
        require(finite(data) && data[3] > 0 && data[8] > 0, "Invalid grass placement");
        scene.instances.push_back(data);
    }
    // The game culls whole cells by their centre. Wind W carries its height.
    const auto blades = std::span(scene.instances).subspan(base);
    const auto cell = [](const Mat4& blade) {
        return std::pair{std::floor(blade[0] / 2000.f), std::floor(blade[2] / 2000.f)};
    };
    std::map<std::pair<float, float>, std::pair<float, float>> heights;
    for (const auto& blade : blades) {
        auto& [low, high] = heights.try_emplace(cell(blade), blade[1], blade[1]).first->second;
        low = std::min(low, blade[1]);
        high = std::max(high, blade[1]);
    }
    for (auto& blade : blades) {
        const auto [low, high] = heights.at(cell(blade));
        blade[11] = .5f * (low + high);
    }
    Batch grass{Kind::grass, start, 6, base, count, {}};
    grass.textures.fill(atlas);
    if (count) scene.batches.push_back(grass);
    return grass;
}

// V4 stores Inphyy's third sword on the rigid socket immediately after the
// body palette. Reuse its transform and both meshes. Other pieces on her
// skeleton, and other actors with the same joint number, must stay visible.
bool sword_piece(const Scene& scene, const Batch& batch) {
    if (batch.kind != Kind::actor || batch.crowd || batch.instance_count != 1) return false;
    const auto& instance = scene.instances[batch.first_instance];
    if (instance[3] != 0 || instance[7] != 0) return false;
    const auto grip = scene.rigs.front().joints;
    const auto ids = std::span(scene.indices).subspan(batch.first_index, batch.index_count);
    return std::ranges::all_of(ids, [&](auto i) {
        const auto& v = scene.vertices[i];
        return v.joints[0] == grip && v.weights[0] == 1.f;
    });
}

// A single quad is repeated for every visible segment, with its world
// coordinates in Frame::units. The legacy recording has only one channel.
Batch trail_quad(Scene& scene, const Batch& quad, bool campaign) {
    const auto count = campaign ? max_strips : strips_per_channel;
    if (campaign) scene.instances.resize(std::max<std::size_t>(scene.instances.size(), count));
    require(quad.kind == Kind::grass && quad.index_count == 6 && scene.instances.size() >= count,
            "Missing quad for sword trail");
    scene.trail.offset = campaign ? 1 : scene.unit_matrices;
    scene.unit_matrices += (campaign ? 1 : 0) + 2 * count;
    return {Kind::trail, quad.first_index, 6, 0, count, {}};
}

void trail_texture(Reader& in, Scene& scene, std::size_t& bytes, bool campaign, bool legacy_beam) {
    const auto size = in.get<std::uint32_t>();
    require(size >= 4096 && size <= (2u << 20), "Invalid sword texture");
    in.check(size);
    std::vector<std::uint8_t> data(size);
    in.read(data.data(), data.size());
    auto decoded = decode_texture(data);
    require(legacy_beam ? decoded.width == 1024 && decoded.height == 256 :
                          decoded.width <= 1024 && decoded.height <= 1024, "Unexpected sword texture dimensions");
    bytes += decoded.rgba.size();
    require(!campaign || bytes <= (768ull << 20), "Campaign texture budget exceeded by trail");
    scene.images.push_back(std::move(decoded));
}

// The original geometry remains available for actors without a current
// physics bank. Only the joint indices differ for the second draw range.
void read_garments(Reader& in, Scene& scene, std::span<const std::uint32_t> starts) {
    const auto& models = mission::kGarments;
    const auto garments = in.get<std::uint32_t>();
    require(garments <= std::size(models), "Too many physical garments");
    if (!garments) return;
    scene.unit_matrices += mission::kClothMatrices;
    std::array<bool, std::size(mission::kGarments)> seen{};
    auto& types = scene.profile.types;
    for (std::uint32_t n = 0; n != garments; ++n) {
        const auto kind = in.get<std::uint32_t>();
        auto type = std::ranges::find(types, kind, &mission::UnitSpec::kind);
        require(type != types.end(), "Garment has no owner type");
        auto& wardrobe = scene.wardrobes[type - types.begin()];
        auto& spec = type->garments.emplace_back();
        const auto piece = spec.piece = in.get<std::uint32_t>();
        spec.variant = in.get<std::uint32_t>();
        spec.model = asset_name(in, ".BM");
        spec.skin = asset_name(in, ".SKIN");
        const auto joints = in.get<std::uint32_t>();
        const auto parts = in.get<std::uint32_t>();
        const auto skin = mission::name_of(spec.skin);
        const auto model = mission::name_of(spec.model);
        const auto* known = std::ranges::find(models, skin, &mission::GarmentLayout::skin);
        require(known != std::end(models) && !seen[known - models] && kind == known->kind &&
                joints == known->joints && model.substr(0, model.size() - 3) == skin.substr(0, skin.size() - 5) &&
                piece && piece < wardrobe.pieces.size() && piece < wardrobe.cloth.size() &&
                !spec.variant && wardrobe.pieces[piece].size() == 1 &&
                !wardrobe.cloth[piece] && parts == 2, "Invalid physical garment binding");
        seen[known - models] = true;
        for (std::uint32_t j = 0; j != joints; ++j) {
            const auto name = asset_key(in);
            require(std::ranges::find(spec.joints, name) == spec.joints.end(), "Invalid physical joint order");
            spec.joints.push_back(name);
        }
        const auto source = wardrobe.pieces[piece].front() + 1u;
        const auto physical = wardrobe.cloth[piece] = ++scene.crowd_count;
        require(std::ranges::count(scene.batches, source, &Batch::crowd) == parts,
                "Incomplete garment geometry");
        std::uint32_t next = 0;
        for (std::uint32_t part = 0; part != parts; ++part) {
            const auto index = in.get<std::uint32_t>();
            const auto count = in.get<std::uint32_t>();
            require(index >= next && index + 1ull < starts.size() && count && count <= 8192 &&
                    starts[index + 1] - starts[index] == count, "Invalid garment vertex range");
            next = index + 1;
            auto batch = scene.batches[index];
            require(batch.kind == Kind::actor && batch.crowd == source && !batch.fade_crowd &&
                    scene.vertices.size() + count <= 4000000 &&
                    scene.indices.size() + batch.index_count <= 12000000,
                    "Invalid garment geometry or size");
            const auto base = static_cast<std::uint32_t>(scene.vertices.size());
            for (std::uint32_t vertex = 0; vertex != count; ++vertex) {
                auto copy = scene.vertices[starts[index] + vertex];
                in.read(copy.joints, sizeof(copy.joints));
                require(std::ranges::max(copy.joints) < joints, "Invalid garment palette index");
                scene.vertices.push_back(copy);
            }
            const auto triangle = batch.first_index;
            batch.first_index = static_cast<std::uint32_t>(scene.indices.size());
            for (std::uint32_t j = 0; j != batch.index_count; ++j)
                scene.indices.push_back(base + (scene.indices[triangle + j] - starts[index]));
            batch.crowd = physical;
            scene.batches.push_back(batch);
        }
    }
}

// The normal particle materials share the same four vertices.
void read_particles(const std::filesystem::path& path, Scene& scene, const Batch& quad, std::size_t& bytes) {
    Reader in(path);
    const auto magic = in.get<std::array<char, 8>>();
    const auto textures = in.get<std::uint32_t>();
    const auto families = in.get<std::uint32_t>();
    constexpr auto fixed = mission::kParticleAtlas.size();
    const std::string_view version(magic.data(), magic.size());
    const bool history = version == "N3FX0004";
    const bool meshes = history || version == "N3FX0003";
    // In the order of Scene::screen_textures.
    constexpr std::array<std::string_view, 3> screen_names{"WAVES", "TYWAVE", "NOISE"};
    require((meshes || version == "N3FX0002") &&
            textures >= fixed && textures <= mission::kParticleTextures &&
            families && families <= mission::kParticleFamilies, "Unsupported particle catalog");
    auto& catalog = scene.profile.particles;
    catalog.textures.reserve(textures);
    catalog.families.reserve(families);
    const auto texture = [&](const mission::Name& name, std::vector<mission::ParticleTexture>& out) {
        const auto size = in.get<std::uint32_t>();
        require(size > 4096 && size <= (8u << 20), "Invalid particle texture size");
        in.check(size);
        std::vector<std::uint8_t> data(size);
        in.read(data.data(), size);
        const auto format = static_cast<std::uint16_t>(data[31] & 63);
        auto image = decode_particle_texture(data);
        bytes += image.rgba.size();
        require(image.layers == 1 && bytes <= (768ull << 20), "Invalid effect texture or texture budget");
        out.push_back({name, static_cast<std::uint16_t>(image.width),
                       static_cast<std::uint16_t>(image.height),
                       static_cast<std::uint16_t>(image.depth), format, image.volume});
        scene.images.push_back(std::move(image));
    };
    scene.instances.resize(std::max<std::size_t>(scene.instances.size(), max_quads));
    for (std::uint32_t i = 0; i < textures; ++i) {
        const auto name = asset_key(in);
        require(std::ranges::find(catalog.textures, name, &mission::ParticleTexture::name) == catalog.textures.end()
                && (i <= fixed || catalog.textures.back().name < name), "Particle texture index is ambiguous");
        const auto index = static_cast<std::uint32_t>(scene.images.size());
        texture(name, catalog.textures);
        const auto screen = std::ranges::find(screen_names, mission::name_of(name));
        if (screen != screen_names.end() && !catalog.textures.back().volume)
            scene.screen_textures[screen - screen_names.begin()] = index;
        if (i < fixed) {
            const auto& slot = mission::kParticleAtlas[i];
            const auto& image = catalog.textures.back();
            require(!image.volume && image.format == slot.format && image.width == slot.side && image.height == slot.side,
                    "Unexpected particle texture layout");
        }
        Batch draw{Kind::particle, quad.first_index, 6, 0, max_quads, {}};
        draw.textures.fill(index);
        scene.batches.push_back(draw);
    }
    for (std::uint32_t i = 0; i < families; ++i) {
        const auto name = asset_key(in, ".BPF");
        const auto count = in.get<std::uint32_t>();
        require((!i || catalog.families.back().name < name) && count && count <= mission::kParticleChildren,
                "Invalid particle descriptor table");
        auto& family = catalog.families.emplace_back();
        family.name = name;
        family.slots.resize(count);
        in.read(family.slots.data(), count * sizeof(family.slots.front()));
        bool used = false;
        static_assert(mission::kParticleChildren <= 64);
        for (std::uint32_t child = 0; child != count; ++child) {
            auto& slot = family.slots[child];
            // Missing is 0xffff, including the history bit. Older formats
            // must still reject high slot numbers instead of masking them.
            if (slot == mission::kMissingTexture) continue;
            if (history && (slot & 0x8000u)) {
                family.history_mask |= std::uint64_t{1} << child;
                slot &= 0x7fffu;
            }
            require(slot < textures, "Particle texture index outside catalog");
            used = true;
        }
        require(used, "Empty particle descriptor");
    }
    if (meshes) {
        const auto [images, geometries, models] = in.get<std::array<std::uint32_t, 3>>();
        require(images && images <= 128 && geometries && geometries <= 128 &&
                models && models <= 192, "Unsupported effect mesh table");
        const auto base = static_cast<std::uint32_t>(scene.images.size());
        for (unsigned i = 0; i != images; ++i) {
            const auto name = asset_key(in);
            require(!i || catalog.mesh_textures.back().name < name, "Ambiguous mesh texture");
            texture(name, catalog.mesh_textures);
            const auto& entry = catalog.mesh_textures.back();
            require(!entry.volume && entry.depth == 1 && (entry.format == 18 || entry.format == 20),
                    "Unsupported effect mesh texture");
        }

        struct Geometry {
            std::uint32_t first, vertices, indices;
        };
        std::vector<Geometry> table;
        for (unsigned i = 0; i != geometries; ++i) {
            const auto [vertices, indices] = in.get<std::array<std::uint32_t, 2>>();
            require(vertices && vertices <= 8192 && indices && indices <= 65535 && !(indices % 3) &&
                    scene.vertices.size() + vertices <= 4000000 && scene.indices.size() + indices <= 12000000,
                    "Effect mesh size outside limits");
            const auto first = static_cast<std::uint32_t>(scene.vertices.size());
            table.push_back({static_cast<std::uint32_t>(scene.indices.size()), vertices, indices});
            for (unsigned j = 0; j != vertices; ++j) {
                auto& v = scene.vertices.emplace_back();
                in.read(&v, offsetof(Vertex, joints));
                require(finite(v.position) && finite(v.normal) && finite(v.uv) &&
                        std::abs(v.uv[0]) <= 65504.f && std::abs(v.uv[1]) <= 65504.f &&
                        v.diffuse == UINT32_MAX && !v.emissive, "Invalid effect mesh vertex");
            }
            for (unsigned j = 0; j != indices; ++j) {
                const auto index = in.get<std::uint32_t>();
                require(index < vertices, "Invalid effect mesh triangle");
                scene.indices.push_back(first + index);
            }
        }
        const auto order = [](const mission::EffectModel& m) {
            return std::tie(m.skin, m.model, m.part);
        };
        for (unsigned i = 0; i != models; ++i) {
            mission::EffectModel model;
            model.skin = asset_key(in, ".SKIN");
            model.model = asset_key(in, ".BM");
            model.part = in.get<std::uint32_t>();
            const auto geometry = in.get<std::uint32_t>();
            model.texture = in.get<std::uint32_t>();
            require(geometry < geometries && model.texture < images && model.part < 256 &&
                    (!i || order(catalog.meshes.back()) < order(model)), "Invalid effect mesh binding");
            const auto& layout = table[geometry];
            model.vertices = layout.vertices;
            model.indices = layout.indices;
            catalog.meshes.push_back(model);
            Batch batch{Kind::effect, layout.first, model.indices, 0, mission::kMaxEffectInstances, {}};
            batch.textures.fill(base + model.texture);
            scene.batches.push_back(batch);
        }
    }
    require(in.empty(), "Trailing particle data");
    scene.particle_pack = true;
}

void read_blade(Reader& in, Blade& blade) {
    for (auto* anchor : {&blade.base, &blade.tip}) {
        in.read(anchor->data(), 3 * sizeof(float));
        (*anchor)[3] = 1;
        require(finite(*anchor) && std::ranges::all_of(*anchor, [](float v){ return std::abs(v) < 2000; }),
                "Invalid sword marker");
    }
    const auto length = std::hypot(blade.tip[0] - blade.base[0], blade.tip[1] - blade.base[1],
                                   blade.tip[2] - blade.base[2]);
    require(length > 1 && length < 1000, "Invalid pair of blade anchors");
}

void read_weapon_trails(const std::filesystem::path& directory, Scene& scene, const Batch& quad,
                        std::size_t& texture_bytes) {
    const auto& player = scene.profile.player;
    if (player.type != 1001 && player.type != 1003 && player.type != 1005 && player.type != 1006)
        return;
    Reader in(directory / (std::to_string(player.type) + ".n3trail"));
    const auto magic = in.get<std::array<char, 8>>();
    const std::string_view version(magic.data(), magic.size());
    const auto catalog = mission::detail::CampaignTrailTextures(player.type);
    const bool fourth = version == "N3VKT004";
    require((version == "N3VKT003" || (fourth && !catalog.back().empty())) &&
            in.get<std::uint32_t>() == player.type &&
            in.get<std::uint32_t>() == player.weapons.size(), "Campaign trail profile mismatch");
    auto effect = trail_quad(scene, quad, true);
    for (std::size_t i = 0; i < (fourth ? 4u : 3u); ++i) {
        scene.trail.materials[i] = asset_name(in, ".36T");
        const auto name = mission::name_of(scene.trail.materials[i]);
        require(name.substr(0, name.size() - 4) == catalog[i].substr(0, catalog[i].size() - 4),
                "Campaign trail material mismatch");
        effect.textures[i] = static_cast<std::uint32_t>(scene.images.size());
        trail_texture(in, scene, texture_bytes, true, false);
    }
    for (const auto& name : player.weapons) {
        require(asset_name(in, ".BM") == name, "Campaign trail weapon mismatch");
        const auto count = in.get<std::uint32_t>();
        const bool unmarked = player.type == 1006 && mission::name_of(name).starts_with("C_DP_GB1_W");
        require(count == (unmarked ? 0u : player.type == 1005 ? 2u : 1u), "Unexpected blade count");
        auto& blades = scene.trail.markers.emplace_back();
        for (std::uint32_t p = 0; p < count; ++p) read_blade(in, blades[p]);
    }
    require(in.empty(), "Trailing data after campaign trail");
    scene.batches.push_back(effect);
}

void read_trail(const std::filesystem::path& path, Scene& scene, const Batch& quad,
                bool campaign, std::size_t& texture_bytes) {
    Reader in(path);
    const auto magic = in.get<std::array<char, 8>>();
    require(std::string_view(magic.data(), magic.size()) == "N3VKT005", "Invalid sword trail file");
    Mat4 placement{};
    unsigned pieces = 0;
    for (auto& batch : scene.batches) {
        if (!sword_piece(scene, batch)) continue;
        batch.weapon = 3;
        placement = scene.instances[batch.first_instance];
        ++pieces;
    }
    require(pieces == 2, "Missing original sword");
    auto effect = trail_quad(scene, quad, campaign);
    for (unsigned i = 0; i < 3; ++i) {
        effect.textures[i] = static_cast<std::uint32_t>(scene.images.size());
        trail_texture(in, scene, texture_bytes, campaign, true);
    }
    unsigned weapon = 0;
    for (auto& blade : scene.trail.blades) {
        read_blade(in, blade);
        if (++weapon == 3) continue;
        const auto base = static_cast<std::uint32_t>(scene.images.size());
        trail_texture(in, scene, texture_bytes, campaign, false);
        trail_texture(in, scene, texture_bytes, campaign, false);
        for (int i = 0; i != 2; ++i) {
            const auto joint = read_batch(in, scene, base);
            auto& batch = scene.batches.back();
            require(sword_piece(scene, batch) && (!campaign || joint < scene.rigs.front().size),
                    "Sword outside hand socket or player rig");
            scene.instances[batch.first_instance] = placement;
            batch.weapon = weapon;
            // Only a campaign map brings the two reflection cubes.
            constexpr std::array cubes{true, true};
            read_material(in, scene, batch, cubes);
        }
    }
    require(in.empty(), "Trailing data after swords");
    scene.batches.push_back(effect);
}

}  // namespace

float Ground::at(float x, float z) const {
    const float u = std::clamp(x / step, 0.f, float(width)), v = std::clamp(z / step, 0.f, float(height));
    const auto column = std::min(static_cast<std::uint32_t>(u), width - 1);
    const auto row = std::min(static_cast<std::uint32_t>(v), height - 1);
    const float dx = u - float(column), dz = v - float(row);
    const float a = vertex(column, row), d = vertex(column + 1, row + 1);
    return dx >= dz ? a * (1.f - dx) + vertex(column + 1, row) * (dx - dz) + d * dz
                    : a * (1.f - dz) + vertex(column, row + 1) * (dz - dx) + d * dx;
}

std::optional<std::uint32_t> particle_texture(const Scene& scene, std::string_view name) {
    name = name.substr(name.find_last_of("/\\") + 1);
    name = name.substr(0, name.rfind('.'));
    mission::Name key{};
    if (name.empty() || name.size() >= key.size()) return std::nullopt;
    std::ranges::transform(name, key.begin(), [](char c) { return c >= 'a' && c <= 'z' ? char(c - 32) : c; });
    // The fixed slots come first and the rest are in name order.
    const auto textures = std::span(scene.profile.particles.textures);
    const auto rest = textures.subspan(std::min(mission::kParticleAtlas.size(), textures.size()));
    if (const auto at = std::ranges::lower_bound(rest, key, {}, &mission::ParticleTexture::name);
        at != rest.end() && at->name == key)
        return static_cast<std::uint32_t>(textures.size() - rest.size() + (at - rest.begin()));
    const auto fixed = textures.first(textures.size() - rest.size());
    const auto at = std::ranges::find(fixed, key, &mission::ParticleTexture::name);
    if (at == fixed.end()) return std::nullopt;
    return static_cast<std::uint32_t>(at - fixed.begin());
}

bool campaign_scene(const std::filesystem::path& path) {
    Reader in(path, true);
    const auto magic = in.get<std::array<char, 8>>();
    return std::string_view(magic.data(), magic.size()) == campaign_version;
}

Scene load_scene(const std::filesystem::path& path, bool live) {
    Reader in(path, true);
    const auto magic = in.get<std::array<char, 8>>();
    const std::string_view version(magic.data(), magic.size());
    // V4 is the scene of the standalone viewer. Campaign packs are always
    // rebuilt with the program, so that only their current version is read.
    const bool campaign = version == campaign_version;
    require(campaign || version == "N3VKS004", "Unsupported scene format");
    require(!campaign || live, "Campaign scenes require the live renderer");
    const auto images = in.get<std::uint32_t>();
    const auto batches = in.get<std::uint32_t>();
    const auto grass = in.get<std::uint32_t>();
    const auto atlas = in.get<std::uint32_t>();
    const auto rigs = in.get<std::uint32_t>();
    Scene scene;
    scene.bone_count = in.get<std::uint32_t>();
    scene.sample_rate = in.get<std::uint32_t>();
    scene.origin = in.get<Vec4>();
    scene.sun = in.get<Vec4>();
    require(images && images <= 1024 && batches && batches <= 4096 && atlas < images &&
            (campaign || grass) && grass <= 1000000 && rigs && rigs <= 32 && scene.sample_rate &&
            scene.sample_rate <= 480 && scene.bone_count && scene.bone_count <= (campaign ? max_bones : 512) &&
            finite(scene.origin) && finite(scene.sun), "Invalid scene header");
    std::size_t texture_bytes = 0;
    std::vector<std::uint8_t> texture_formats;
    if (campaign) texture_formats.reserve(images);
    for (std::uint32_t i = 0; i < images; ++i) {
        const auto size = in.get<std::uint32_t>();
        require(size >= 4096 && size <= (32u << 20), "Invalid texture record");
        in.check(size);
        std::vector<std::uint8_t> bytes(size);
        in.read(bytes.data(), size);
        auto image = decode_texture(bytes, campaign);
        // Low six bits of fetch word 1, stored big-endian at offset 28.
        if (campaign) texture_formats.push_back(static_cast<std::uint8_t>(bytes[31] & 63));
        texture_bytes += image.rgba.size();
        require(texture_bytes <= (768ull << 20), "Texture budget exceeded");
        scene.images.push_back(std::move(image));
    }
    scene.vertices.reserve(400000);
    scene.indices.reserve(1200000);
    scene.instances.reserve(grass + 4096);
    std::vector<std::uint32_t> largest;
    largest.reserve(batches);
    std::vector<std::uint32_t> vertex_starts;
    if (campaign) vertex_starts.reserve(batches + 1);
    for (std::uint32_t i = 0; i < batches; ++i) {
        if (campaign) vertex_starts.push_back(static_cast<std::uint32_t>(scene.vertices.size()));
        largest.push_back(read_batch(in, scene, 0, campaign));
    }
    if (campaign) vertex_starts.push_back(static_cast<std::uint32_t>(scene.vertices.size()));
    const auto quad = read_grass(in, scene, grass, atlas);
    std::uint32_t total = 0;
    for (std::uint32_t i = 0; i < rigs; ++i) {
        auto& rig = scene.rigs.emplace_back();
        rig.size = in.get<std::uint32_t>();
        rig.frames = in.get<std::uint32_t>();
        rig.phases = in.get<std::uint32_t>();
        require(rig.size && rig.size <= 512 && rig.phases &&
                rig.phases <= (campaign ? 1u : 16u) && rig.frames && rig.frames <= 4096 &&
                total + rig.size * rig.phases <= scene.bone_count, "Invalid skeleton or pose count");
        rig.base = total;
        total += rig.size * rig.phases;
        const auto poses = std::size_t{rig.frames} * rig.size;
        in.check(poses * sizeof(Mat4));
        rig.poses.resize(poses);
        in.read(rig.poses.data(), poses * sizeof(Mat4));
        for (const auto& pose : rig.poses) require(finite(pose), "Invalid pose");
    }
    require(total == scene.bone_count && (campaign || scene.rigs.front().size == 178), "Invalid frame layout");
    if (campaign) {
        const auto first_model = read_campaign_profile(in, scene, largest);
        read_skin_names(in, scene);
        read_props(in, scene);
        read_materials(in, scene, batches);
        read_veils(scene);
        read_garments(in, scene, vertex_starts);
        read_scene_models(in, scene, largest, vertex_starts, first_model);
        pair_unit_ranges(scene);
        for (const auto& batch : scene.batches) {
            if (batch.kind == Kind::waterglass || batch.kind == Kind::ryvius || batch.kind == Kind::orb) continue;
            require((batch.kind != Kind::prop && batch.kind != Kind::actor) ||
                    batch.finish != Finish::standard, "Mesh without a material");
            for (auto index : batch.textures)
                require(scene.images[index].layers == 1 && scene.images[index].depth == 1,
                        "Non-2D texture outside sphere material");
            if (batch.kind == Kind::prop) {
                const auto& maps = batch.textures;
                require(batch.specular_power > 0.f || maps[1] == maps[0], "Unexpected prop mask");
                if (maps[2] != maps[0])
                    require(maps[2] != maps[1] && texture_formats[maps[2]] == 18,
                            "Invalid BC1 prop normal map");
                require((maps[2] == maps[0] || bumped(batch.finish)) &&
                        std::ranges::all_of(std::span{maps}.subspan(3), [&](auto i) { return i == maps[0]; }),
                        "Unexpected prop texture slot");
            }
        }
    } else {
        plain_materials(scene);
        read_roster(in, scene, largest, live);
    }
    require(in.empty(), "Trailing scene data");
    if (campaign && scene.profile.player.type == 1002) {
        const auto effect = path.parent_path() / "inphyy.n3trail";
        require(std::filesystem::exists(effect), "Missing inphyy.n3trail alongside campaign scene");
        read_trail(effect, scene, quad, true, texture_bytes);
    } else if (campaign) {
        read_weapon_trails(path.parent_path(), scene, quad, texture_bytes);
    } else if (live) {
        auto effect = path;
        if (std::filesystem::exists(effect.replace_extension(".n3trail"))) {
            read_trail(effect, scene, quad, false, texture_bytes);
        }
    }
    if (campaign)
        read_particles(path.parent_path() / "particles.n3fx", scene, quad, texture_bytes);
    share_light_map(scene);
    if (campaign) read_ground(scene);
    // The common fragment shader needs two valid cube views, even on a V4
    // scene, where no material samples them.
    for (auto& cube : scene.environment_cubes) {
        if (scene.images[cube].layers == 6) continue;
        const auto any = std::ranges::find(scene.images, 6u, &Image::layers);
        cube = static_cast<std::uint32_t>(any - scene.images.begin());
        if (any == scene.images.end())
            scene.images.push_back(Image{1, 1, std::vector<std::uint8_t>(24), 6});
    }
    // Image zero belongs to the scene file, so here it marks a missing texture.
    if (std::ranges::find(scene.screen_textures, 0u) != scene.screen_textures.end()) {
        std::ranges::replace(scene.screen_textures, 0u, static_cast<std::uint32_t>(scene.images.size()));
        scene.images.push_back(Image{1, 1, std::vector<std::uint8_t>(4, 128)});
    }
    return scene;
}

}  // namespace n3::vk_scene
