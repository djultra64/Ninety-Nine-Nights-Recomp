// One device, one presenter, one window. U never
// touches Vulkan. Only the presenter records paint commands or submits work.
#include "battle.h"
#include "movie_scene.h"
#include "composite.h"
#include "renderer.h"
#include "scene_queue.h"
#include "scene_source.h"
#include "population.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_stdinc.h>
#else
#include <dlfcn.h>
#include <sys/stat.h>
#endif

namespace {
using namespace n3;
using namespace vk_scene;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

std::uint64_t now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

const char* environment(const char* name) {
#ifdef _WIN32
    return SDL_getenv(name);  // Windows environment strings are exposed as UTF-8 by SDL.
#else
    return std::getenv(name);
#endif
}

fs::path utf8_path(std::string_view path) {
#ifdef _WIN32
    return fs::path(std::u8string(path.begin(), path.end()));
#else
    return fs::path(path);
#endif
}

fs::path program_directory() {
#ifdef _WIN32
    const char* path = SDL_GetBasePath();
    if (!path) throw std::runtime_error("Cannot find the program directory");
    return utf8_path(path);
#else
    return fs::read_symlink("/proc/self/exe").parent_path();
#endif
}

std::FILE* new_trace_file(const fs::path& file) {
#ifdef _WIN32
    std::FILE* stream = nullptr;
    return ::_wfopen_s(&stream, file.c_str(), L"wx") == 0 ? stream : nullptr;
#else
    return std::fopen(file.c_str(), "wx");
#endif
}

mission::Stream stream;
constinit mission::OutputQuery query_output = nullptr;
std::atomic<bool> ready{false};

// No logging in the player profile. These bounded CSVs are opt-in and
// have distinct owners (U and the presenter). Do not trace from a GPU callback.
struct Trace {
    std::FILE* updates{};
    std::FILE* frames{};
    std::FILE* skips{};
    // The same for both files. A frame needs the row of its source, so the
    // presenter also stops when U does.
    static constexpr unsigned limit = 43200;
    std::atomic<unsigned> count{};
    unsigned pictures{}, skipped{};
    // Consecutive paints without a new image for one reason make one row, so
    // that a long pause cannot fill the file.
    struct Gap {
        std::uint64_t first{}, last{}, swap{};
        std::uint32_t reason{}, held{}, paints{}, status{}, vetoes{}, format{};
    } gap;

