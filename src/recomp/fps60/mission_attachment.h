#pragma once

#include "mission_player.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace n3::mission {

// The update thread owns the batch through the synchronous offer_world call.
class AttachmentCapture {
 public:
  struct Statistics {
    std::uint32_t writes{}, rejected{}, roots{};
    bool bank_valid{};
  };

  EffectLinks effects;

  void begin_update(bool update) noexcept {
    effects.clear();
    const bool nested = stage_ != Stage::idle;
    clear();
    stats_ = {};
    if (update && !nested) stage_ = Stage::update;
  }

  void clear() noexcept {
    for (auto& root : std::span(roots_).first(count_)) root = {};
    count_ = 0;
    body_ = body_id_ = joints_ = 0;
    step_ = {};
    objects_ = {};
    stage_ = Stage::idle;
  }

  template<class Memory>
  void begin_preparation(const Memory& read, std::uint32_t engine) noexcept {
    if (stage_ != Stage::update || !read_player(read, engine)) {
      clear();
      return;
    }
    stage_ = Stage::preparing;
  }

  void finish_preparation() noexcept {
    if (stage_ == Stage::preparing) stage_ = Stage::prepared;
  }

  bool preparing_body(std::uint32_t body) const noexcept {
    return stage_ == Stage::preparing && body == body_;
  }

  template<class Memory>
  PlayerAttachmentRoot child(const Memory& read, std::uint32_t object, std::uint32_t index,
                             std::uint32_t stack) noexcept {
    PlayerAttachmentRoot candidate{};
    if (read_child(read, object, index, stack, candidate)) return candidate;
    ++stats_.rejected;
    return {};
  }

  template<class Memory>
  void written(const Memory& read, PlayerAttachmentRoot candidate, std::uint32_t destination) noexcept {
    if (!candidate.object) return;
    const auto bank_base = std::uint64_t{candidate.object} + 64 * step_.bank;
    if (stage_ != Stage::preparing || destination != bank_base || !same_object(read, candidate) ||
        !root_matrix(read, candidate)) {
      ++stats_.rejected;
      return;
    }
    for (auto& previous : std::span(roots_).first(count_)) {
      if (previous.id != candidate.id) continue;
      previous = candidate;
      ++stats_.writes;
      return;
    }
    if (count_ == roots_.size()) {
      ++stats_.rejected;
      clear();
      return;
    }
    roots_[count_++] = candidate;
    ++stats_.writes;
  }

  template<class Memory>
  void seal(const Memory& read) noexcept {
    detail::Step finished{};
    std::uint32_t body_id, body, table;
    if (stage_ != Stage::prepared || detail::ReadStep(read, finished) != Status::ok ||
        !detail::ReadPlayerPair(read, finished.handle, finished.actor) || finished != step_ || !read.Word(std::uint64_t{step_.actor} + 16, body_id) || body_id != body_id_ ||
        !read.Word(std::uint64_t{step_.engine} + 66272, table) || table != objects_.table ||
        !detail::Resolve(read, objects_, body_id, body) || body != body_) {
      clear();
      return;
    }

    // Discard any root overwritten or reassigned between prepare and ready.
    std::size_t kept = 0;
    for (const auto& root : std::span(roots_).first(count_)) {
      auto current = root;
      if (!same_object(read, root) || !root_matrix(read, current) || current.matrix != root.matrix) {
        ++stats_.rejected;
        continue;
      }
      roots_[kept++] = root;
    }
    for (auto& root : std::span(roots_).subspan(kept, count_ - kept)) root = {};
    count_ = kept;
    stats_.roots = static_cast<std::uint32_t>(count_);
    stats_.bank_valid = true;
    stage_ = Stage::sealed;
  }

  PlayerAttachmentFrame frame() const noexcept {
    if (stage_ != Stage::sealed) return {};
    return {step_, body_, std::span(roots_).first(count_), &effects};
  }

  Statistics stats() const noexcept { return stats_; }

 private:
  enum class Stage { idle, update, preparing, prepared, sealed };

