#pragma once

#include "fps60/mission_stream.h"
#include "fps60/timeline.h"
#include "extra_draws.h"
#include "extras.h"
#include "motion.h"

namespace n3::vk_scene {

// The camera and the visit that own the displayed bank.
struct Take {
    std::uint64_t shot{}, camera{};
    std::uint32_t session{}, generation{};
    bool operator==(const Take&) const = default;
};

// Metrics refer to the two simulation states actually used by this picture.
struct Picture {
    std::uint64_t time_ns{}, source_ns{};
    std::uint32_t serial{}, fraction_ns{}, actors{}, posed{}, moving{}, late{};
    double seconds{};
    std::uint32_t discrete{};  // Exact pose at a cut. Count repeated instants only once.
    std::uint32_t emission_state{}, particle_mask{}, skipped_quads{}, volume_quads{};
    mission::EmitterDiagnostics emissions{};
    std::uint64_t emission_ns{};
    std::uint32_t emission_serial{}, emission_phase_ns{};
    std::uint32_t garments{};
    std::uint32_t mesh_candidates{}, mesh_submitted{}, mesh_rejected{}, mesh_skipped{};
    std::uint64_t mesh_reasons{};
    std::uint32_t mesh_first_polygon{}, mesh_raster_seen{};
    std::array<std::uint32_t, 5> mesh_state{};
    std::uint32_t mesh_opaque{};  // Drawn without blending, among the opaque scenery.
    std::uint32_t omitted{};  // Actors of the bank that could not be drawn.
    // Pieces of the live scenery, and models of an engine cutscene.
    struct Extras {
        std::uint32_t drawn{}, moving{}, fading{}, omitted{};
    } props{}, cinema{};
    ExtraCounts elements{};  // Marks on the ground, ribbons, sprites, shafts, stones, clouds, liquids, arrow and flare.
    std::uint32_t veiled{};  // Pieces of the fixed scenery that fade in front of the player.
    std::uint32_t cinema_activation{};
    std::int32_t cinema_frame{-1};
    Take take{};
    std::uint64_t take_ns{};  // Producer time of the displayed bank.
};

// Why a paint has no new image. Within a session none of them gives up the
// scene: the presenter repeats the last one.
enum class SampleResult : std::uint32_t {
    ok,
    inactive,  // No world of the open session.
    stalled,   // The update thread is late or paused, and its last bank is on screen.
    pose,      // No usable camera.
    // Decided by the presenter.
    shot,      // The UI of a new shot is still being drawn.
    retry,     // Waiting after a failed draw.
    failed,
    loading,   // The renderer of this map is not resident.
    format     // A surface that would encode the colors twice.
};

class Battle {
public:
    explicit Battle(const Scene& scene);
    SampleResult build(mission::Stream& stream, std::uint64_t now_ns, Frame& frame, Picture& picture);
    // The last build() was recorded, or that image never reached the GPU.
    void drawn() noexcept { drawn_ns_ = visual_; }
    void lost() noexcept { drawn_ns_ = 0; }
    // Of the last build(). It borrows its bank until the next one.
    const Extras& extras() const noexcept { return extras_; }
    std::string lost_elements(std::uint64_t causes) const { return extra_draws_.causes(causes); }
private:
    struct Swing {
        mission::TrailSignal signal{};
        Mat4 grip[2]{}, root[2]{};
        const Blade* blade{};
        std::uint32_t serial{}, first_serial{};
        float begin{}, end{}, first_fraction{};
    };
    struct TrailChannel {
        std::array<Swing, trail_steps> history{};
        bool active{};
        void clear();
        void push(const Swing& next);
    };
    struct Placement {
        std::uint32_t range, idle_base, root;
        float opacity;  // Zero selects the ordinary opaque draw.
        bool shadowless{};
    };
    // A piece of the live scenery that moves or fades between two banks.
    struct PropMove {
        std::uint32_t slot;
        Mat4 from, to;
        std::array<float, 2> opacity;  // Zero in the opaque range.
    };
    struct PropDraw {
        std::uint32_t range;
        bool shadow;
        std::uint32_t move;  // In prop_moves_, or kNone.
        Mat4 placement;
    };
    // One record per run, at most one per emitted quad. The frame borrows
    // these and units_ only until the command buffer has been recorded.
    std::array<ParticleRun, max_quads> particle_runs_{};
    std::array<EffectRun, mission::kMaxEffectInstances> effect_runs_{};
    void weather(const mission::WeatherBatch& batch, Frame& frame, Picture& pic);
    void effects(const mission::MeshEmissions& batch, Frame& frame, Picture& pic);
    void particles(const mission::Stream& stream, std::uint64_t now, Frame& frame, Picture& pic);
    void track_sword(const mission::World& a, const mission::World& b);
    void draw_sword(Frame& frame, const Picture& picture);
    void draw_trail(const TrailChannel& channel, Frame& frame, const Picture& picture);
    void assemble(const mission::World& a, const mission::World& b, std::uint32_t fraction_ns,
                  Frame& frame, Picture& picture);
    void assemble_campaign(const mission::World& a, const mission::World& b, const fps60::Turn& turn,
                           Frame& frame, Picture& picture);
    void plan_props(const mission::World& shown, const mission::World* next);
    void props(const mission::World& a, const mission::World& b, const fps60::Turn& turn, Picture& picture);
    std::size_t cinema(const mission::World& a, const mission::World& b, const fps60::Turn& turn,
                       std::size_t used, Picture& picture);
    std::size_t arrow(std::size_t used, Picture& picture);
    std::size_t sparks(std::size_t used, const Mat4& camera);
    bool write_actor(const mission::World& a, const mission::World& b, const mission::Member* p,
                     const mission::Member* q, const fps60::Turn& turn, float fraction, bool same,
                     std::uint32_t rig_index, std::size_t palette, Picture& picture);
    const Scene& scene_;
    Motion motion_;
    std::vector<std::vector<Mat4>> sockets_;
    std::vector<Mat4> units_;
    std::vector<Mat4> placements_;
    std::vector<InstanceRange> ranges_;
    std::vector<Placement> pending_;
    // The scenery is planned once per pair of banks, since most rows never move.
    // The placements are in range order. Only prop_moves_ change in between.
    std::pair<std::uint64_t, std::uint64_t> prop_pair_{};  // Times of the shown bank and the next one.
    std::vector<PropDraw> prop_draws_;
    std::vector<PropMove> prop_moves_;
    std::vector<Mat4> prop_placements_;
    std::vector<InstanceRange> prop_ranges_;
    std::vector<std::uint32_t> veiled_;
    Picture::Extras prop_counts_{};
    TrailChannel inphyy_swing_{};
    std::uint64_t origin_{}, newest_{}, phase_{}, pair_end_{}, visual_{};
    std::uint32_t session_{};
    std::uint64_t drawn_ns_{};  // Visual time of the image on screen.
    Extras extras_;
    ExtraDraws extra_draws_;
    std::vector<SparkRun> spark_runs_;  // Clouds with their matrices in units_.
};

}  // namespace n3::vk_scene