    void open() {
        const char* path = environment("N3_VK_REPORT");
        if (!path || !*path) return;
        const auto directory = utf8_path(path);
        if (!directory.is_absolute()) return;
#ifdef _WIN32
        std::error_code error;
        if (!fs::create_directory(directory, error)) return;
#else
        if (::mkdir(directory.c_str(), 0700)) return;
#endif
        updates = new_trace_file(directory / "updates.csv");
        frames = new_trace_file(directory / "frames.csv");
        skips = new_trace_file(directory / "skips.csv");
        if (skips) std::fputs("sample_ns,reason,hud_status,hud_swap,hud_vetoes,format,held,paints,last_ns\n", skips);
        if (updates) std::fputs(
            "start_ns,finish_ns,serial,simulation,status,player,roster,groups,squads,foreign,"
            "rejected,ambiguous,actors,roots,outside,dead,identified,unreadable,no_step,"
            "unsupported,gone,wrong_kind,bad_object,bad_skeleton,short_palette,not_finite,changed,"
            "swords,enemies,archers,leader,posed_swords,posed_enemies,posed_archers,posed_leader,"
            "mode,state,phase_flags,hero_flags,active,active_no_root,fault_group,fault_slot,"
            "fault_kind,fault_class,fault_joints,guard_1,guard_25,trail_status,trail_flags,clip,"
            "cursor,trail_life,weapon,trail_kind,map,protagonist,equipment_mask,cloth_mask,"
            "scripted,alternatives,matched,wrecks,shots,shot_gaps,water_bombs,ryvius,ryvius_gaps,throws,removed,pickup_gaps,visit,light_bank,lights,highlights,distant_parts,"
            "attachment_bank,attachment_writes,attachment_rejects,held_roots,second_jobs,job_poses,job_types,job_bodies,job_weapons,fault_job,clip_valid,clip_category,clip_variant,garment_slots,garment_poses,garment_hidden,link_fx_adds,link_fx_removes,link_blocked_kind,link_block,link_seen,link_fault,link_pending,script_flags,script_camera,closed_serial,closed_bank,sword_seen,sword_appended,sword_rejected,sword_fault,sword_material_mask,sword_deferred,sword_published,garment_unposed,presence,camera_source,camera_cue,camera_trigger,camera_action,"
            "session,player_held,equipment_held,camera_held,units_omitted,units_held,units_rest,roster_held,"
            "screen_effects,screen_omitted,screen_blur,screen_depth_blur,"
            "focus_distance,focus_near,focus_far,focus_near_step,focus_far_step,cinema_actors,"
            "cinema_parts,cinema_held,cinema_omitted,cinema_unknown,cinema_unposed,cinema_joints,cinema_missing,"
            "props_broken,props_fading,props_moving,props_held,prop_poses,"
            "ground_rings,ground_targets,ground_faults,target_arrow,line_trails,line_points,line_dropped,line_faults,"
            "sprites,light_shafts,lens_flare,stone_fields,spark_clouds,extra_faults,effect_classes_unknown,"
            "blade_trails,blade_points,blade_faults,liquids,drops,missing_drops\n",
            updates);
        if (frames) std::fputs(
            "sample_ns,recorded_ns,present_ns,result,source_ns,serial,fraction_ns,actors,posed,"
            "moving,late,seconds,camera_changed,player_changed,x,y,z,yaw,width,height,hud,"
            "hud_status,hud_swap,hud_vetoes,ramp,strips,weapon,discrete,draw_width,draw_height,"
            "map,protagonist,placements,alternate_sky,visit,roster_ns,formations,arrivals,departures,"
            "joined,left,first_group,fx_state,fx_calls,fx_family,fx_child,fx_indexer,fx_emitted,"
            "fx_excluded,fx_fault,fx_drawn,fx_accepted,fx_dropped,fx_skipped,fx_quads,fx_runs,"
            "fx_mask,fx_vs,fx_ps,fx_ages,fx_depth,fx_blend,fx_control,fx_mask_rgba,fx_ref,"
            "fx_cull,fx_mode,fx_sampler,fx_untagged,fx_lost,fx_reject,fx_fetch,fx_dimensions,fx_format,fx_identity,fx_begin,fx_seen,fx_ns,fx_serial,fx_phase_ns,"
            "fx_plain,fx_cyclic,fx_fade,fx_cyclic_fade,fx_volumes,fx_dimension_flags,fx_cpu_attempts,fx_cpu_commits,fx_cpu_elements,fx_depth_flags,garments,mesh_candidates,mesh_submitted,mesh_rejected,mesh_skipped,mesh_reasons,mesh_count,mesh_runs,blend_unknown,blend_mismatch,blend_seen_211,blend_seen_241,blend_seen_205,blend_seen_245,blend_seen_441,blend_used_211,blend_used_241,blend_used_205,blend_used_245,blend_used_441,fx44_prepared,fx44_normalized,fx44_projection,fx44_view_mismatch,fx44_view_xyz,fx44_view_w,fx44_determinant,fx44_other,history_requested,history_committed,history_quads,history_unsupported,history_binding,history_sampler,history_copied,history_drawn,history_skipped,history_faults,history_world_candidates,history_world_submitted,history_copy_format,history_samples,history_width,history_height,history_pitch,history_format,history_endian,history_dimension,history_swizzle,history_component_flags,history_clamp_u,history_clamp_v,history_mag_filter,history_min_filter,history_mip_filter,history_anisotropy,history_lod_min,history_lod_max,history_packed_mips,mesh_first_polygon,mesh_raster_seen,fx_quad_limit,fx_material_limit,fx_fade_limit,fx_peak_range,fx_overflows,player,history_foreign_site,history_foreign_step,weather_rain,weather_snow,weather_fog,weather_submitted,weather_rejected,weather_reasons,weather_vs,weather_ps,weather_control,weather_blend,weather_depth,weather_sampler,weather_raster,weather_alpha_ref,weather_entries,weather_recognized,weather_attributes,weather_planes,weather_accepted,weather_drawn,weather_rain_fault,weather_snow_fault,weather_fog_fault,weather_runs,mesh_state_blend,mesh_state_fetch0,mesh_state_fetch3,mesh_state_fetch4,mesh_state_fetch5,"
            "actors_omitted,screen_effects,screen_blur,screen_clock,bloom_scene,bloom_glow,bloom_highlight,bloom_threshold,"
            "props_drawn,props_moving,props_fading,props_omitted,"
            "cinema_drawn,cinema_moving,cinema_fading,cinema_omitted,cinema_activation,cinema_frame,"
            "props_veiled,screen_passes,focus,gpu_scene_ns,gpu_output_ns,gpu_age,"
            "light_marks_drawn,rings_drawn,target_arrow_drawn,ribbons_drawn,sprites_drawn,shafts_drawn,"
            "stones_drawn,flare_drawn,elements_dropped,blades_drawn,sparks_drawn,liquids_drawn,elements_lost,"
            "pitch,mesh_opaque\n", frames);
    }

