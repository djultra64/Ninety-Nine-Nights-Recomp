#include "presentation.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <vector>

#if N3_HAS_WAYLAND_PRESENTATION
#include "presentation-time-client-protocol.h"

#include <SDL3/SDL.h>
#include <wayland-client.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#endif

namespace n3::vk_scene {

struct Presentation::State {
    enum class Status { not_requested, pending, presented, discarded };
    struct Frame {
        Status status{Status::not_requested};
        std::uint64_t present_ns{}, sequence{};
        std::uint32_t refresh_ns{}, flags{};
#if N3_HAS_WAYLAND_PRESENTATION
        struct wp_presentation_feedback* feedback{};
#endif
    };

    std::vector<Frame> frames;  // Never resized: listeners keep element addresses.
    bool available{};

    explicit State(int count) : frames(static_cast<std::size_t>(std::max(count, 0))) {}

#if N3_HAS_WAYLAND_PRESENTATION
    // SDL owns the display and surface. Everything else is ours and lives on a
    // private queue, so SDL's event dispatch is left alone.
    wl_display* display{};
    wl_surface* surface{};
    wl_event_queue* queue{};
    wl_registry* registry{};
    wl_callback* sync{};
    struct wp_presentation* presentation{};
    bool listed{};

    // Reads what the socket has, waiting at most timeout_ms for it to have any.
    bool pump(int timeout_ms) {
        while (wl_display_prepare_read_queue(display, queue) != 0)
            if (wl_display_dispatch_queue_pending(display, queue) < 0) return false;
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(display);
            return false;
        }
        pollfd socket{wl_display_get_fd(display), POLLIN, 0};
        if (poll(&socket, 1, timeout_ms) > 0) {
            if (wl_display_read_events(display) < 0) return false;
        } else {
            wl_display_cancel_read(display);
        }
        return wl_display_dispatch_queue_pending(display, queue) >= 0;
    }

    template <class Done>
    void wait(int budget_ms, Done done) {
        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::milliseconds(budget_ms);
        while (!done() && Clock::now() < deadline)
            if (!pump(5)) break;
    }

    static void clock_id(void*, struct wp_presentation*, std::uint32_t) {}
    static void global(void* data, wl_registry* registry, std::uint32_t name,
                       const char* interface, std::uint32_t) {
        auto& state = *static_cast<State*>(data);
        if (!state.presentation && !std::strcmp(interface, wp_presentation_interface.name)) {
            state.presentation = static_cast<struct wp_presentation*>(
                wl_registry_bind(registry, name, &wp_presentation_interface, 1));
            static const wp_presentation_listener listener{clock_id};
            if (state.presentation) wp_presentation_add_listener(state.presentation, &listener, &state);
        }
    }
    static void removed(void*, wl_registry*, std::uint32_t) {}
    static void done(void* data, wl_callback*, std::uint32_t) {
        static_cast<State*>(data)->listed = true;
    }

    static void finish(Frame& frame, Status status) {
        frame.status = status;
        wp_presentation_feedback_destroy(frame.feedback);
        frame.feedback = nullptr;
    }
    static void sync_output(void*, struct wp_presentation_feedback*, wl_output*) {}
    static void presented(void* data, struct wp_presentation_feedback*, std::uint32_t sec_hi,
                          std::uint32_t sec_lo, std::uint32_t nsec, std::uint32_t refresh,
                          std::uint32_t seq_hi, std::uint32_t seq_lo, std::uint32_t flags) {
        auto& frame = *static_cast<Frame*>(data);
        const auto join = [](std::uint32_t hi, std::uint32_t lo) {
            return (static_cast<std::uint64_t>(hi) << 32) | lo;
        };
        frame.present_ns = join(sec_hi, sec_lo) * 1'000'000'000u + nsec;
        frame.refresh_ns = refresh;
        frame.sequence = join(seq_hi, seq_lo);
        frame.flags = flags;
        finish(frame, Status::presented);
    }
    static void discarded(void* data, struct wp_presentation_feedback*) {
        finish(*static_cast<Frame*>(data), Status::discarded);
    }

