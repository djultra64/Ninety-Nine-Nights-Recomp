#pragma once

#include <filesystem>
#include <memory>

struct SDL_Window;

namespace n3::vk_scene {

// Optional compositor feedback (wp_presentation) for the windowed benchmark.
// Construct it only there, on the main thread; a null window or missing support
// creates no Wayland object. Destroy it before the SDL window and SDL_Quit().
//
// CSV: frame,status,present_ns,refresh_ns,sequence,flags
//   presented      the compositor reported the frame as shown
//   discarded      the compositor reported it was never shown
//   pending        requested, but no answer arrived before save()
//   not_requested  before() was never called for this index
//   unavailable    not built in, not a Wayland window, or no wp_presentation
// The last four columns are filled only for "presented". present_ns uses the
// compositor's presentation clock, which need not match any host clock.
// refresh_ns and sequence stay empty when the compositor reports zero (unknown).
// flags: 1 vsync, 2 hardware clock, 4 hardware completion, 8 zero copy.
class Presentation {
public:
    // May wait up to 200 ms for the compositor to list its globals.
    explicit Presentation(SDL_Window* window, int count);
    ~Presentation();
    Presentation(const Presentation&) = delete;
    Presentation& operator=(const Presentation&) = delete;

    // Tags the next commit of the window surface: call right before
    // vkQueuePresentKHR, with nothing else committing in between. Never waits.
    void before(int frame);

    // Waits up to 250 ms for late answers, then writes the CSV. A write failure
    // is reported on stderr and never throws.
    void save(const std::filesystem::path& path);

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace n3::vk_scene