  template<class Memory>
  bool read_player(const Memory& read, std::uint32_t engine) noexcept {
    if (!engine || !read.Word(detail::kEngine, step_.engine) || step_.engine != engine ||
        !read.Word(detail::kWriteBank, step_.bank) || step_.bank > 1 ||
        !read.Word(detail::kGlobalSerial, step_.serial) ||
        !detail::ReadPlayerPair(read, step_.handle, step_.actor)) return false;

    std::uint32_t serial, handle, self, type, actor_table;
    const std::uint64_t actor = step_.actor;
    if (!read.Word(std::uint64_t{engine} + 20392 + 4 * step_.bank, serial) || serial != step_.serial ||
        !read.Word(actor + 164, handle) || handle != step_.handle ||
        !read.Word(actor + 168, self) || self != step_.actor ||
        !read.Word(actor + 1104, type) || type < 1001 || type > 1007 || type == detail::kInphyyType ||
        !read.Word(actor, actor_table) || actor_table != detail::kPlayerVtables[type - 1001] ||
        !read.Word(actor + 16, body_id_) ||
        !read.Word(std::uint64_t{engine} + 66268, objects_.count) ||
        !read.Word(std::uint64_t{engine} + 66272, objects_.table) ||
        !objects_.table || objects_.count > detail::kObjectCapacity ||
        !detail::Resolve(read, objects_, body_id_, body_)) return false;

    std::uint32_t table, skeleton;
    return read.Word(body_, table) && (table == 0x82050AE0 || table == 0x82051F88) &&
           read.Word(std::uint64_t{body_} + 220, skeleton) && skeleton &&
           read.Word(std::uint64_t{skeleton} + 12, joints_) &&
           joints_ && joints_ <= kPlayerMatrices;
  }

  template<class Memory>
  bool read_child(const Memory& read, std::uint32_t object, std::uint32_t index,
                  std::uint32_t stack, PlayerAttachmentRoot& out) const noexcept {
    const std::uint64_t body = body_;
    const std::uint64_t graphic = object;
    std::uint32_t count, type, table, skeleton, nodes, node, palette;
    if (!object || !stack || index >= 12 ||
        !read.Word(body + 544, count) || count > 12 || index >= count ||
        !read.Word(body + 548 + 4 * index, out.id) ||
        !read.Word(body + 596 + 4 * index, out.joint) || out.joint >= joints_ ||
        !read.Word(graphic + 12, type) || type != 0 ||
        !read.Word(graphic, table) ||
        (table != 0x820512B0 && table != 0x82051A20 && table != 0x82051098) ||
        !read.Word(graphic + 144, out.model) || !out.model) return false;
    out.object = object;
    if (!same_object(read, out) ||
        !read.Word(body + 376 + 4 * step_.bank, palette) || !palette ||
        !read.Word(body + 220, skeleton) || !skeleton ||
        !read.Word(std::uint64_t{skeleton} + 20, nodes) || !nodes ||
        !read.Word(std::uint64_t{nodes} + 4 * out.joint, node) || !node) return false;

    // The register carrying the joint is reused before the setter. Compare
    // the operands actually saved by 8229E898 with this joint's live sources.
    const std::uint64_t frame = stack;
    std::array<std::byte, 2 * sizeof(Matrix)> used;
    std::array<std::byte, sizeof(Matrix)> input;
    return read.Copy(frame + 160, used.data(), used.size()) &&
           read.Copy(std::uint64_t{palette} + sizeof(Matrix) * out.joint, input.data(), input.size()) &&
           std::equal(input.begin(), input.end(), used.begin()) &&
           read.Copy(std::uint64_t{node} + 688, input.data(), input.size()) &&
           std::equal(input.begin(), input.end(), used.begin() + sizeof(Matrix));
  }

  template<class Memory>
  bool same_object(const Memory& read, const PlayerAttachmentRoot& root) const noexcept {
    std::uint32_t object, model;
    return detail::Resolve(read, objects_, root.id, object) && object == root.object &&
           read.Word(std::uint64_t{object} + 144, model) && model == root.model;
  }

  template<class Memory>
  bool root_matrix(const Memory& read, PlayerAttachmentRoot& root) const noexcept {
    bool finite;
    return detail::ReadMatrices(read, std::uint64_t{root.object} + 16 + 64 * step_.bank,
                                &root.matrix, 1, finite) && finite;
  }

  std::array<PlayerAttachmentRoot, 12> roots_{};
  std::size_t count_{};
  detail::Step step_{};
  detail::Objects objects_{};
  std::uint32_t body_{}, body_id_{}, joints_{};
  Statistics stats_{};
  Stage stage_{Stage::idle};
};

inline thread_local AttachmentCapture attachments;

}  // namespace n3::mission
