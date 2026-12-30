#pragma once

#include "fps60/submission.h"
#include "fps60/views.h"

#include <filesystem>
#include <iosfwd>

#ifdef N3_FPS60_SDK
#include "fps60/actors.h"
#include "fps60/scene.h"
#include <rex/gpu/frame_control.h>
#endif

namespace n3::fps60 {

// One process clock for guest, MMIO and (later) command processor observations.
int64_t NowNs();

struct Bank {
  uint32_t ready, engine, index, serial, stop, thread;
  bool SameChannel(const Bank& other) const {
    return ready == other.ready && engine == other.engine && stop == other.stop &&
           thread == other.thread;
  }
  bool operator==(const Bank&) const = default;
};

// Captured by U. D must not re-read mutable state from the next prologue.
struct Phase {
  uint32_t mode = 0, state = 0, flags = 0;
  bool Mission() const { return mode == 1 && state == 3 && !flags; }
};

struct Ticket {
  uint64_t epoch = 0, update = 0;
  Bank bank{};
  double delta = 0;
  Phase phase{};
  uint32_t free = 0;
#ifdef N3_FPS60_SDK
  actors::Token actors_token{};
#endif
};

struct Tag {
  uint64_t epoch = 0, update = 0, draw = 0;
};

enum class Scene { Unknown, Menu, Loading, Movie, Full };
struct Draw {
  Tag tag;
  Ticket ticket;
  int64_t entry_ns = 0;
  Scene scene = Scene::Unknown;
  uint32_t cameras = 0, worlds = 0, instances = 0;
  Batch planned{};
};

enum class Gap {
  Boundary, Scene, Memory, Delta, Handoff, Contention, Capacity, Sequence, Count
};
enum class Kind {
  Update, Updated, Physics, Ready, Wait, Release, Draw, Full, Short, DrawEnd,
  Swap, Swapped, QueryBegin, QueryEnd, Publish, Pair, Published, Camera,
  World, Prepared, Insert, Instance, Flush, Missing, Schedule, Turn, Deadline,
  Ring, Boundary, Mode,
#ifdef N3_FPS60_SDK
  OwnerSet, Pieces, Motion, CameraPair, GeometryLoss, VertexInputs, VertexForms, VertexLenses,
  VertexWindow, InstanceMotion, RootMotion,
  Sdk, Count = Sdk + static_cast<int>(rex::gpu::frame::Event::Count)
#else
  Count
#endif
};

// Evidence that could not be established. Separate from a broken time series.
enum class Missing {
  Publication, Packet, Owner, Generation, Camera, World, Instance, Upload,
  QueryResult, QueryProducer, Scope, Count
};

using Fields = std::array<uint64_t, 4>;
using Block = std::array<std::byte, 64>;

struct Observation {
  Batch batch;
  PoseCounts poses;
  Decision decision;
};

// One title lifetime. No state, sample storage or outputs in disabled mode.
// Producers never wait for one another. Export only after all writers stop.
class Control {
 public:
  explicit Control(bool enabled, bool variants = false);
  ~Control();
  void Arm(int64_t ns);
  bool Window(int64_t ns) const;
  bool Detail(int64_t ns) const;
  uint64_t Next();
  static constexpr uint64_t kEarlyQueries = 16;
  uint64_t NextQuery();
  uint64_t Epoch() const;
  uint64_t Gaps() const;
  void Break(Gap reason);
  void Unproven(Missing reason, uint64_t count = 1);

  // Only the ready semaphore transfers an update to the drawing thread.
  // A ticket describes a candidate, never evidence of a completed GPU group.
  bool Publish(Ticket ticket);
  void RetireChannel(uint32_t ready, uint32_t thread);
  Ticket Take(Bank acquired);
  void ObserveShort(Draw* draw, uint32_t caller, bool inside_full);
  // Call only for an operation whose opening event was recorded.
  Observation FinishDraw(const Draw& draw, int64_t end_ns, std::span<const Pose> verified);

  bool Record(int64_t ns, Tag tag, Kind kind, Fields fields = {});
  bool Query(uint64_t ordinal, int64_t ns, Tag tag, Kind kind, Fields fields);
  bool Sample(int64_t ns, Tag tag, Kind kind, Fields fields, const Block& block);
#ifdef N3_FPS60_SDK
  actors::Tracker& Actors();
  bool Variants() const;
  void SamplePixels();
  scene::Frame* BeginScene(const Draw& step);
  void SealScene(scene::Frame& frame, Draw& step, uint32_t uploaded, uint64_t swap);
  void AbandonScene(scene::Frame& frame, actors::Token token);
  bool Build(rex::gpu::frame::Views& views);
  void Vertices(Tag tag, const rex::gpu::frame::VertexInputs& inputs);
  void DrainGeometry();
  bool Gpu(rex::gpu::frame::Event kind, Tag tag, Fields fields);
  void LinkQuery(uint64_t id, uint64_t ordinal, Tag tag, int64_t end);
  bool Early() const;
#endif
  bool Export(std::ostream& out) const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Host-only lifetime, outside guest execution. A publication remains an
// intention even when MMIO observes its ID synchronously on this thread.
bool StartControl(const std::filesystem::path& trace, const std::filesystem::path& arm,
                  bool variants = false);
bool StopControl();
Control* ActiveControl();
uint64_t PublishingId();
#ifdef N3_FPS60_SDK
bool InstallGpu(Control& control);
void RemoveGpu();
void EndGuestObservation();
#endif

}  // namespace n3::fps60
