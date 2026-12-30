#pragma once

#include "fps60/pose.h"

#include <memory>
#include <vector>

namespace n3::fps60 {

// The caller identifies a single effective use within the step, including
// repeated executions of the same draw. The owner alone cannot identify it.
struct Consumption {
  Owner owner;
  uint64_t step, consumer;
  bool operator==(const Consumption&) const = default;
};

struct MatrixInput {
  Consumption use;
  uint32_t view;
  Matrix value;
};

struct PageVersion {
  uint64_t physical_page, generation, version;
  bool operator==(const PageVersion&) const = default;
};

struct InstanceSource {
  Consumption use;
  uint64_t address;  // Physical byte address. Pages are numbered in units of 4 KiB.
  std::array<std::optional<PageVersion>, 2> pages;
  bool operator==(const InstanceSource&) const = default;
};

struct InstanceRecord {
  InstanceSource source;
  std::array<std::byte, 64> bytes;
};

// Per capture, after Seal. Counts input poses, never draws or vertices.
struct PoseCounts {
  size_t matched = 0, frozen = 0, discarded = 0;
};

class ViewBuilder {
 public:
  static constexpr size_t kMaxPoses = 2048;
  static constexpr uint32_t kExact = Batch{}.turns.size();  // K outside the scheduled slots.

  ViewBuilder();
  void Begin(uint64_t epoch, uint64_t step, Batch batch);
  bool Add(Pose pose);  // Queues a candidate. Uniqueness is decided at Seal.
  bool Seal();
  PoseCounts Counts() const { return counts_; }

  // View indices start at zero. The first good capture after a break only
  // seeds history and provides kExact, even when the clock has advanced.
  std::optional<Matrix> World(const Owner& owner, uint32_t view) const;
  std::optional<Matrix> Palette(const MatrixInput& bone, const MatrixInput& camera) const;
  bool BuildInstance(const InstanceSource& expected, uint32_t view, const InstanceRecord& record,
                     std::span<std::byte, 64> destination) const;

 private:
  enum class State { Empty, Collecting, Sealed, Rejected };
  struct Entry {
    Pose pose;
    bool valid = false, matched = false;
  };
  struct Selection {
    const Matrix& world;
    bool patch;
  };
  using Variants = std::array<Matrix, kExact>;

  static size_t Find(const std::vector<Entry>& entries, const Owner& owner);
  std::optional<Selection> Select(const Owner& owner, uint32_t view) const;

  std::vector<Entry> previous_, current_;
  std::unique_ptr<Variants[]> variants_;
  State state_ = State::Empty;
  uint64_t epoch_ = 0, step_ = 0;
  Batch batch_;
  PoseCounts counts_;
};

}  // namespace n3::fps60
