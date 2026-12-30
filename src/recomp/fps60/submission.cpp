#include "fps60/submission.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <tuple>

namespace n3::fps60 {
namespace {

constexpr uint32_t kAttempts = 2048;
constexpr uint64_t kCommands = 8u << 20;
constexpr uint64_t kVariants = 32u << 20;
constexpr uint64_t kRetentionNs = 50'000'000;
constexpr uint64_t kFailedFence = std::numeric_limits<uint64_t>::max();

bool Fits(int64_t now, int64_t deadline, std::optional<uint64_t> cost, uint64_t extra = 0) {
  if (!cost || now > deadline) return false;
  const auto available = static_cast<uint64_t>(deadline) - static_cast<uint64_t>(now);
  return extra <= available && *cost <= available - extra;
}

// Summary of the operations touching one byte interval, in recording order.
struct Content {
  bool inherited = false;   // Unrestored read before any complete definition.
  bool defined = false;
  bool written = false;
  bool persistent = false;  // A possibly surviving write still needs K.
  bool unrestored_partial = false;
};

Content Combine(Content left, Content right) {
  return {left.inherited || (!left.defined && right.inherited),
          left.defined || right.defined,
          left.written || right.written,
          right.persistent || (!right.defined && left.persistent),
          left.unrestored_partial || right.unrestored_partial};
}

}  // namespace

OutputPool::OutputPool(Rate rate)
    : capacity_(rate == Rate::Hz120 || rate == Rate::Hz11988 ? 9 : 5) {}

OutputPool::Slot* OutputPool::Find(Output output) {
  if (output.pool != this || output.slot >= capacity_ || !output.generation) return nullptr;
  auto& slot = slots_[output.slot];
  return slot.generation == output.generation ? &slot : nullptr;
}

bool OutputPool::Reserve(uint32_t count, Decision& decision) {
  std::array<Output, 4> free{};
  uint32_t found = 0;
  if (!count || count > free.size()) return false;
  for (uint32_t i = 0; i < capacity_ && found < count; ++i) {
    const auto& slot = slots_[i];
    if (slot.reserved || slot.painting || slot.refs || slot.write > retired_write_ ||
        slot.read > retired_read_ || slot.generation == std::numeric_limits<uint64_t>::max()) {
      continue;
    }
    free[found++] = {this, i, slot.generation + 1};
  }
  if (found != count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    slots_[free[i].slot] = {.generation = free[i].generation, .reserved = true};
  }
  decision.outputs = free;
  decision.count = count;
  return true;
}

void OutputPool::Cancel(const Decision& decision) {
  // Only a sealed, never committed reservation can reach this path.
  for (uint32_t i = 0; i < decision.count; ++i) {
    slots_[decision.outputs[i].slot].reserved = false;
  }
}

bool OutputPool::Confirm(const Decision& decision, uint64_t series, bool publish) {
  if (series == kFailedFence || series <= last_write_ || series <= retired_write_) return false;
  last_write_ = series;
  for (uint32_t i = 0; i < decision.count; ++i) {
    auto& slot = slots_[decision.outputs[i].slot];
    slot.write = series;
    slot.reserved = false;
    slot.refs = publish ? 1 : 0;
  }
  return true;
}

bool OutputPool::AddRef(Output output) {
  auto* slot = Find(output);
  if (!slot || !slot->refs || slot->refs == std::numeric_limits<uint32_t>::max()) return false;
  ++slot->refs;
  return true;
}

bool OutputPool::Release(Output output) {
  auto* slot = Find(output);
  if (!slot || !slot->refs) return false;
  --slot->refs;
  return true;
}

bool OutputPool::BeginPaint(Output output) {
  auto* slot = Find(output);
  if (!slot || !slot->refs || slot->painting) return false;
  slot->painting = true;
  return true;
}

bool OutputPool::EndPaint(Output output, uint64_t read_series) {
  auto* slot = Find(output);
  if (!slot || !slot->painting || read_series == kFailedFence ||
      read_series <= last_read_ || read_series <= retired_read_) {
    return false;
  }
  slot->read = last_read_ = read_series;
  slot->painting = false;
  return true;
}

void OutputPool::RetirePaint(uint64_t completed) {
  if (completed == kFailedFence) return;
  retired_read_ = std::max(retired_read_, completed);
}

Submission::Submission(OutputPool& pool) : pool_(pool) {
  operations_.reserve(kAttempts);
  edges_.reserve(2 * kAttempts);
}

bool Submission::Begin(uint64_t group, Batch batch, int64_t now_ns) {
  if ((state_ != State::Idle && state_ != State::Finished) || group <= pool_.last_group_) {
    return false;
  }
  pool_.last_group_ = group;
  batch_ = batch;
  decision_ = {};
  veto_ = Cause::None;
  start_ = now_ = now_ns;
  clock_valid_ = true;
  commands_ = variants_ = scene_ = attempts_ = 0;
  persistent_ = false;
  operations_.clear();
  edges_.clear();
  state_ = State::Recording;
  return true;
}

bool Submission::HasCapacity() const {
  return attempts_ < kAttempts && commands_ < kCommands && variants_ < kVariants;
}

bool Submission::WithinLimit(int64_t now_ns) {
  clock_valid_ &= now_ns >= now_;
  if (!clock_valid_) return false;
  now_ = now_ns;
  return HasCapacity() &&
         static_cast<uint64_t>(now_) - static_cast<uint64_t>(start_) < kRetentionNs;
}

Action Submission::Record(int64_t now_ns, Operation op) {
  if (state_ != State::Recording) return Action::Invalid;
  const bool retained = WithinLimit(now_ns);
  if (op.op == Op::Omitted || veto_ == Cause::MissingBody) {
    veto_ = Cause::MissingBody;
    return Action::Incomplete;
  }
  if (veto_ != Cause::None) return Action::Original;
  auto drain = [&](Cause cause) {
    veto_ = cause;
    return Action::DrainPrefix;
  };
  if (!retained || op.command_bytes > kCommands - commands_ ||
      op.variant_bytes > kVariants - variants_) {
    return drain(Cause::Limit);
  }
  if (op.op == Op::Response) return drain(Cause::Response);
  commands_ += op.command_bytes;
  variants_ += op.variant_bytes;
  if (op.op == Op::Progress) return HasCapacity() ? Action::Retain : drain(Cause::Limit);
  ++attempts_;

  const auto& r = op.region;
  if (op.op == Op::Empty && r.begin == r.end) return Action::Retain;
  if ((op.op != Op::Read && op.op != Op::Define && op.op != Op::Preserve) ||
      !r.backing || !r.generation || !r.aspect || r.begin >= r.end) {
    return drain(Cause::Unknown);
  }
  const auto index = static_cast<uint32_t>(operations_.size());
  operations_.push_back(op);
  edges_.push_back({r.begin, index, true});
  edges_.push_back({r.end, index, false});
  return Action::Retain;
}

bool Submission::AnalyzeHistory() {
  // Sweep physical endpoints. A tree over operation indices maintains the
  // chronological result without scanning every operation for every span.
  // Two events per recorded access, log2(kAttempts) merges per event.
  auto key = [&](Edge edge) {
    const auto& r = operations_[edge.index].region;
    return std::tuple{r.backing, r.generation, r.aspect, edge.offset};
  };
  std::ranges::sort(edges_, {}, key);
  std::array<Content, 2 * kAttempts> tree{};
  bool wrote = false;
  for (std::size_t i = 0; i < edges_.size(); ++i) {
    const auto& edge = edges_[i];
    const auto& op = operations_[edge.index];
    const bool write = op.op != Op::Read;
    const bool needs_k = op.history != History::Invariant &&
                         op.history != History::OverwrittenBeforeRead;
    uint32_t node = kAttempts + edge.index;
    tree[node] = edge.start ? Content{!write && !op.restored, op.op == Op::Define,
                                     write, write && needs_k,
                                     op.op == Op::Preserve && !op.restored} : Content{};
    while ((node /= 2) != 0) tree[node] = Combine(tree[2 * node], tree[2 * node + 1]);

    // Apply all changes at the same endpoint before inspecting [here, next).
    if (i + 1 < edges_.size() && key(edge) == key(edges_[i + 1])) continue;
    const auto span = tree[1];
    // K may leave a different subset untouched than the interior did.
    // A full definition anywhere fixes the final bytes, but cannot undo
    // an actual read that already consumed another view's contents.
    if ((span.inherited && span.written) ||
        (span.persistent && !span.defined && span.unrestored_partial)) {
      veto_ = Cause::Inherited;
      return false;
    }
    wrote |= span.written;
    persistent_ |= span.persistent;
  }
  if (!wrote) veto_ = Cause::Unproven;
  return wrote;
}

bool Submission::ScheduleValid() const {
  if (!batch_.valid || batch_.restart || !batch_.count || batch_.count > pool_.capacity_ / 2) {
    return false;
  }
  for (uint32_t i = 0; i < batch_.count; ++i) {
    const auto& turn = batch_.turns[i];
    if (!turn.ordinal || !turn.numerator || turn.numerator > turn.denominator ||
        turn.deadline_ns <= turn.pose_ns || (turn.exact() && i + 1 != batch_.count)) {
      return false;
    }
    if (i) {
      const auto& prev = batch_.turns[i - 1];
      if (turn.ordinal <= prev.ordinal || turn.ordinal - prev.ordinal != 1 ||
          turn.pose_ns <= prev.pose_ns || turn.deadline_ns <= prev.deadline_ns) {
        return false;
      }
    }
  }
  return true;
}

bool Submission::OnTime(int64_t now_ns) const {
  uint64_t extra = 0;
  if (decision_.tail != Tail::None) {
    if (!evidence_.hidden_ns) return false;
    extra = *evidence_.hidden_ns;
  }
  for (uint32_t i = 0; i < batch_.count; ++i) {
    if (!Fits(now_ns, batch_.turns[i].deadline_ns, evidence_.paint_ns[i], extra)) return false;
  }
  return true;
}

void Submission::CountOriginal() {
  decision_.lost = batch_.count;
  if (!clock_valid_ || !decision_.count || !ScheduleValid()) return;
  const auto& last = batch_.turns[batch_.count - 1];
  if (last.exact() && Fits(now_, last.deadline_ns, evidence_.original_ns)) --decision_.lost;
}

void Submission::Original(Cause cause) {
  decision_ = {Decision::Original, cause};
  if (evidence_.surface && !pool_.Reserve(1, decision_)) decision_.cause = Cause::Capacity;
  CountOriginal();
}

void Submission::Incomplete(Cause cause) {
  decision_ = {Decision::Incomplete, cause, batch_.count};
  state_ = State::Finished;
}

Decision Submission::Seal(int64_t now_ns, Evidence evidence) {
  if (state_ != State::Recording) return decision_;
  if (!evidence.complete || veto_ == Cause::MissingBody) {
    Incomplete(Cause::MissingBody);
    return decision_;
  }
  evidence_ = evidence;
  state_ = State::Sealed;
  const bool retained = WithinLimit(now_ns);
  if (!evidence.surface) {
    Original(Cause::NoSurface);
  } else if (veto_ != Cause::None) {
    Original(veto_);
  } else if (!retained) {
    Original(Cause::Limit);
  } else if (!ScheduleValid() || (batch_.count == 1 && batch_.turns[0].exact())) {
    Original(Cause::Schedule);
  } else if (!evidence.views_proven) {
    Original(Cause::Unproven);
  } else if (!AnalyzeHistory()) {
    Original(veto_);
  } else {
    decision_ = {Decision::Views};
    if (persistent_ && !batch_.turns[batch_.count - 1].exact()) {
      decision_.tail = evidence.exact_producers ? Tail::Producers : Tail::FullK;
    }
    if (decision_.tail != Tail::None && !evidence.hidden_credit) {
      Original(Cause::HistoryCredit);
    } else if (!OnTime(now_ns)) {
      Original(Cause::Deadline);
    } else if (!pool_.Reserve(batch_.count, decision_)) {
      Original(Cause::Capacity);
    }
  }
  return decision_;
}

bool Submission::Commit(int64_t now_ns, Preparation preparation) {
  if (state_ != State::Sealed) return false;
  const bool retained = WithinLimit(now_ns);
  if (preparation != Preparation::Verified) {
    Fail();
    return false;
  }
  if (decision_.kind == Decision::Views) {
    if (!retained || !OnTime(now_ns)) {
      pool_.Cancel(decision_);
      Original(retained ? Cause::Deadline : Cause::Limit);
      return false;  // Prepare autonomous K from scratch before committing it.
    }
  } else {
    CountOriginal();
  }
  committed_ = decision_;
  state_ = State::Committed;
  return true;
}

Decision Submission::Fail() {
  if (state_ == State::Committed) {
    decision_ = {Decision::Aborted, Cause::EmissionFailed, batch_.count};
    state_ = State::Aborted;
  } else if (state_ == State::Sealed) {
    pool_.Cancel(decision_);
    if (decision_.kind == Decision::Views) Original(Cause::PreparationFailed);
    else Incomplete(Cause::PreparationFailed);
  } else if (state_ == State::Recording) {
    Incomplete(Cause::MissingBody);
  }
  return decision_;
}

bool Submission::ConfirmScene(uint64_t write_series) {
  if (state_ != State::Committed && state_ != State::Aborted) return false;
  if (!pool_.Confirm(committed_, write_series, state_ == State::Committed)) {
    Fail();
    return false;
  }
  scene_ = write_series;
  state_ = State::Signaled;
  return true;
}

bool Submission::Retire(uint64_t completed) {
  if (state_ != State::Signaled || completed == kFailedFence || completed < scene_) return false;
  pool_.retired_write_ = std::max(pool_.retired_write_, completed);
  state_ = State::Finished;
  return true;
}

}  // namespace n3::fps60
