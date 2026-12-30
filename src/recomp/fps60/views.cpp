#include "fps60/views.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace n3::fps60 {
namespace {

constexpr Turn kEndpoint{.numerator = 1, .denominator = 1};

// Group a logical slot together to catch simultaneous generations. A lookup
// must additionally match the generation, including in the previous step.
auto Slot(const Owner& owner) {
  return std::tie(owner.epoch, owner.object, owner.model, owner.part, owner.pass, owner.lod);
}

bool ValidBatch(const Batch& batch) {
  if (!batch.valid || batch.count > batch.turns.size() || batch.restart != (batch.count == 0)) {
    return false;
  }
  for (uint32_t i = 0; i < batch.count; ++i) {
    const auto& turn = batch.turns[i];
    if (!turn.numerator || turn.numerator > turn.denominator ||
        (turn.exact() && i + 1 != batch.count)) {
      return false;
    }
  }
  return true;
}

bool Complete(const InstanceSource& source) {
  constexpr uint64_t kPageSize = 4096;
  if (source.address > std::numeric_limits<uint64_t>::max() - 63) return false;
  const uint64_t first = source.address / kPageSize;
  const uint64_t last = (source.address + 63) / kPageSize;
  const auto& [head, tail] = source.pages;
  if (!head || head->physical_page != first) return false;
  return first == last ? !tail : tail && tail->physical_page == last;
}

}  // namespace

ViewBuilder::ViewBuilder() : variants_(std::make_unique_for_overwrite<Variants[]>(kMaxPoses)) {
  previous_.reserve(kMaxPoses);
  current_.reserve(kMaxPoses);
}

void ViewBuilder::Begin(uint64_t epoch, uint64_t step, Batch batch) {
  const bool follow = state_ == State::Sealed && !batch.restart;
  const bool gap = follow && (epoch != epoch_ || step <= step_ || step - step_ != 1);
  previous_.clear();
  if (follow && !gap) previous_.swap(current_);
  current_.clear();
  epoch_ = epoch;
  step_ = step;
  counts_ = {};
  batch_ = batch;
  state_ = !gap && ValidBatch(batch) ? State::Collecting : State::Rejected;
  if (!follow) batch_.count = 0;
}

bool ViewBuilder::Add(Pose pose) {
  if (state_ == State::Empty || state_ == State::Sealed) return false;
  if (state_ == State::Rejected || pose.owner.epoch != epoch_) {
    ++counts_.discarded;
    return false;
  }
  if (current_.size() == kMaxPoses) {
    counts_.discarded += current_.size() + 1;
    state_ = State::Rejected;
    return false;
  }
  current_.push_back({pose});
  return true;
}

size_t ViewBuilder::Find(const std::vector<Entry>& entries, const Owner& owner) {
  const auto it = std::ranges::lower_bound(entries, Slot(owner), {},
                                           [](const Entry& e) { return Slot(e.pose.owner); });
  if (it == entries.end() || !it->valid || it->pose.owner != owner) return entries.size();
  return static_cast<size_t>(it - entries.begin());
}

bool ViewBuilder::Seal() {
  if (state_ != State::Collecting) return false;
  std::ranges::sort(current_, {}, [](const Entry& e) { return Slot(e.pose.owner); });
  for (size_t i = 0; i < current_.size(); ++i) {
    Entry& entry = current_[i];
    const Pose& pose = entry.pose;
    const auto slot = Slot(pose.owner);
    if ((i && Slot(current_[i - 1].pose.owner) == slot) ||
        (i + 1 < current_.size() && Slot(current_[i + 1].pose.owner) == slot) ||
        !Interpolate(pose, pose, kEndpoint)) {
      ++counts_.discarded;
      continue;
    }
    entry.valid = true;
    const size_t prior = Find(previous_, pose.owner);
    if (prior != previous_.size()) {
      for (uint32_t view = 0; view < batch_.count; ++view) {
        const Turn& turn = batch_.turns[view];
        if (turn.exact()) continue;
        auto world = Interpolate(previous_[prior].pose, pose, turn);
        if (!world) {
          // Freeze this owner across the whole batch, including earlier turns.
          entry.matched = false;
          break;
        }
        variants_[i][view] = *world;
        entry.matched = true;
      }
    }
    if (entry.matched) ++counts_.matched;
    else ++counts_.frozen;
  }
  state_ = State::Sealed;
  return true;
}

std::optional<ViewBuilder::Selection> ViewBuilder::Select(const Owner& owner, uint32_t view) const {
  if (state_ != State::Sealed || (view != kExact && view >= batch_.count)) return std::nullopt;
  const size_t index = Find(current_, owner);
  if (index == current_.size()) return std::nullopt;
  const Entry& entry = current_[index];
  if (!entry.matched || view == kExact || batch_.turns[view].exact()) {
    return Selection{entry.pose.world, false};
  }
  return Selection{variants_[index][view], true};
}

std::optional<Matrix> ViewBuilder::World(const Owner& owner, uint32_t view) const {
  const auto selected = Select(owner, view);
  if (!selected) return std::nullopt;
  return selected->world;
}

std::optional<Matrix> ViewBuilder::Palette(const MatrixInput& bone, const MatrixInput& camera) const {
  if (bone.use != camera.use || bone.use.step != step_ || bone.view != camera.view) {
    return std::nullopt;
  }
  const auto world = World(bone.use.owner, bone.view);
  if (!world) return std::nullopt;
  Matrix result = Multiply(bone.value, Multiply(*world, camera.value));
  for (float value : result) {
    if (!std::isfinite(value)) return std::nullopt;
  }
  return result;
}

bool ViewBuilder::BuildInstance(const InstanceSource& expected, uint32_t view,
                                const InstanceRecord& record,
                                std::span<std::byte, 64> destination) const {
  if (expected.use.step != step_ || record.source != expected || !Complete(expected)) return false;
  const auto selected = Select(expected.use.owner, view);
  if (!selected) return false;
  // Patch a complete local copy only for an associated interior. K and frozen
  // instances retain the source bits, even when the decoded pose differs.
  auto bytes = record.bytes;
  if (selected->patch && !PatchInstance(bytes, selected->world)) return false;
  std::ranges::copy(bytes, destination.begin());
  return true;
}

}  // namespace n3::fps60
