#include "renderer.h"
#include "presentation.h"
#include "motion.h"
#include "view.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;
namespace n3::vk_scene {
namespace {

using Clock = std::chrono::steady_clock;
constexpr int width = 1920, height = 1080;

struct Desktop {
    SDL_Window* window{};
    SDL_Gamepad* pad{};

    int view{};
    bool follow{true};
    static Camera viewpoint(int index) {
        if (index == 1) return {2.87f, .22f, 680.f, 90.f, 20.f, -1060.f};
        if (index == 2) return {-.31f, .24f, 720.f, -150.f, 120.f, 7090.f};
        if (index == 3) return {.17f, .44f, 3550.f, 0.f, 420.f, 540.f};
        return {};
    }

    void open(bool interactive) {
        if (!SDL_Init(interactive ? SDL_INIT_VIDEO | SDL_INIT_GAMEPAD : SDL_INIT_VIDEO))
            throw std::runtime_error(SDL_GetError());
        window = SDL_CreateWindow("N3 · Vulkan · VF_IN", width, height,
                                  SDL_WINDOW_VULKAN | (interactive ? SDL_WINDOW_RESIZABLE : 0));
        if (!window) throw std::runtime_error(SDL_GetError());
        if (interactive) SDL_SetWindowAspectRatio(window, 16.f/9.f, 16.f/9.f);
    }
    ~Desktop() {
        if (pad) SDL_CloseGamepad(pad);
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
    }

    bool poll(Camera& camera, float dt) {
        if (!window) return true;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) return false;
            if ((e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_F11) ||
                (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK)) {
                // Borderless desktop, respecting the user's active monitor mode.
                SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
            }
            if ((e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_R) ||
                (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_START)) {
                view = 0;
                camera = {};
                follow = true;
            }
            if ((e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_C) ||
                (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
                follow = !follow;
            if ((e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_TAB) ||
                (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
                view = (view + 1) % 4;
                camera = viewpoint(view);
                follow = view == 0;
            }
            if (e.type == SDL_EVENT_MOUSE_MOTION && (e.motion.state & SDL_BUTTON_LMASK))
                camera.turn(e.motion.xrel * .004f, -e.motion.yrel * .004f, 0);
            if (e.type == SDL_EVENT_MOUSE_WHEEL) camera.turn(0, 0, -.1f * e.wheel.y);
            if (e.type == SDL_EVENT_GAMEPAD_ADDED && !pad) pad = SDL_OpenGamepad(e.gdevice.which);
            if (e.type == SDL_EVENT_GAMEPAD_REMOVED && pad && e.gdevice.which == SDL_GetGamepadID(pad)) {
                SDL_CloseGamepad(pad);
                pad = nullptr;
            }
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK)
                return false;
        }
        const auto keys = SDL_GetKeyboardState(nullptr);
        auto axis = [&](SDL_GamepadAxis a) {
            const float v = pad ? SDL_GetGamepadAxis(pad, a)/32768.f : 0.f;
            return std::copysign(std::max(0.f, std::abs(v) - .16f)/.84f, v);
        };
        camera.turn((keys[SDL_SCANCODE_RIGHT] - keys[SDL_SCANCODE_LEFT] +
                     axis(SDL_GAMEPAD_AXIS_RIGHTX)) * 1.7f * dt,
                    (keys[SDL_SCANCODE_UP] - keys[SDL_SCANCODE_DOWN] -
                     axis(SDL_GAMEPAD_AXIS_RIGHTY)) * dt,
                    (axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) - axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) * dt);
        const auto speed = (keys[SDL_SCANCODE_LSHIFT] ? 1650.f : 430.f) * dt;
        camera.move((keys[SDL_SCANCODE_W] - keys[SDL_SCANCODE_S] -
                     axis(SDL_GAMEPAD_AXIS_LEFTY)) * speed,
                    (keys[SDL_SCANCODE_D] - keys[SDL_SCANCODE_A] +
                     axis(SDL_GAMEPAD_AXIS_LEFTX)) * speed,
                    (keys[SDL_SCANCODE_E] - keys[SDL_SCANCODE_Q]) * speed);
        return true;
    }
};

Image capture(Renderer& renderer, const Frame& frame, const fs::path& file = {}) {
    Image image;
    if (!renderer.draw(frame, &image)) throw std::runtime_error("Presentation missed during capture");
    if (image.width != width || image.height != height || image.rgba.size() != width * height * 4)
        throw std::runtime_error("Unexpected readback size");
    if (file.empty()) return image;
    using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
    Surface s(SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32, image.rgba.data(),
                                    width * 4), &SDL_DestroySurface);
    if (!s || !SDL_SavePNG(s.get(), file.c_str())) throw std::runtime_error(SDL_GetError());
    return image;
}