    void observe(const mission::Observed& s) noexcept {
        if (!updates || count >= limit || (s.status == 1 && s.mode != 1 && !count)) return;
        const auto row = count + 1;
        std::fprintf(updates, "%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                     static_cast<unsigned long long>(s.start_ns),
                     static_cast<unsigned long long>(s.finish_ns),
                     s.serial, s.simulation, s.status, s.player, s.roster, s.groups, s.squads,
                     s.foreign, s.rejected, s.ambiguous, s.actors, s.roots, s.outside, s.dead);
        for (auto n : s.unit_status) std::fprintf(updates, ",%u", n);
        for (auto n : s.by_kind) std::fprintf(updates, ",%u", n);
        for (auto n : s.posed) std::fprintf(updates, ",%u", n);
        std::fprintf(updates, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.5f,%u,%u,%u", s.mode, s.state,
                     s.phase_flags, s.hero_flags, s.active, s.active_no_root, s.fault_group,
                     s.fault_slot, s.fault_kind, s.fault_class, s.fault_joints, s.guards[0],
                     s.guards[1], s.trail_status, s.trail_flags, s.clip, s.cursor, s.trail_life,
                     s.weapon, s.trail_kind);
        std::fprintf(updates, ",%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                     static_cast<unsigned long long>(s.map), s.protagonist, s.equipment_mask,
                     s.cloth_mask, s.scripted, s.alternatives, s.matched, s.wrecks, s.shots, s.shot_gaps,
                     s.water_bombs, s.ryvius, s.ryvius_gaps, s.throws, s.removed, s.pickup_gaps,
                     static_cast<unsigned long long>(s.status ? 0 : stream.session()),
                     s.light_bank, s.lights, s.highlights, s.distant_parts,
                     s.attachment_bank, s.attachment_writes, s.attachment_rejects, s.held_roots,
                     s.second_jobs, s.job_poses, s.job_types, s.job_bodies, s.job_weapons, s.fault_job,
                     s.clip_valid, s.clip_category, s.clip_variant,
                     s.garment_slots,
                     s.garment_poses,
                     s.garment_hidden,
                     s.link_fx_adds,
                     s.link_fx_removes,
                     s.link_blocked_kind,
                     s.link_block,
                     s.link_seen,
                     s.link_fault,
                     s.link_pending,
                     s.script_flags,
                     s.script_camera,
                     s.closed_serial,
                     s.closed_bank,
                     s.sword.seen,
                     s.sword.appended,
                     s.sword.rejected,
                     s.sword.fault,
                     s.sword.material_mask,
                     s.sword.deferred,
                     s.sword_published,
                     s.garment_unposed,
                     s.presence,
                     s.camera_source,
                     s.camera_cue,
                     s.camera_trigger,
                     s.camera_action);
        std::fprintf(updates, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%g,%g,%g,%g,%g,%u", stream.session(),
                     s.player_held, s.equipment_held, s.camera_held, s.units_omitted, s.units_held,
                     s.units_rest, s.roster_held, s.screen_effects, s.screen_omitted, s.screen_blur,
                     std::uint32_t{s.focus.on}, s.focus.distance, s.focus.near_edge, s.focus.far_edge,
                     s.focus.near_step, s.focus.far_step, s.cinema_actors);
        // The name comes from the game's own memory.
        auto missing = s.cinema_missing;
        missing.back() = 0;
        for (auto& c : missing)
            if (c && !(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z')) c = '_';
        std::fprintf(updates, ",%u,%u,%u,%u,%u,%u,%s,%u,%u,%u,%u,%u", s.cinema_parts, s.cinema_held,
                     s.cinema_omitted, s.cinema_unknown, s.cinema_unposed, s.cinema_joints, missing.data(),
                     s.props_broken, s.props_fading, s.props_moving, s.props_held, s.prop_poses);
        std::fprintf(updates, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%u,%u,%u,%u,%u\n", s.ground_rings, s.ground_targets,
                     s.ground_faults, s.target_arrow, s.line_trails, s.line_points, s.line_dropped, s.line_faults,
                     s.sprites, s.light_shafts, s.lens_flare, s.stone_fields, s.spark_clouds, s.extra_faults,
                     static_cast<unsigned long long>(s.effect_classes_unknown), s.blade_trails, s.blade_points,
                     s.blade_faults, s.liquids, s.drops, s.missing_drops);
        if (row == 1 || !(row % 16)) std::fflush(updates);
        count = row;
    }

    // Presenter. Every paint of an open session without a new image counts,
    // whether the last one was composed again or the guest output was shown.
    void miss(std::uint64_t now, SampleResult why, bool held, std::uint32_t status,
              std::uint64_t swap, std::uint32_t vetoes, VkFormat format) noexcept {
        if (!skips) return;
        const auto reason = static_cast<std::uint32_t>(why);
        if (gap.reason != reason || gap.held != held ||
            (why == SampleResult::shot && gap.paints &&
             (gap.swap != swap || gap.status != status || gap.vetoes != vetoes))) end_gap();
        if (!gap.paints) gap = {now, now, swap, reason, held, 0, status, vetoes, static_cast<std::uint32_t>(format)};
        gap.last = now;
        ++gap.paints;
    }

    void end_gap() noexcept {
        if (!gap.paints) return;
        if (skipped < 24000) {
            ++skipped;
            std::fprintf(skips, "%llu,%u,%u,%llu,%u,%u,%u,%u,%llu\n", static_cast<unsigned long long>(gap.first),
                         gap.reason, gap.status, static_cast<unsigned long long>(gap.swap), gap.vetoes,
                         gap.format, gap.held, gap.paints, static_cast<unsigned long long>(gap.last));
            std::fflush(skips);
        }
        gap = {};
    }

    ~Trace() {
        end_gap();
        if (updates) std::fclose(updates);
        if (frames) std::fclose(frames);
        if (skips) std::fclose(skips);
    }
};
Trace trace;

struct Loader {
#ifdef _WIN32
    HMODULE lib = ::LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ~Loader() { if (lib) ::FreeLibrary(lib); }
#else
    void* lib = ::dlopen("libvulkan.so.1", RTLD_LOCAL | RTLD_NOW);
    ~Loader() { if (lib) ::dlclose(lib); }
#endif
    PFN_vkGetInstanceProcAddr entry() const {
#ifdef _WIN32
        const auto symbol = lib ? ::GetProcAddress(lib, "vkGetInstanceProcAddr") : nullptr;
#else
        const auto symbol = lib ? ::dlsym(lib, "vkGetInstanceProcAddr") : nullptr;
#endif
        const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(symbol);
        if (!get) throw std::runtime_error("Vulkan loader unavailable");
        return get;
    }
};

// Data errors can repeat on every paint. Print enough to find the cause.
void report(const char* what) noexcept {
    static std::atomic<unsigned> lines{};
    if (lines.fetch_add(1, std::memory_order_relaxed) < 64) std::fprintf(stderr, "N3 Vulkan draw: %s\n", what);
}

void device_lost() noexcept {
    ready.store(false, std::memory_order_release);
    if (stream.campaign) stream.maps.close();
}

// The scene shader writes display-encoded colors.
bool encodes_srgb(VkFormat format) noexcept {
    return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// A layer can already be queued when the last cinematic bank is consumed.
// Let that layer pass and require a new, complete HUD before releasing the cut.
// Never infer readiness from the swap counter alone on an empty or vetoed layer.
constexpr bool gameplay_hud(bool leaving, bool layer, std::uint32_t status,
                            std::uint32_t vetoes, std::uint64_t first, std::uint64_t swap) {
    constexpr std::uint32_t ready_layer = 1; // hud::LayerStatus::kReady
    return leaving && layer && status == ready_layer && !vetoes && first &&
           swap > first && swap - first >= 2;
}
static_assert(!gameplay_hud(true, true, 1, 0, 5220, 5221));
static_assert( gameplay_hud(true, true, 1, 0, 5220, 5222));
static_assert(!gameplay_hud(true, false, 2, 0, 5220, 5222));
static_assert(!gameplay_hud(true, true, 1, 1, 5220, 5222));
static_assert(!gameplay_hud(false, true, 1, 0, 5220, 5222));

struct Runtime {
    Loader loader;
    BorrowedDevice lender;
    Scene scene;
    Renderer renderer;
    Composite composite;
    Battle battle;
    Picture picture{};
    Population population;
    Frame frame{};
    std::uint64_t recorded{}, retry_after{};
    unsigned failures{};
    std::uint32_t width{}, height{}, hud{}, hud_status{}, hud_vetoes{}, ramp{};
    std::uint64_t hud_swap{};
    // The renderer keeps its last image. It may be composed again only in the
    // session it was drawn for, and once the presenter has submitted it.
    std::uint32_t painted_session{};
    bool held{}, unsubmitted{};
    Take shown{}, waiting{};
    bool shown_cinema{};
    std::uint64_t first_cut_swap{};
    std::uint64_t waiting_ns{}, waiting_bank{}, waiting_swap{};
    Mat4 previous_camera{};
    bool recorded_pose{}, recorded_body{};
    std::array<Mat4, mission::kBody> previous_body{};

    Runtime(BorrowedDevice gpu, Scene&& data, const fs::path& shaders, mission::OutputSize size)
        : lender{loader.entry(), gpu.instance, gpu.physical, gpu.device, gpu.queue, gpu.queue_family, 3,
                 gpu.dispatch_context, gpu.dispatch, gpu.timed},
          scene(std::move(data)), renderer(lender, shaders, scene, size.width, size.height),
          composite(lender, shaders, renderer.output()), battle(scene) {
        lender.queue = VK_NULL_HANDLE;
        lender.dispatch_context = nullptr;
        lender.dispatch = nullptr;
        // The renderer has uploaded the geometry. Free the staging arrays,
        // retaining the rig, roster and batch metadata for live snapshots.
        scene.images = {};
        scene.indices.clear(); scene.indices.shrink_to_fit();
        scene.vertices.clear(); scene.vertices.shrink_to_fit();
        scene.instances.clear(); scene.instances.shrink_to_fit();
    }

    // The world of a new shot arrives before the UI that the game draws over
    // it. Keep the previous image until a swap made after that bank, so that
    // no bare world shows before its letterbox or its fade. Never wait long,
    // counted from the last image: quick cuts share one wait.
    bool awaits_ui(std::uint64_t now, std::uint64_t swap, bool layer,
                   std::uint32_t status, std::uint32_t vetoes) noexcept {
        constexpr std::uint64_t longest = 100'000'000, draw_delay = 45'000'000;
        // Nothing to keep before the first image. The presenter awaited its layer.
        if (picture.take == shown || painted_session != picture.take.session) return false;
        if (!waiting_ns || picture.take != waiting) {
            waiting = picture.take;
            waiting_bank = picture.take_ns;
            first_cut_swap = waiting_swap = swap;
        }
        if (!waiting_ns) waiting_ns = now;
        if (now - waiting_ns >= longest) return false;
        if (gameplay_hud(shown_cinema && picture.cinema_frame < 0, layer, status,
                         vetoes, first_cut_swap, swap)) return false;
        if (now < waiting_bank + draw_delay) waiting_swap = swap;
        return swap == waiting_swap;
    }

    // Renderer::record throws only before writing commands.
    SampleResult record(VkCommandBuffer commands, std::uint32_t slot, std::uint64_t now) {
        if (unsubmitted) {
            // The previous image never existed, so nothing may read it back.
            frame.history = {};
            frame.screen.count = 0;
        }
        try {
            try {
                renderer.record(commands, slot, frame);
            } catch (const VulkanError&) {
                throw;
            } catch (const std::exception& e) {
                // One bad effect must not cost the image. Leave all of them out.
                report(e.what());
                frame.particles = {};
                frame.particles_drawn = {};
                frame.effects_drawn = {};
                frame.marks_drawn = {};
                frame.extras_drawn = {};
                frame.sparks_drawn = {};
                frame.flare = 0;
                frame.weather_count = 0;
                frame.meta[2] = 0;
                picture.emission_state = picture.particle_mask = picture.volume_quads = 0;
                const auto& lost = picture.elements;
                picture.elements = {.arrow = lost.arrow, .dropped = lost.dropped + lost.listed() + lost.flare,
                                    .causes = lost.causes, .rejected = true};
                renderer.record(commands, slot, frame);
            }
            failures = 0;
            return SampleResult::ok;
        } catch (const VulkanError& e) {
            report(e.what());
            if (e.result == VK_ERROR_DEVICE_LOST) device_lost();
        } catch (const std::exception& e) {
            report(e.what());
        }
        // Between 25 and 200 ms with the last image, then a newer bank.
        retry_after = now + (mission::kStepNs << failures);
        failures = std::min(failures + 1, 3u);
        return SampleResult::failed;
    }

    bool prepare(VkCommandBuffer commands, std::uint32_t slot, VkRenderPass pass, VkFormat format,
                 VkImageView layer, const std::uint32_t* gamma, std::uint32_t status,
                 std::uint64_t swap, std::uint32_t vetoes) {
        const auto now = now_ns();
        const bool can_hold = painted_session && painted_session == stream.session();
        auto why = SampleResult::format;
        if (!encodes_srgb(format)) {
            why = now < retry_after ? SampleResult::retry : battle.build(stream, now, frame, picture);
            if (why == SampleResult::ok && awaits_ui(now, swap, layer != VK_NULL_HANDLE, status, vetoes))
                why = SampleResult::shot;
        }
        const auto miss = [&](bool composed) {
            trace.miss(now, why, composed, status, swap, vetoes, format);
            return composed;
        };
        if (why == SampleResult::format || (why != SampleResult::ok && !can_hold)) return miss(false);
        // A doubt about the UI never costs the scene. The presenter has already
        // chosen the layer, and the vetoes are only diagnostic here.
        composite.prepare(slot, pass, format, layer, gamma,
                          why == SampleResult::ok ? picture.cinema_frame >= 0 : shown_cinema);
        if (why == SampleResult::ok) why = record(commands, slot, now);
        held = why != SampleResult::ok;
        if (held) return miss(can_hold && ready.load(std::memory_order_relaxed));

        battle.drawn();
        shown = picture.take;
        shown_cinema = picture.cinema_frame >= 0;
        waiting_ns = 0;
        hud_status = status;
        hud_swap = swap;
        hud_vetoes = vetoes;
        ramp = gamma != nullptr;
        hud = layer != VK_NULL_HANDLE;
        recorded = now_ns();
        trace.end_gap();
        return true;
    }

    void presented(std::int32_t result, std::uint64_t stamp) noexcept {
        if (held) return;  // The same image as before, already accounted for.
        unsubmitted = result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR && result != VK_ERROR_OUT_OF_DATE_KHR;
        painted_session = unsubmitted ? 0 : picture.take.session;
        if (unsubmitted) battle.lost();
        if (!trace.frames || trace.pictures >= Trace::limit || trace.count >= Trace::limit) return;
        const auto& p = picture;
        const auto drawn = renderer.render_extent();
        const auto history = renderer.history_report();
        const auto& hd = p.emissions.history_detail;
        const auto change = population.sample(stream, p);
        const bool camera = recorded_pose && previous_camera != frame.camera;
        const bool body = frame.draw_player && recorded_body &&
                          !std::equal(previous_body.begin(), previous_body.end(), frame.bones.begin());
        recorded_body = frame.draw_player;
        recorded_pose = true;
        ++trace.pictures;
        previous_camera = frame.camera;
        if (recorded_body) std::copy_n(frame.bones.begin(), previous_body.size(), previous_body.begin());
        std::fprintf(trace.frames, "%llu,%llu,%llu,%d,%llu,%u,%u,%u,%u,%u,%u,%.9f,%d,%d,"
                     "%.6g,%.6g,%.6g,%.9g,%u,%u,%u,%u,%llu,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%zu,%u,"
                     "%llu,%llu,%u,%u,%u,%u,%u,%u",
                     static_cast<unsigned long long>(p.time_ns), static_cast<unsigned long long>(recorded),
                     static_cast<unsigned long long>(stamp), result, static_cast<unsigned long long>(p.source_ns),
                     p.serial, p.fraction_ns, p.actors, p.posed, p.moving, p.late, p.seconds, camera, body,
                     frame.eye_time[0], frame.eye_time[1], frame.eye_time[2],
                     std::atan2(-frame.right[2], frame.right[0]), width, height, hud,
                     hud_status, static_cast<unsigned long long>(hud_swap), hud_vetoes, ramp,
                     frame.meta[2], frame.meta[3], p.discrete, drawn.width, drawn.height,
                     static_cast<unsigned long long>(scene.profile.key), scene.profile.player.type, frame.placements.size(),
                     static_cast<unsigned>(frame.fog_depth[2] > 0.f),
                     static_cast<unsigned long long>(change.visit), static_cast<unsigned long long>(change.time),
                     change.formations, change.arrivals, change.departures, change.joined, change.left, change.first_group);
        const auto& d = p.emissions;
        const auto& r = d.raster_sample;
        std::fprintf(trace.frames,
                     ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%zu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%u,%u,%u,%u,%u,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%zu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%08x,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                     p.emission_state, d.calls, d.family, d.child, d.indexer, d.emitted, d.excluded,
                     static_cast<unsigned>(d.fault), d.drawn_elements, d.accepted_elements, d.dropped_ranges,
                     p.skipped_quads, frame.particles[1], frame.particles_drawn.size(), p.particle_mask,
                     d.vertex_program_bytes, d.pixel_program_bytes, d.accepted_ages, r.depth, r.blend,
                     r.color_control, r.color_mask, r.alpha_ref, r.polygon, r.mode, r.texture_fetch[3],
                     stream.untagged_draws(), stream.lost_draws(),
                     static_cast<unsigned long long>(d.reject_mask), r.texture_fetch[0],
                     r.texture_fetch[2], r.texture_fetch[1], d.identity, d.entered_ages, d.drawn_ages,
                     static_cast<unsigned long long>(p.emission_ns), p.emission_serial, p.emission_phase_ns,
                     d.source_modes[0], d.source_modes[1], d.source_modes[2], d.source_modes[3],
                     p.volume_quads, r.texture_fetch[5], d.cpu_attempts, d.cpu_commits, d.cpu_elements, d.depth_flags,
                     p.garments,
                     p.mesh_candidates,
                     p.mesh_submitted,
                     p.mesh_rejected,
                     p.mesh_skipped,
                     static_cast<unsigned long long>(p.mesh_reasons),
                     frame.particles[3],
                     frame.effects_drawn.size(),
                     d.blend_unknown_ranges,
                     d.blend_state_mismatch_ranges,
                     d.blend_observed_ranges[0],
                     d.blend_observed_ranges[1],
                     d.blend_observed_ranges[2],
                     d.blend_observed_ranges[3],
                     d.blend_observed_ranges[4],
                     d.blend_delivered_ranges[0],
                     d.blend_delivered_ranges[1],
                     d.blend_delivered_ranges[2],
                     d.blend_delivered_ranges[3],
                     d.blend_delivered_ranges[4],
                     d.prepare44.prepared,
                     d.prepare44.normalized,
                     d.prepare44.projection,
                     d.prepare44.view_mismatch,
                     d.prepare44.view_xyz,
                     d.prepare44.view_w,
                     d.prepare44.determinant,
                     d.prepare44.other,
                     d.history_requested,
                     d.history_committed,
                     d.history_quads,
                     d.history_unsupported,
                     d.history_binding,
                     d.history_sampler,
                     history.copied,
                     history.drawn,
                     history.skipped,
                     hd.faults,
                     static_cast<unsigned>(hd.world_candidates),
                     static_cast<unsigned>(hd.world_submitted),
                     static_cast<unsigned>(hd.copy_format),
                     static_cast<unsigned>(hd.samples),
                     static_cast<unsigned>(hd.width),
                     static_cast<unsigned>(hd.height),
                     static_cast<unsigned>(hd.pitch),
                     static_cast<unsigned>(hd.format),
                     static_cast<unsigned>(hd.endian),
                     static_cast<unsigned>(hd.dimension),
                     static_cast<unsigned>(hd.swizzle),
                     static_cast<unsigned>(hd.component_flags),
                     static_cast<unsigned>(hd.clamp_u),
                     static_cast<unsigned>(hd.clamp_v),
                     static_cast<unsigned>(hd.mag_filter),
                     static_cast<unsigned>(hd.min_filter),
                     static_cast<unsigned>(hd.mip_filter),
                     static_cast<unsigned>(hd.anisotropy),
                     static_cast<unsigned>(hd.lod_min),
                     static_cast<unsigned>(hd.lod_max),
                     static_cast<unsigned>(hd.packed_mips),
                     p.mesh_first_polygon,
                     p.mesh_raster_seen,
                     d.quad_capacity_drops,
                     d.material_capacity_drops,
                     d.fade_capacity_drops,
                     d.peak_range_quads,
                     d.overflow,
                     static_cast<unsigned>(frame.draw_player),
                     hd.foreign_site,
                     hd.foreign_step,
                     d.weather.rain,
                     d.weather.snow,
                     d.weather.fog,
                     d.weather.submitted,
                     d.weather.rejected,
                     d.weather.reasons,
                     d.weather.vs,
                     d.weather.ps,
                     d.weather.control,
                     d.weather.blend,
                     d.weather.depth,
                     d.weather.sampler,
                     d.weather.raster,
                     d.weather.alpha_ref,
                     d.weather.entries,
                     d.weather.recognized,
                     d.weather.attributes,
                     d.weather.planes,
                     d.weather.accepted,
                     d.weather.drawn,
                     d.weather.failures[0],
                     d.weather.failures[1],
                     d.weather.failures[2],
                     frame.weather_count,
                     p.mesh_state[0],
                     p.mesh_state[1],
                     p.mesh_state[2],
                     p.mesh_state[3],
                     p.mesh_state[4]);
        const auto& s = frame.screen;
        std::fprintf(trace.frames, ",%u,%u,%u,%.4f,%.4f,%.4f,%.4f,%.4f", p.omitted, s.count, unsigned(s.blur),
                     double(s.effect_tick) + frame.step_age, s.bloom.scene, s.bloom.glow, s.bloom.highlight,
                     s.bloom.threshold);
        const auto gpu = renderer.gpu_time();
        std::fprintf(trace.frames, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u,%llu,%llu,%u", p.props.drawn, p.props.moving,
                     p.props.fading, p.props.omitted, p.cinema.drawn, p.cinema.moving, p.cinema.fading,
                     p.cinema.omitted, p.cinema_activation, p.cinema_frame, p.veiled,
                     renderer.screen_passes(), unsigned(s.focus.on), static_cast<unsigned long long>(gpu.scene_ns),
                     static_cast<unsigned long long>(gpu.output_ns), gpu.age);
        auto e = p.elements;
        auto lost = battle.lost_elements(e.causes);
        if (e.rejected) (lost += lost.empty() ? "" : "|") += "all:rejected";
        if (!renderer.draws_extras()) {
            const auto all = e.listed();
            if (all) (lost += lost.empty() ? "" : "|") += "all:pipeline";
            e = {.arrow = e.arrow, .flare = e.flare, .dropped = e.dropped + all};
        }
        if (e.flare && !renderer.draws_flare()) {
            e.dropped += std::exchange(e.flare, 0);
            (lost += lost.empty() ? "" : "|") += "flare:pipeline";
        }
        if (e.sparks && !renderer.draws_sparks()) {
            e.dropped += std::exchange(e.sparks, 0);
            (lost += lost.empty() ? "" : "|") += "spark:pipeline";
        }
        if (e.liquids && !renderer.draws_liquids()) {
            e.dropped += std::exchange(e.liquids, 0);
            (lost += lost.empty() ? "" : "|") += "liquid:pipeline";
        }
        std::fprintf(trace.frames, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%.8f,%u\n", e.light_marks, e.rings, e.arrow, e.ribbons,
                     e.sprites, e.shafts, e.stones, e.flare, e.dropped, e.blades, e.sparks, e.liquids, lost.c_str(),
                     // Of the camera, upwards. With the yaw it tells whether the sun was in view.
                     std::asin(std::clamp(frame.right[2] * frame.up[0] - frame.right[0] * frame.up[2], -1.f, 1.f)),
                     p.mesh_opaque);
        if (trace.pictures == 1 || !(trace.pictures % 64)) std::fflush(trace.frames);
    }
};

// Nothing in the game thread holds a pointer to this object. The presenter
// explicitly drains its submissions before releasing it, before device teardown.
std::unique_ptr<Runtime> runtime;

// Only the importer inserts into this map. U may still hold the address of
// a previously published profile. Published nodes live until the DSO exits.
std::map<mission::MapKey, mission::Profile> profiles;
BorrowedDevice device_info{};
mission::OutputSize output_size{};
fs::path shader_dir;
std::string bound_campaign;
void (*failure_handler)(std::uint32_t, const char*) noexcept;
// Both n3_scene_init and n3_scene_failed run on the presenter's thread.
std::string init_error;
bool init_data{};

SceneSource chosen_source() {
    return scene_source(environment("N3_VK_SCENE"), environment("N3_VK_CAMPAIGN"), bound_campaign);
}

// The worker. Nothing else can draw this mission, so the program must not go on.
void map_failed(mission::MapKey, const char* reason, bool data) noexcept {
    if (failure_handler) failure_handler(data ? mission::kDataFailure : mission::kMapFailure, reason);
}

// Without these no map can be loaded. The renderer goes on without the others.
constexpr std::array needed_shaders{
    "scene.vert", "scene.frag", "shadow.vert", "shadow.frag", "compose.vert", "compose.frag",
    "ocean.frag", "volume.frag", "glass.vert", "glass.frag", "ryvius.vert", "ryvius.frag"};

using Imports = SceneQueue<VkQueue>;
std::unique_ptr<Imports> imports;  // Destroy before the immutable inputs above.

struct Transfer {
    Imports& worker;
    mission::MapKey key;

    static VkResult submit(void* context, PFN_vkQueueSubmit2 send,
                           const VkSubmitInfo2* info, VkFence fence) noexcept {
        auto& transfer = *static_cast<Transfer*>(context);
        VkResult result = VK_NOT_READY;
        transfer.worker.on_present(transfer.key, [&](VkQueue queue) noexcept {
            result = send(queue, 1, info, fence);
        });
        return result;
    }
};

// Refuses a folder of another version now, not at the first mission.
SceneFiles campaign_files(const fs::path& directory) {
    auto files = scene_files(directory);
    for (const auto& [key, path] : files) {
        bool current = false;
        try {
            current = campaign_scene(path);
        } catch (const std::exception&) {
        }
        if (!current) throw BadMission(path.filename().string() + " is damaged or of another version");
    }
    return files;
}

// Throws on failure. SceneQueue tries again while the map stays selected.
void import_map(Imports& worker, mission::MapKey key, const fs::path& file) {
    const auto start = now_ns();
    Transfer transfer{worker, key};
    auto gpu = device_info;
    gpu.dispatch_context = &transfer;
    gpu.dispatch = Transfer::submit;
    gpu.timed = trace.frames != nullptr;
    // U ends the session of a map before it asks for another one, so the old
    // image is no longer needed. Two 4K scenes may not fit in memory together.
    // Only this worker replaces the runtime while the queue is alive.
    if (runtime) {
        std::unique_ptr<Runtime> old;
        if (!worker.on_present(key, [&](VkQueue) noexcept {
                stream.maps.resident.store(nullptr, std::memory_order_release);
                runtime.swap(old);
            })) return;
    }
    try {
        auto scene = load_mission(key, file);
        if (!worker.selected(key)) return;
        // No shared command pools or descriptors. Only Transfer::submit
        // borrows the SDK queue. The worker owns the fence and its wait.
        auto next = std::make_unique<Runtime>(gpu, std::move(scene), shader_dir, output_size);
        if (!worker.selected(key)) return;
        const auto drawn = next->renderer.render_extent();
        const auto passes = next->renderer.screen_passes();
        const auto [it, inserted] = profiles.try_emplace(key, next->scene.profile);
        if (!inserted && it->second != next->scene.profile)
            throw std::runtime_error("Campaign data changed during gameplay");
        if (!worker.on_present(key, [&](VkQueue) noexcept {
                runtime.swap(next);
                stream.maps.resident.store(&it->second, std::memory_order_release);
            })) {
            if (inserted) profiles.erase(it);  // Never published.
            return;
        }
        if (trace.frames) {
            std::fprintf(stderr, "N3 campaign ready | %llu | player %u | %zu types | %u x %u | screen passes %u of 2 | %llu ms\n",
                         static_cast<unsigned long long>(key), it->second.player.type,
                         it->second.types.size(), drawn.width, drawn.height, passes,
                         static_cast<unsigned long long>((now_ns() - start) / 1'000'000));
        }
    } catch (const VulkanError& e) {
        if (e.result == VK_ERROR_DEVICE_LOST) device_lost();
        throw;
    }
}
}  // namespace

#ifdef _WIN32
#define N3_SCENE_EXPORT extern "C"  // Exported by mission.def.
#else
#define N3_SCENE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// The guest's movie hooks fill it. Native movies are off until init opens them.
N3_SCENE_EXPORT n3::movie::Mailbox* n3_movie_mailbox() noexcept {
    return &movie_scene::mailbox();
}

N3_SCENE_EXPORT void n3_scene_bind_output(n3::mission::OutputQuery query) noexcept {
    query_output = query;
}

// Before the graphics driver loads. No folder means that nobody asked for one.
N3_SCENE_EXPORT void n3_scene_bind_campaign(const char* directory) noexcept {
    try {
        bound_campaign = directory ? directory : "";
    } catch (...) {
        bound_campaign.clear();
    }
}

N3_SCENE_EXPORT bool n3_scene_requested() noexcept {
    try {
        return chosen_source().requested();
    } catch (...) {
        return false;
    }
}

N3_SCENE_EXPORT void n3_scene_bind_failure(void (*handler)(std::uint32_t, const char*) noexcept) noexcept {
    failure_handler = handler;
}

// The driver reports that the requested scene did not start. A refused init is
// told with its own cause.
N3_SCENE_EXPORT void n3_scene_failed(std::uint32_t cause, const char* reason) noexcept {
    if (!failure_handler) return;
    failure_handler(init_data ? n3::mission::kDataFailure : cause, init_error.empty() ? reason : init_error.c_str());
}

N3_SCENE_EXPORT bool n3_scene_init(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                                   std::uint32_t family, VkQueue queue) noexcept {
    if (runtime || imports) return false;
    try {
        const auto [file, directory] = chosen_source();
        const bool campaign = !directory.empty();
        if (campaign && !file.empty()) throw std::runtime_error("Choose one Vulkan scene source");
        if (!campaign && file.empty()) return false;
        const auto source_path = utf8_path(campaign ? directory : file);
        if (!source_path.is_absolute())
            throw std::runtime_error("Vulkan data path must be absolute");
        if (!query_output) throw std::runtime_error("Missing host video options");
        shader_dir = program_directory() / "shaders";
        // The importer opens them with the first mission, too late to say so.
        for (const char* stage : needed_shaders) {
            const auto name = std::string(stage) + ".spv";
            if (!fs::is_regular_file(shader_dir / name))
                throw std::runtime_error("Missing shaders/" + name + " beside the program");
        }
        output_size = query_output();
        device_info = {nullptr, instance, physical, device, VK_NULL_HANDLE, family, 3};
        stream.campaign = campaign;
        if (campaign) {
            if (stream.maps.requested.load(std::memory_order_acquire) == mission::Selection::stop)
                throw std::runtime_error("Mission stream has already closed");
            imports = std::make_unique<Imports>(stream.maps, campaign_files(source_path), import_map, map_failed);
        } else {
            auto gpu = device_info;
            gpu.queue = queue;
            auto scene = load_scene(source_path, true);
            if (scene.profile.key) throw std::runtime_error("Use N3_VK_CAMPAIGN for campaign files");
            runtime = std::make_unique<Runtime>(gpu, std::move(scene), shader_dir, output_size);
            const auto drawn = runtime->renderer.render_extent();
            std::fprintf(stderr, "N3 VF_IN ready | %s | %zu slots | %u x %u | trail %u\n",
                         runtime->renderer.device().c_str(), runtime->scene.soldiers.size(),
                         drawn.width, drawn.height, unsigned(runtime->scene.trail.offset != 0));
        }
        trace.open();
        static Loader movie_loader;
        movie_scene::open({movie_loader.entry(), instance, physical, device, VK_NULL_HANDLE, family, 3},
                          shader_dir);
        ready.store(true, std::memory_order_release);
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "N3 Vulkan initialization: %s\n", e.what());
        init_data = dynamic_cast<const BadMission*>(&e);
        try {
            init_error = e.what();
        } catch (...) {
        }
    } catch (...) {
        std::fputs("N3 Vulkan initialization failed\n", stderr);
    }
    ready.store(false, std::memory_order_release);
    imports.reset();
    runtime.reset();
    return false;
}

// A handoff is either a single submission or an exchange of pointers.
N3_SCENE_EXPORT bool n3_scene_pending() noexcept {
    return ready.load(std::memory_order_acquire) && imports && imports->pending();
}

N3_SCENE_EXPORT void n3_scene_upload(VkQueue queue) noexcept {
    if (queue && n3_scene_pending()) imports->service(queue);
}

N3_SCENE_EXPORT n3::mission::Stream* n3_scene_stream() noexcept {
    return ready.load(std::memory_order_acquire) ? &stream : nullptr;
}

N3_SCENE_EXPORT void n3_scene_observed(const n3::mission::Observed* data) noexcept {
    if (!data) return;
    trace.observe(*data);
}

// The visit, not the age or the continuity of its last bank.
N3_SCENE_EXPORT std::uint64_t n3_scene_epoch() noexcept {
    if (!ready.load(std::memory_order_acquire)) return 0;
    const auto movie = movie_scene::epoch();
    return movie ? movie : stream.session();
}

N3_SCENE_EXPORT bool n3_scene_ui() noexcept {
    return ready.load(std::memory_order_acquire) && (movie_scene::epoch() || stream.wants_ui());
}

// True whenever the scene covers this paint, with a new image or the last one.
N3_SCENE_EXPORT bool n3_scene_prepare(VkCommandBuffer commands, std::uint32_t slot, VkRenderPass pass,
                                      VkFormat format, VkImageView layer, const std::uint32_t* gamma,
                                      std::uint32_t status, std::uint64_t swap, std::uint32_t vetoes) noexcept {
    if (!n3_scene_epoch()) return false;
    if (movie_scene::prepare(commands, slot, pass, format, layer, gamma)) return true;
    auto why = SampleResult::loading;
    if (runtime) {
        why = SampleResult::failed;
        try {
            return runtime->prepare(commands, slot, pass, format, layer, gamma, status, swap, vetoes);
        } catch (const VulkanError& e) {
            report(e.what());
            if (e.result == VK_ERROR_DEVICE_LOST) device_lost();
        } catch (const std::exception& e) {
            report(e.what());
        } catch (...) {
            report("unknown error");
        }
    }
    trace.miss(now_ns(), why, false, status, swap, vetoes, format);
    return false;
}

N3_SCENE_EXPORT void n3_scene_compose(VkCommandBuffer commands, std::int32_t, std::int32_t,
                                      std::uint32_t width, std::uint32_t height) noexcept {
    if (movie_scene::compose(commands)) return;
    runtime->width = width;
    runtime->height = height;
    runtime->composite.compose(commands);
}

N3_SCENE_EXPORT void n3_scene_presented(std::int32_t result) noexcept {
    if (movie_scene::presented()) return;
    runtime->presented(result, now_ns());
}

N3_SCENE_EXPORT void n3_scene_shutdown() noexcept {
    ready.store(false, std::memory_order_release);
    movie_scene::shutdown();
    imports.reset();
    stream.maps.resident.store(nullptr, std::memory_order_release);
    runtime.reset();
}
