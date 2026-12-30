#include "../src/recomp/fps60/mission_drops.h"

#include <cassert>
#include <unordered_map>

using namespace n3::mission;
using namespace n3::mission::detail;

struct Memory {
    std::unordered_map<std::uint64_t, std::uint32_t> words;
    bool race{};
    mutable unsigned header_reads{};

    bool Word(std::uint64_t address, std::uint32_t& word) const {
        const auto value = words.find(address);
        if (value == words.end()) return false;
        word = value->second;
        return true;
    }

    bool Copy(std::uint64_t address, void* out, std::size_t bytes) const {
        auto* destination = static_cast<std::byte*>(out);
        const bool changed = address == kActorsFirst && ++header_reads == 2 && race;
        for (std::size_t i = 0; i < bytes; i += 4) {
            std::uint32_t word;
            if (!Word(address + i, word)) return false;
            if (changed && i == 4) word += 12;
            const auto encoded = std::bit_cast<std::array<std::byte, 4>>(std::byteswap(word));
            std::copy(encoded.begin(), encoded.end(), destination + i);
        }
        return true;
    }
};

int main() {
    constexpr std::uint32_t engine = 0x90000000, actors = 0x90020000;
    constexpr std::uint32_t entity = 0x90030000, graphics = 0x90040000, object = 0x90050000;
    constexpr std::uint32_t handle = 0x80000, graphic = 1, serial = 11;
    UnitStep step{};
    step.ready = true;
    step.step = {engine, 1, serial, 0, 0};
    step.objects = {graphics, 2};
    step.actors = actors;
    step.actor_count = 2;
    step.published.Add(graphic);
    step.posed.Add(graphic);

    Memory read{{
        {kEngine, engine}, {kWriteBank, 0}, {kGlobalSerial, serial},
        {engine + 20396, serial}, {kPlayerHandle, 0}, {kPlayerActor, 0},
        {engine + 66268, 2}, {engine + 66272, graphics},
        {kActorsFirst, actors}, {kActorsFirst + 4, actors + 24},
        {actors, handle}, {actors + 4, entity}, {actors + 8, 0},
        {actors + 12, handle + 1}, {actors + 16, 0}, {actors + 20, 0},
        {entity, kInventoryDropClass}, {entity + 16, graphic},
        {entity + 160, 0x01000100}, {entity + 164, handle}, {entity + 168, entity},
        {entity + 192, 49}, {entity + 196, 200}, {entity + 200, 0}, {entity + 204, 10},
        {graphics + 4, object}, {object + 8, graphic},
    }};
    for (unsigned i = 0; i < 16; ++i)
        read.words[object + 80 + i * 4] = std::bit_cast<std::uint32_t>(i == 12 ? 42.f : float(i % 5 == 0));

    unsigned emitted = 0;
    auto emit = [&](const InventoryDrop& drop) {
        assert(drop.handle == handle && drop.graphic == graphic && drop.object == object && drop.item == 49);
        assert(drop.age == 10 && drop.lifetime == 200);
        ++emitted;
    };
    ReadInventoryDrops(read, step, emit);
    assert(emitted == 1);

    read.header_reads = 0;
    read.race = true;
    ReadInventoryDrops(read, step, emit);
    assert(emitted == 1);
}