std::size_t changed(const Image& a, const Image& b) {
    std::size_t pixels = 0;
    for (std::size_t i = 0; i < a.rgba.size(); i += 4) {
        if (a.rgba[i] != b.rgba[i] || a.rgba[i+1] != b.rgba[i+1] || a.rgba[i+2] != b.rgba[i+2])
            ++pixels;
    }
    return pixels;
}

// These are host intervals between calls returning, not panel scanout times.
// The aggregate throughput also waits for the GPU to retire the final frame.
void measure(Renderer& renderer, const Scene& scene, Desktop& desktop, const fs::path& output,
             bool refresh, const Motion* motion, Follow* live) {
    if (!fs::create_directory(output)) throw std::runtime_error("Choose a fresh measurement directory");
    Camera camera;
    double mode_hz = 0.;
    if (desktop.window) {
        const auto* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(desktop.window));
        if (mode) mode_hz = mode->refresh_rate;
    }
    if (refresh && !(mode_hz >= 24. && mode_hz <= 1000.))
        throw std::runtime_error("Window does not report a usable display refresh rate");
    const double rate = refresh ? mode_hz : 60.;
    const int count = refresh ? 192 : 96;
    constexpr int warmup = 6;
    if (motion && !live && motion->duration < (warmup + count)/rate)
        throw std::runtime_error("Motion clip too short for one uninterrupted measurement");
    const float angle = motion ? 0.f : static_cast<float>(.72/rate);
    auto frame_at = [&](double t) { return sample(scene, camera, t, motion, true); };
    std::size_t still_delta{}, step_delta{}, motion_delta{}, camera_delta{};
    // For live poses this is done only after the timed series. Reconstruct
    // the same instants from records that have already arrived.
    auto controls = [&] {
        camera = {};
        const auto start = capture(renderer, frame_at(0.), output / "start.png");
        const auto next = capture(renderer, frame_at(1./rate));
        const auto wind = capture(renderer, frame_at(.5), output / "wind.png");
        if (motion) capture(renderer, frame_at(std::min(1.25, motion->duration * .75)), output / "attack.png");
        camera.turn(3.05f, -.1f, -.36f);
        const auto front = capture(renderer, sample(scene, camera, .83), output / "front.png");
        if (!live) {
            capture(renderer, sample(scene, Desktop::viewpoint(1), .83), output / "formation.png");
            capture(renderer, sample(scene, Desktop::viewpoint(2), .83), output / "opponents.png");
        }
        camera = {};
        const auto repeat = capture(renderer, frame_at(0.));
        still_delta = changed(start, repeat);
        step_delta = changed(start, next);
        motion_delta = changed(start, wind);
        camera_delta = changed(start, front);
    };
    if (live) {
        // Compile shaders and initialise the surface before arming the game.
        for (int i = 0; i < warmup; ++i)
            if (!renderer.draw(sample(scene, camera, i/rate)))
                throw std::runtime_error("Live preparation frame missed");
        renderer.finish();
        const auto timeout = Clock::now() + std::chrono::minutes(10);
        std::cout << "Ready for live mission records" << std::endl;
        while (!live->update()) {
            if (Clock::now() >= timeout || !desktop.poll(camera, 0))
                throw std::runtime_error("No live mission data before timeout or close");
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    } else {
        controls();
    }
    std::unique_ptr<Presentation> feedback;
    if (desktop.window) feedback = std::make_unique<Presentation>(desktop.window, count);
    // A step and one 120 Hz interval of history absorb small variations in
    // delivery. Hold the latest pose on underrun and count it. Never predict.
    constexpr double delay = 1./30.;
    struct Mark {
        double visual{}, yaw{};
        std::uint64_t sample_ns{}, latest_ns{};
        std::uint32_t serial{};
        bool late{};
    };
    std::vector<Mark> marks(count);
    auto instant = [&](int i, Mark& mark) {
        if (!live) return (warmup+i)/rate;
        live->update();
        const auto& records = motion->records;
        mark.sample_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
        mark.latest_ns = records.back().time_ns;
        mark.serial = records.back().sample.serial;
        if (mark.sample_ns < mark.latest_ns || mark.sample_ns - mark.latest_ns > 250'000'000)
            throw std::runtime_error("Stale or unrelated live mission clock");
        const double desired = (mark.sample_ns - records.front().time_ns) * 1e-9 - delay;
        mark.late = desired > motion->duration;
        return std::clamp(desired, 0., motion->duration);
    };
    for (int i = -warmup; i < 0; ++i) {
        Mark mark;
        if (!renderer.draw(frame_at(instant(i, mark)))) throw std::runtime_error("Warmup frame missed");
    }
    renderer.finish();
    std::vector<double> stamps(count);
    std::array<Mat4, 75> previous{};
    Mat4 previous_camera{};
    std::size_t pose_changes = 0, camera_changes = 0, late = 0;
    const auto begin = Clock::now();
    for (int i = 0; i < count; ++i) {
        // Fixed 60 uses absolute deadlines. Refresh mode relies on FIFO alone.
        if (desktop.window && !refresh) std::this_thread::sleep_until(begin + std::chrono::duration<double>(i/rate));
        if (desktop.window && !desktop.poll(camera, 0)) throw std::runtime_error("Window closed");
        camera = {};
        camera.yaw += angle*i;
        auto& mark = marks[i];
        mark.visual = instant(i, mark);
        const auto frame = frame_at(mark.visual);
        mark.yaw = std::atan2(-frame.right[2], frame.right[0]);
        if (mark.late) ++late;
        if (i && previous_camera != frame.camera) ++camera_changes;
        previous_camera = frame.camera;
        if (i && !std::equal(previous.begin(), previous.end(), frame.bones.begin())) ++pose_changes;
        std::copy_n(frame.bones.begin(), previous.size(), previous.begin());
        if (!renderer.draw(frame, nullptr, feedback.get(), i))
            throw std::runtime_error("Measurement frame missed");
        stamps[i] = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }
    renderer.finish();
    const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    if (feedback) feedback->save(output / "presentation.csv");
    if (live) controls();
    std::vector<double> intervals(count-1);
    std::ofstream trace(output / "frames.csv");
    trace << "frame,return_ms,visual_s,yaw_rad";
    if (live) trace << ",sample_ns,latest_ns,serial,late";
    trace << '\n' << std::setprecision(12);
    for (int i = 0; i < count; ++i) {
        const auto& m = marks[i];
        trace << i << ',' << stamps[i] << ',' << m.visual << ',' << m.yaw;
        if (live) trace << ',' << m.sample_ns << ',' << m.latest_ns << ',' << m.serial << ',' << m.late;
        trace << '\n';
        if (i) intervals[i-1] = stamps[i] - stamps[i-1];
    }
    std::sort(intervals.begin(), intervals.end());
    auto percentile = [&](double p) {
        const double n = p * (intervals.size()-1);
        const auto i = static_cast<std::size_t>(n);
        return std::lerp(intervals[i], intervals[std::min(i+1, intervals.size()-1)], n-i);
    };
    auto pauses = [&](double limit) {
        return std::count_if(intervals.begin(), intervals.end(), [=](double t) { return t > limit; });
    };
    std::ofstream report(output / "timings.json");
    report << std::setprecision(10)
           << "{\n  \"device\": " << std::quoted(renderer.device())
           << ",\n  \"mode\": \"" << (desktop.window ? "window" : "offscreen") << "\""
           << ",\n  \"resolution\": [1920,1080], \"scene\": \"VF_IN\", \"gameplay\": false,"
           << "\n  \"requested_hz\": " << (desktop.window ? rate : 0)
           << ", \"display_hz\": " << mode_hz << ", \"fifo_only\": " << (refresh ? "true" : "false")
           << ", \"live\": " << (live ? "true" : "false")
           << ", \"late_poses\": " << late << ", \"camera_changes\": " << camera_changes
           << ", \"motion_samples\": " << (motion ? motion->records.size() : 0)
           << ", \"motion_seconds\": " << (motion ? motion->duration : 0)
           << ", \"motion_excluded\": " << (motion ? motion->skipped : 0)
           << ", \"player_pose_changes\": " << pose_changes
           << ", \"pixel_changes\": {\"identical_view\": " << still_delta
           << ", \"one_step\": " << step_delta
           << ", \"animation_and_wind\": " << motion_delta << ", \"camera_and_time\": " << camera_delta << "},"
           << "\n  \"frames\": " << count << ", \"warmup\": " << warmup
           << ", \"return_intervals\": " << intervals.size()
           << ",\n  \"with_drain_ms\": " << elapsed
           << ", \"with_drain_fps\": " << count*1000./elapsed
           << ", \"return_fps\": " << (count-1)*1000./(stamps.back()-stamps.front())
           << ",\n  \"return_ms\": {\"p50\": " << percentile(.5) << ", \"p95\": " << percentile(.95)
           << ", \"p99\": " << percentile(.99) << ", \"p99_9\": " << percentile(.999)
           << ", \"max\": " << intervals.back()
           << "},\n  \"over_ms\": {\"8_333\": " << pauses(1000./120.) << ", \"16_667\": " << pauses(1000./60.) << ", \"33_333\": " << pauses(1000./30.)
           << ", \"50\": " << pauses(50) << ", \"100\": " << pauses(100)
           << ", \"250\": " << pauses(250) << ", \"1000\": " << pauses(1000)
           << ", \"2900\": " << pauses(2900) << "}\n}\n";
    if (!trace.flush() || !report.flush()) throw std::runtime_error("Cannot write measurements");
    if (still_delta || !step_delta || !motion_delta || !camera_delta || !pose_changes)
        throw std::runtime_error("Image repeatability or motion check failed");
}

