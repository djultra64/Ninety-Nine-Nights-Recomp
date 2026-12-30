// The guest's decoded movie picture, and its handoff to the presenter.
// Original work: djultra64.
//
// The game decodes each Bink frame into linear Y, cR and cB planes and draws them in
// sub_8227A1F0 from its player state at 0x82B5A360. This reads those planes at that
// draw, so the decoder, the sound, the pacing and the skip stay the game's own.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace n3::movie {

// Apart from the visits of the mission stream, which are 32 bits.
inline constexpr std::uint64_t kEpochBit = std::uint64_t{1} << 63;

struct Extent {
    std::uint32_t width{}, height{};
};

struct Picture {
    Extent luma, chroma;              // Of the decode buffers, which the game samples whole.
    std::vector<std::uint8_t> planes; // Y, cR and cB, one after another, without pitch.
    std::array<float, 4> rect{};      // Left, top, right, bottom; the screen is 0 to 1.
    std::array<float, 12> matrix{};   // Rows of red, green and blue over (Y, cR, cB, 1).
    std::uint64_t serial{};           // Of the pictures published, from 1.
};

enum class Read { ok, closed, unreadable, invalid };

// Memory: bool Word(u32 address, u32& value) in host order, and
// bool Copy(u32 address, void* to, size_t size). Both refuse what cannot be read.
template <class Memory>
Read read_picture(const Memory& guest, Picture& out) {
    constexpr std::uint32_t state = 0x82B5A360, engine = 0x825E12F0, matrix = 0x825C9808;
    constexpr std::uint32_t largest = 4096;
    bool readable = true;
    const auto word = [&](std::uint32_t address) {
        std::uint32_t value = 0;
        readable = guest.Word(address, value) && readable;
        return value;
    };
    const auto real = [&](std::uint32_t address) { return std::bit_cast<float>(word(address)); };

    const auto handle = word(state + 196);
    if (readable && !handle) return Read::closed;
    // BINKFRAMEBUFFERS: the count, both extents, the bank and two sets of four planes.
    const auto banks = word(state + 76), bank = word(state + 96);
    const Extent luma{word(state + 80), word(state + 84)};
    const Extent chroma{word(state + 88), word(state + 92)};
    if (!readable) return Read::unreadable;
    if (banks < 1 || banks > 2 || bank >= banks) return Read::invalid;
    if (!luma.width || !luma.height || luma.width > largest || luma.height > largest || !chroma.width ||
        !chroma.height || chroma.width > luma.width || chroma.height > luma.height)
        return Read::invalid;

    const auto set = state + 100 + bank * 48;
    const std::array extents{luma, chroma, chroma};
    std::array<std::uint32_t, 3> buffer{}, pitch{};
    for (std::uint32_t i = 0; i < 3; ++i) {
        buffer[i] = word(set + i * 12 + 4);
        pitch[i] = word(set + i * 12 + 8);
        if (!readable) return Read::unreadable;
        if (!buffer[i] || pitch[i] < extents[i].width || pitch[i] > 4 * largest) return Read::invalid;
    }

    // Two of the four corners the game draws, in the pixels of its screen.
    const std::array corners{real(state + 200), real(state + 204), real(state + 220), real(state + 244)};
    const auto device = word(word(engine) + 22156);
    const auto wide = word(device + 172), high = word(device + 176);
    std::array<float, 12> colours{};
    for (std::uint32_t i = 0; i < colours.size(); ++i) colours[i] = real(matrix + i * 4);
    if (!readable) return Read::unreadable;
    if (!wide || !high || wide > 4 * largest || high > 4 * largest) return Read::invalid;
    for (const float value : corners)
        if (!std::isfinite(value)) return Read::invalid;
    for (const float value : colours)
        if (!std::isfinite(value)) return Read::invalid;
    if (!(corners[2] > corners[0]) || !(corners[3] > corners[1])) return Read::invalid;

    const auto size = [](Extent e) { return std::size_t{e.width} * e.height; };
    out.planes.resize(size(luma) + 2 * size(chroma));
    auto* to = out.planes.data();
    for (std::uint32_t i = 0; i < 3; ++i)
        for (std::uint32_t y = 0; y < extents[i].height; ++y, to += extents[i].width)
            if (!guest.Copy(buffer[i] + y * pitch[i], to, extents[i].width)) return Read::unreadable;

    out.luma = luma;
    out.chroma = chroma;
    out.rect = {corners[0] / wide, corners[1] / high, corners[2] / wide, corners[3] / high};
    out.matrix = colours;
    return Read::ok;
}

// The latest full-screen picture, from the guest thread to the present thread. A movie owns the
// display from its first picture until it closes.
class Mailbox {
public:
    // Present thread: whether movies can be drawn natively at all.
    void enable() noexcept { enabled_.store(true, std::memory_order_release); }
    void disable() noexcept {
        enabled_.store(false, std::memory_order_release);
        close();
    }
    bool enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

    // Guest thread. A failed read keeps the last picture on the display.
    template <class Memory>
    Read capture(const Memory& guest) {
        auto next = spare();
        const auto result = read_picture(guest, *next);
        if (result == Read::closed) close();
        if (result != Read::ok) return result;
        const std::lock_guard lock(mutex_);
        if (!latest_) ++visit_;
        next->serial = ++serial_;
        latest_ = std::move(next);
        epoch_.store(kEpochBit | visit_, std::memory_order_release);
        return result;
    }

    void close() noexcept {
        const std::lock_guard lock(mutex_);
        epoch_.store(0, std::memory_order_release);
        latest_.reset();
    }

    // Zero without a movie. Unique for each one.
    std::uint64_t epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }

    std::shared_ptr<const Picture> latest() const noexcept {
        const std::lock_guard lock(mutex_);
        return latest_;
    }

private:
    // A picture nobody else holds, so that a held one is never rewritten.
    std::shared_ptr<Picture> spare() {
        const std::lock_guard lock(mutex_);
        for (const auto& picture : pool_)
            if (picture.use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
                return picture;
            }
        return pool_.emplace_back(std::make_shared<Picture>());
    }

    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<Picture>> pool_;
    std::shared_ptr<const Picture> latest_;
    std::uint64_t serial_{}, visit_{};
    std::atomic<std::uint64_t> epoch_{};
    std::atomic<bool> enabled_{};
};

// In place of the game's draw of a picture. The game draws it only while no picture of
// this movie reaches the renderer.
template <class Memory, class Original>
Read draw(Mailbox& box, const Memory& guest, Original&& original) {
    const auto result = box.enabled() ? box.capture(guest) : Read::closed;
    if (!box.epoch()) original();
    return result;
}

}  // namespace n3::movie