    void open(SDL_Window* window) {
        if (!window) return;
        const SDL_PropertiesID properties = SDL_GetWindowProperties(window);
        if (!properties) return;
        display = static_cast<wl_display*>(SDL_GetPointerProperty(
            properties, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
        surface = static_cast<wl_surface*>(SDL_GetPointerProperty(
            properties, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
        if (!display || !surface) return;
        queue = wl_display_create_queue(display);
        if (!queue) return;
        auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
        if (!wrapper) return;
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
        registry = wl_display_get_registry(wrapper);
        sync = wl_display_sync(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        if (!registry || !sync) return;
        static const wl_registry_listener registry_listener{global, removed};
        static const wl_callback_listener sync_listener{done};
        wl_registry_add_listener(registry, &registry_listener, this);
        wl_callback_add_listener(sync, &sync_listener, this);
        wait(200, [this] { return listed; });
        available = presentation != nullptr;
    }

    void request(Frame& frame) {
        pump(0);
        frame.feedback = wp_presentation_feedback(presentation, surface);
        if (!frame.feedback) return;
        static const wp_presentation_feedback_listener listener{sync_output, presented, discarded};
        wp_presentation_feedback_add_listener(frame.feedback, &listener, &frame);
        frame.status = Status::pending;
    }

    void drain() {
        wait(250, [this] {
            return std::none_of(frames.begin(), frames.end(),
                                [](const Frame& frame) { return frame.feedback != nullptr; });
        });
    }

    ~State() {
        for (auto& frame : frames)
            if (frame.feedback) wp_presentation_feedback_destroy(frame.feedback);
        if (presentation) wp_presentation_destroy(presentation);
        if (sync) wl_callback_destroy(sync);
        if (registry) wl_registry_destroy(registry);
        if (queue) wl_event_queue_destroy(queue);
        if (display) wl_display_flush(display);
    }
#else
    void open(SDL_Window*) {}
    void request(Frame&) {}
    void drain() {}
#endif
};

Presentation::Presentation(SDL_Window* window, int count)
    : state_(std::make_unique<State>(count)) {
    state_->open(window);
    if (!state_->available) std::clog << "Presentation feedback: unavailable\n";
}

Presentation::~Presentation() = default;

void Presentation::before(int frame) {
    if (!state_->available || frame < 0 ||
        static_cast<std::size_t>(frame) >= state_->frames.size()) return;
    auto& record = state_->frames[static_cast<std::size_t>(frame)];
    // A repeated call keeps the first request, which the next commit will answer.
    if (record.status == State::Status::not_requested) state_->request(record);
}

void Presentation::save(const std::filesystem::path& path) {
    if (state_->available) state_->drain();
    std::ofstream csv(path);
    csv << "frame,status,present_ns,refresh_ns,sequence,flags\n";
    for (std::size_t i = 0; i < state_->frames.size(); ++i) {
        const auto& frame = state_->frames[i];
        const char* status = "unavailable";
        if (state_->available) {
            switch (frame.status) {
                case State::Status::not_requested: status = "not_requested"; break;
                case State::Status::pending: status = "pending"; break;
                case State::Status::presented: status = "presented"; break;
                case State::Status::discarded: status = "discarded"; break;
            }
        }
        csv << i << ',' << status << ',';
        if (frame.status == State::Status::presented) {
            csv << frame.present_ns << ',';
            if (frame.refresh_ns) csv << frame.refresh_ns;
            csv << ',';
            if (frame.sequence) csv << frame.sequence;
            csv << ',' << frame.flags << '\n';
        } else {
            csv << ",,,\n";
        }
    }
    if (!csv.flush()) std::cerr << "Presentation feedback: cannot write " << path << '\n';
}

}  // namespace n3::vk_scene