int run(int argc, char** argv) {
    std::unique_ptr<Motion> motion;
    std::unique_ptr<Follow> live;
    const bool follow = argc == 6 && std::string_view(argv[2]) == "--measure-refresh" &&
                        std::string_view(argv[4]) == "--follow";
    const bool replay = argc >= 4 && std::string_view(argv[argc-2]) == "--motion";
    const char* clip = replay ? argv[argc-1] : nullptr;
    if (replay || follow) argc -= 2;
    const bool bench = argc == 4 && std::string_view(argv[2]) == "--measure";
    const bool refresh = argc == 4 && std::string_view(argv[2]) == "--measure-refresh";
    const bool window_bench = refresh || (argc == 4 && std::string_view(argv[2]) == "--measure-window");
    if (argc != 2 && !bench && !window_bench) {
        std::cerr << "Usage: n3_vulkan_scene FILE.n3scene [--measure|--measure-window|--measure-refresh NEW_DIR] [--motion FILE.n3motion | --follow NEW_FILE.n3motion]\n";
        return 2;
    }
    auto scene = load_scene(argv[1]);
    if (follow) live = std::make_unique<Follow>(argv[5], scene);
    if (clip) {
        motion = std::make_unique<Motion>(Motion::load(clip, scene));
        std::cout << "VF_IN replay | " << motion->records.size() << " steps, " << motion->duration
                  << " s, " << motion->skipped << " excluded, flags " << motion->records[0].sample.flags << '\n';
    }
    Desktop desktop;
    if (!bench) desktop.open(!window_bench);
    const auto shaders = fs::canonical("/proc/self/exe").parent_path() / "shaders";
    Renderer renderer(desktop.window, shaders, scene, width, height);
    std::cout << renderer.device() << " | " << scene.vertices.size() << " vertices, "
              << scene.batches.size() << " batches, " << scene.images.size() << " textures\n";
    if (bench || window_bench) {
        measure(renderer, scene, desktop, argv[3], refresh, live ? &live->motion : motion.get(), live.get());
        return 0;
    }
    Camera camera;
    const auto begin = Clock::now();
    auto previous = begin;
    while (true) {
        const auto now = Clock::now();
        const float dt = std::min(.1f, std::chrono::duration<float>(now - previous).count());
        previous = now;
        if (!desktop.poll(camera, dt)) break;
        const auto t = std::chrono::duration<double>(now - begin).count();
        renderer.draw(sample(scene, camera, motion ? std::fmod(t, motion->duration) : t,
                             motion.get(), desktop.follow));
    }
    renderer.finish();
    return 0;
}

}  // namespace
}  // namespace n3::vk_scene

int main(int argc, char** argv) {
    try {
        return n3::vk_scene::run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "N3 Vulkan: " << e.what() << '\n';
        return 1;
    }
}
