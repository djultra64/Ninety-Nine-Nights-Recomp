#pragma once

#include "fps60/timeline.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace n3::fps60 {

struct Region {
  // Canonical physical identity across aliases. Zero IDs mean unknown.
  uint64_t backing = 0, generation = 0, aspect = 0;
  uint64_t begin = 0, end = 0;  // [begin, end), in bytes
};

enum class Op {
  Unknown, Read, Define, Preserve, Empty, Omitted, Response, Progress
};
enum class History { Persistent, Invariant, OverwrittenBeforeRead };

struct Operation {
  // Define writes every byte. Preserve may write any subset and proves
  // no coverage. Record an actual destination read separately, first.
  Op op = Op::Unknown;
  Region region;
  // Restoration or isolation guarantees the same initial bytes in every
  // view (including K) for this Read or the bytes left untouched by Preserve.
  bool restored = false;
  // Invariant must prove identical coverage as well as identical contents.
  History history = History::Persistent;
  uint64_t command_bytes = 0, variant_bytes = 0;
};

enum class Action { Retain, DrainPrefix, Original, Incomplete, Invalid };
enum class Preparation { Rejected, Verified };
enum class Tail { None, FullK, Producers };

struct Evidence {
  bool complete = false;  // Exact body including any prefix already issued.
  bool surface = false;   // Swap with a valid front surface.
  bool views_proven = false;  // Inputs, control flow, ownership, barriers and base credit.
  bool hidden_credit = false;
  bool exact_producers = false;  // Complete subset and dependencies for ALL surviving writes.
  // Conservative durations from the decision point through each paint,
  // including queue debt and all visible work. hidden_ns is the extra
  // cost of the proven subset, otherwise the cost of the entire hidden K.
  std::array<std::optional<uint64_t>, 4> paint_ns{};
  std::optional<uint64_t> original_ns, hidden_ns;
};

enum class Cause {
  None, Schedule, Limit, Unknown, Inherited, Response, MissingBody, NoSurface,
  Unproven, HistoryCredit, Deadline, Capacity, PreparationFailed, EmissionFailed
};

class OutputPool;
struct Output {
  const OutputPool* pool = nullptr;
  uint32_t slot = 0;
  uint64_t generation = 0;
};

struct Decision {
  enum Kind { Original, Views, Incomplete, Aborted };
  Kind kind = Incomplete;
  Cause cause = Cause::None;
  uint32_t lost = 0;
  Tail tail = Tail::None;  // Exact work after the visible views, without painting.
  // Private recording targets until ConfirmScene. Original may have zero
  // outputs (exact work only) or one K, independent of the scheduled turns.
  uint32_t count = 0;
  std::array<Output, 4> outputs{};
};

// One pool per device lifetime. Serialize calls, including those made by
// Submission. The pool owns metadata only and outlives all its handles.
class OutputPool {
 public:
  explicit OutputPool(Rate rate);
  OutputPool(const OutputPool&) = delete;
  OutputPool& operator=(const OutputPool&) = delete;

  // ConfirmScene publishes one reference per output on success. Dropping
  // that reference does not retire an in-flight write or paint.
  // Each timeline uses increasing series. Zero and UINT64_MAX are reserved.
  bool AddRef(Output output);
  bool Release(Output output);
  bool BeginPaint(Output output);
  bool EndPaint(Output output, uint64_t read_series);
  void RetirePaint(uint64_t completed);

 private:
  friend class Submission;
  struct Slot {
    uint64_t generation = 0, write = 0, read = 0;
    uint32_t refs = 0;
    bool reserved = false, painting = false;
  };
  Slot* Find(Output output);
  bool Reserve(uint32_t count, Decision& decision);
  void Cancel(const Decision& decision);
  bool Confirm(const Decision& decision, uint64_t series, bool publish);

  std::array<Slot, 9> slots_{};
  uint32_t capacity_;
  uint64_t last_group_ = 0, last_write_ = 0, last_read_ = 0;
  uint64_t retired_write_ = 0, retired_read_ = 0;
};

class Submission {
 public:
  explicit Submission(OutputPool& pool);
  Submission(const Submission&) = delete;
  Submission& operator=(const Submission&) = delete;

  // Group IDs increase across all producers/epochs in this pool. Use a
  // separate Submission for another group while its scene is in flight.
  bool Begin(uint64_t group, Batch batch, int64_t now_ns);
  // Call before each optional reservation, and use Progress without a swap.
  // Each access or Empty charges one attempt, conservatively even when
  // several regions belong to the same draw. Charge byte deltas only once.
  // An exact fit can finish intact. Check the next safe boundary with
  // Progress even if no bytes were added. Seal also checks this boundary.
  // DrainPrefix transfers the exact prefix once, at the next safe boundary.
  // Subsequent Original operations and the final close cover only the suffix.
  Action Record(int64_t now_ns, Operation operation);
  Decision Seal(int64_t now_ns, Evidence evidence);
  Decision decision() const { return decision_; }

  // Only true authorizes one emission. Revalidate the sealed recording,
  // generations, device, epoch and cost bounds immediately before Commit.
  // On false inspect decision() before preparing any fallback.
  [[nodiscard]] bool Commit(int64_t now_ns, Preparation preparation);
  Decision Fail();
  // Supply a checked scene signal after all submissions, or a checked
  // drain after an abort. Without it the reservation stays quarantined.
  bool ConfirmScene(uint64_t write_series);
  bool Retire(uint64_t completed);

 private:
  enum class State { Idle, Recording, Sealed, Committed, Aborted, Signaled, Finished };
  struct Edge {
    uint64_t offset;
    uint32_t index;
    bool start;
  };

  bool HasCapacity() const;
  bool WithinLimit(int64_t now_ns);
  bool ScheduleValid() const;
  bool AnalyzeHistory();
  bool OnTime(int64_t now_ns) const;
  void Original(Cause cause);
  void Incomplete(Cause cause);
  void CountOriginal();

  OutputPool& pool_;
  State state_ = State::Idle;
  Batch batch_;
  Evidence evidence_;
  Decision decision_, committed_;
  Cause veto_ = Cause::None;
  int64_t start_ = 0, now_ = 0;
  bool clock_valid_ = false;
  uint64_t commands_ = 0, variants_ = 0, scene_ = 0;
  uint32_t attempts_ = 0;
  std::vector<Operation> operations_;
  std::vector<Edge> edges_;
  bool persistent_ = false;
};

}  // namespace n3::fps60
