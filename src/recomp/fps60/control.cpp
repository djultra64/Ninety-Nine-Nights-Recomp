#include "fps60/control.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <thread>
#include <vector>

namespace n3::fps60 {
namespace {

constexpr const char* kNames[] = {
    "update", "updated", "physics", "ready", "wait", "release", "draw", "full", "short",
    "draw_end", "swap", "swapped", "query_begin", "query_end", "publish", "pair", "publish_return",
    "camera", "world", "prepared", "insert", "instance", "flush", "missing", "schedule", "turn",
    "deadline", "ring", "boundary", "mode",
#ifdef N3_FPS60_SDK
    "owner_set", "pieces", "motion", "camera_pair", "geometry_loss",
    "vertex_inputs", "vertex_forms", "vertex_lenses", "vertex_window", "instance_motion", "root_motion",
    "rb", "mmio", "ib", "ib_range", "work", "swap_packet", "surface", "mail", "mail_drop",
    "paint", "paint_end", "present", "present_end", "sdk_gap", "occlusion", "answer", "access",
    "close", "submit", "signal", "retire", "gpu_clock", "gpu_time",
    "scene", "skin", "variant", "replay", "output", "pixels", "scene_input",
    "match", "pose_loss", "remap", "coverage", "pipeline_wait",
#endif
};
constexpr const char* kMissing[] = {
    "publication", "packet", "owner", "generation", "camera", "world", "instance",
    "upload", "query_result", "query_producer", "scope"};
static_assert(std::size(kMissing) == size_t(Missing::Count));
constexpr const char* kGaps[] = {"boundary", "scene", "memory", "delta", "handoff", "contention",
                                "capacity", "sequence"};
static_assert(std::size(kNames) == size_t(Kind::Count));
static_assert(std::size(kGaps) == size_t(Gap::Count));

struct Operation {
  Kind begin, end;
};
constexpr Operation kOperations[] = {
    {Kind::Update, Kind::Updated}, {Kind::Draw, Kind::DrawEnd}, {Kind::Swap, Kind::Swapped},
    {Kind::QueryBegin, Kind::QueryEnd}, {Kind::Publish, Kind::Published}};

struct Event {
  int64_t ns;
  uint64_t sequence;
  Tag tag;
  Kind kind;
  Fields fields;
};

// Disjoint append-only slots. No reader until shutdown, no wrap or retry.
struct Lane {
  explicit Lane(size_t count)
      : capacity(count), events(std::make_unique_for_overwrite<Event[]>(count)) {}
  const size_t capacity;
  std::unique_ptr<Event[]> events;
  std::atomic<size_t> used{0};

  size_t Size() const { return std::min(used.load(), capacity); }
  size_t Lost() const { return used.load() - Size(); }
};

struct TryGuard {
  explicit TryGuard(std::atomic_flag& lock) : flag(lock), acquired(!flag.test_and_set()) {}
  ~TryGuard() {
    if (acquired) flag.clear();
  }
  std::atomic_flag& flag;
  bool acquired;
};

#ifdef N3_FPS60_SDK
using GpuEvent = rex::gpu::frame::Event;
constexpr Kind SdkKind(GpuEvent event) {
  return static_cast<Kind>(size_t(Kind::Sdk) + size_t(event));
}
struct QueryLink {
  uint64_t id, ordinal;
  Tag tag;
  int64_t end;
  bool written = false;
};
#endif
constexpr size_t kDetail = 196608;
constexpr int64_t kDisarmed = -1;

}  // namespace

struct Control::State {
#ifdef N3_FPS60_SDK
  struct Stream {
    struct Slot {
      // 0 idle, 1 owned by D, 2 owned by CP, else published swap+3.
      std::atomic<uint64_t> status{};
      scene::Frame frame;
    };
    Slot slots[4];
    Slot* previous = nullptr;
    actors::Token token;
    std::atomic_flag writer{};
    // Give the GPU a full 25 ms from D on the earliest (1/3) turn.
    Timeline timeline{Rate::Hz60, 16'666'667, Timeline::Drift::FollowSteps};
    std::array<actors::Motion, 4096> motion;
  };
  std::unique_ptr<Stream> live;
  bool sample_pixels = false;
  explicit State(bool variants) : live(variants ? std::make_unique<Stream>() : nullptr),
                                  actors(variants) {}
#else
  explicit State(bool) {}
#endif
  void Discard(Ticket ticket) {
#ifdef N3_FPS60_SDK
    actors.Lose(ticket.actors_token);
#endif
  }
  void DropQueue() {
    while (pending) Discard(queue[--pending]);
  }
  std::atomic<int64_t> start{kDisarmed};
  std::atomic<uint64_t> epoch{1}, next{1}, queries{0}, sequence{1};
  std::atomic<uint64_t> gaps[size_t(Gap::Count)]{};
  std::atomic<uint64_t> missing[size_t(Missing::Count)]{};
  std::atomic<uint64_t> clipped[std::size(kOperations)]{};
  std::atomic_flag transferring{}, drawing{};
  std::array<Ticket, 2> queue{};
  size_t pending = 0;
  uint64_t joined_epoch = 0, skipped_epoch = 0;
  Timeline timeline{Rate::Hz60, 0};
  ViewBuilder views;
  OutputPool pool{Rate::Hz60};
  Submission submission{pool};
  Ticket last;
  uint64_t candidates = 0;

  // One scene can publish more than 35 IBs, with four host marks each.
#ifdef N3_FPS60_SDK
  // Live frames use their own current/previous slots. There is no shutdown
  // reconstruction, so don't reserve the passive capture and register prefix.
  const size_t detail_capacity = live ? 0 : kDetail;
#else
  const size_t detail_capacity = kDetail;
#endif
  Lane early{2 * kEarlyQueries}, light{131072}, detail{detail_capacity};
#ifdef N3_FPS60_SDK
  struct GeometryStep {
    Tag tag;
    int64_t ns;
    actors::Token token;
    uint32_t serial;
    Turn interior;
  };
  actors::Tracker actors;
  struct Registers {
    Tag tag;
    uint64_t used[4];
    uint32_t fetch_used[3], floats[1024], fetches[192];
    bool dynamic;
  };
  // A bounded prefix is enough to distinguish the constant forms without
  // adding per-draw CSV traffic or sorting while the game is running.
  static constexpr size_t kRegisterLimit = 8192;
  std::unique_ptr<Registers[]> registers =
      live ? nullptr : std::make_unique<Registers[]>(kRegisterLimit);
  std::atomic<size_t> observed_draws{};
  std::array<GeometryStep, 128> geometry{};
  size_t geometry_size = 0;
  // At most 327680 extra CSV records. No SDK index ever addresses blocks.
  Lane sdk_early{1024}, sdk_light{96256}, sdk_detail{live ? 0u : 230400u};
  std::array<QueryLink, 4096> links{};
  std::atomic<size_t> link_count{};
  std::atomic<uint64_t> lost_links{};
#endif
  std::unique_ptr<Block[]> blocks = std::make_unique_for_overwrite<Block[]>(detail_capacity);

  bool Append(Lane& lane, int64_t ns, Tag tag, Kind kind, Fields fields,
              const Block* block = nullptr) {
    const size_t index = lane.used.fetch_add(1, std::memory_order_relaxed);
    if (index >= lane.capacity) return false;
    if (block) blocks[index] = *block;
    lane.events[index] = {ns, sequence.fetch_add(1, std::memory_order_relaxed), tag, kind, fields};
    return true;
  }
};

int64_t NowNs() {
  using namespace std::chrono;
  return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

Control::Control(bool enabled, bool variants)
    : state_(enabled ? std::make_unique<State>(variants) : nullptr) {}
Control::~Control() = default;

void Control::Arm(int64_t ns) {
  int64_t expected = kDisarmed;
  if (state_ && ns >= 0) state_->start.compare_exchange_strong(expected, ns);
}

bool Control::Window(int64_t ns) const {
  const int64_t start = state_ ? state_->start.load() : kDisarmed;
#ifdef N3_FPS60_SDK
  if (state_ && state_->live) return start >= 0 && ns >= start;
#endif
  return start >= 0 && ns >= start && ns - start < 15'000'000'000;
}

bool Control::Detail(int64_t ns) const {
#ifdef N3_FPS60_SDK
  if (state_ && state_->live) return Window(ns);
#endif
  return Window(ns) && ns - state_->start.load() < 2'000'000'000;
}

uint64_t Control::Next() { return state_ ? state_->next.fetch_add(1) : 0; }
uint64_t Control::NextQuery() { return state_ ? ++state_->queries : 0; }
uint64_t Control::Epoch() const { return state_ ? state_->epoch.load() : 0; }

uint64_t Control::Gaps() const {
  uint64_t total = 0;
  if (state_) {
    for (const auto& count : state_->gaps) total += count.load();
  }
  return total;
}

void Control::Break(Gap reason) {
  if (!state_) return;
  ++state_->epoch;
  ++state_->gaps[size_t(reason)];
}

void Control::Unproven(Missing reason, uint64_t count) {
  if (state_) state_->missing[size_t(reason)].fetch_add(count, std::memory_order_relaxed);
}

bool Control::Publish(Ticket ticket) {
  if (!state_) return false;
  TryGuard guard(state_->transferring);
  if (!guard.acquired) {
    Break(Gap::Contention);
    return false;
  }
  if (ticket.delta != static_cast<double>(0.025f)) {
    Break(Gap::Delta);
    return false;
  }
  auto& pending = state_->pending;
  auto& queue = state_->queue;
  // An epoch cut invalidates the payload, not the outstanding semaphore
  // notification. Keep its bank in FIFO order until D actually consumes it.
  if (!ticket.phase.Mission()) {
    Break(Gap::Scene);
    return false;
  }
  if (ticket.epoch != Epoch() || !ticket.update || !ticket.bank.engine || !ticket.bank.ready ||
      !ticket.bank.thread || !ticket.bank.stop || !ticket.free || ticket.bank.index > 1) {
    Break(Gap::Handoff);
    return false;
  }
  if (pending == queue.size() ||
      (pending && (ticket.update <= queue[0].update || ticket.bank.index == queue[0].bank.index ||
                   !ticket.bank.SameChannel(queue[0].bank) || ticket.free != queue[0].free))) {
    // Impossible with two permits. No entry can safely survive the ambiguity.
    state_->DropQueue();
    Break(Gap::Handoff);
    return false;
  }
  queue[pending++] = ticket;
  return true;
}

void Control::RetireChannel(uint32_t ready, uint32_t thread) {
  if (!state_ || !ready || !thread) return;
  auto& s = *state_;
  TryGuard guard(s.transferring);
  if (!guard.acquired) {
    Break(Gap::Contention);
    return;
  }
  // A normal epoch cut still needs to drain its outstanding notifications.
  // Only discard stale entries of the channel that was actually destroyed.
  const auto epoch = Epoch();
  for (size_t i = 0; i < s.pending; ++i) {
    const auto& ticket = s.queue[i];
    if (ticket.epoch == epoch || ticket.bank.ready != ready || ticket.bank.thread != thread)
      return;
  }
  s.DropQueue();
}

Ticket Control::Take(Bank acquired) {
  if (!state_) return {};
  TryGuard guard(state_->transferring);
  if (!guard.acquired) {
    Break(Gap::Contention);
    return {};
  }
  auto& s = *state_;
  const auto epoch = Epoch();
  if (!s.pending) {
    if (s.joined_epoch == epoch) Break(Gap::Handoff);
    else ++s.gaps[size_t(Gap::Handoff)];
    return {};
  }
  const Ticket first = s.queue[0];
  if (first.bank != acquired) {
    // At Arm, k can predate observation entirely. With just one ticket
    // queued, permit one orphan immediately preceding it on this channel.
    // Never infer k's identity or return the other bank for this wait.
    if (s.pending == 1 && s.joined_epoch != epoch && s.skipped_epoch != epoch &&
        acquired.SameChannel(first.bank) && acquired.index == (first.bank.index ^ 1u) &&
        uint64_t(acquired.serial) + 1 == first.bank.serial) {
      s.skipped_epoch = epoch;
      ++s.gaps[size_t(Gap::Handoff)];
      return {};
    }
    s.DropQueue();
    Break(Gap::Handoff);
    return {};
  }
  if (--s.pending) s.queue[0] = s.queue[1];
  if (first.epoch != Epoch()) {
    s.Discard(first);
    ++s.gaps[size_t(Gap::Handoff)];
    return {};
  }
  s.joined_epoch = epoch;
  return first;
}

void Control::ObserveShort(Draw* draw, uint32_t caller, bool inside_full) {
  // The full renderer calls the helper too. A first, unticketed draw can
  // overlap the next update, so even that call must not cut its epoch.
  if (draw && inside_full && caller == 0x8224B6F4) return;
  if (draw && caller == 0x822405B0) draw->scene = Scene::Loading;
  Break(Gap::Scene);
}

Observation Control::FinishDraw(const Draw& step, int64_t end_ns, std::span<const Pose> verified) {
  const auto& [tag, ticket, entry_ns, scene, cameras, worlds, instances, planned] = step;
  if (!Window(entry_ns) ||
      !Record(end_ns, tag, Kind::DrawEnd, {uint64_t(scene), cameras, worlds, instances})) return {};
  if (!ticket.update) return {};
  if (scene != Scene::Full || !ticket.phase.Mission()) {
    Break(Gap::Scene);
    return {};
  }
  auto& s = *state_;
  TryGuard guard(s.drawing);
  if (!guard.acquired) {
    Break(Gap::Contention);
    return {};
  }
  const auto& bank = ticket.bank;
  const auto& prior = s.last;
  if (ticket.epoch != Epoch()) return {};
  if (!tag.draw || tag.epoch != ticket.epoch || tag.update != ticket.update || end_ns < entry_ns ||
      ticket.delta != static_cast<double>(0.025f) ||
      (prior.epoch == ticket.epoch &&
       (ticket.update <= prior.update || !bank.SameChannel(prior.bank) ||
        ticket.free != prior.free || bank.index == prior.bank.index ||
        uint64_t(bank.serial) != uint64_t(prior.bank.serial) + 1))) {
    Break(Gap::Sequence);
    return {};
  }
  bool live = false;
#ifdef N3_FPS60_SDK
  live = Variants();
  if (live && !planned.valid && !planned.restart) return {};
#endif
  auto batch = live ? planned : s.timeline.Observe(ticket.epoch, bank.serial, entry_ns);
  if (!batch.valid) {
    Break(Gap::Sequence);
    return {};
  }
  Decision decision;
  if (!live) {
    s.views.Begin(ticket.epoch, bank.serial, batch);
    for (const auto& pose : verified) {
      if (!pose.owner.generation || !s.views.Add(pose)) {
        Break(Gap::Sequence);
        return {};
      }
    }
    if (!s.views.Seal() || !s.submission.Begin(tag.draw, batch, entry_ns)) {
      Break(Gap::Sequence);
      return {};
    }
    // Passive schedules don't have a CP body. During live replay the actual
    // result is recorded on the GPU queue in Event::Replay, never inferred here.
    decision = s.submission.Seal(entry_ns, {});
  }
  if (ticket.epoch != Epoch()) return {};
  // A live draw can straddle the end of the trace. Keep its visual work,
  // but never export a schedule whose matching DrawEnd was clipped.
  if (live && end_ns - s.start.load() >= 15'000'000'000) {
    s.last = ticket;
    return {batch, s.views.Counts(), decision};
  }
  if (!Record(entry_ns, tag, Kind::Schedule,
              {bank.serial, batch.count, uint64_t(decision.cause), decision.lost})) return {};
  for (uint32_t i = 0; i < batch.count; ++i) {
    const auto& turn = batch.turns[i];
    if (!Record(entry_ns, tag, Kind::Turn,
                {turn.ordinal, turn.numerator, turn.denominator, uint64_t(turn.pose_ns)}) ||
        !Record(entry_ns, tag, Kind::Deadline, {turn.ordinal, uint64_t(turn.deadline_ns)})) return {};
  }
  if (ticket.epoch != Epoch()) return {};
#ifdef N3_FPS60_SDK
  if (!s.live && ticket.actors_token && Detail(entry_ns)) {
    if (s.geometry_size == s.geometry.size()) {
      s.actors.Lose(ticket.actors_token);
    } else {
      auto& g = s.geometry[s.geometry_size++];
      g = {tag, entry_ns, ticket.actors_token, bank.serial, {}};
      for (uint32_t i = 0; i < batch.count; ++i) {
        if (!batch.turns[i].exact()) {
          g.interior = batch.turns[i];
          break;
        }
      }
    }
  }
#endif
  s.last = ticket;
  ++s.candidates;
  return {batch, s.views.Counts(), decision};
}

bool Control::Record(int64_t ns, Tag tag, Kind kind, Fields fields) {
  if (!Window(ns)) {
    // Only hooks with a recorded begin submit an end. Early queries use
    // their own lane and can finish outside this window.
    if (state_ && state_->start.load() >= 0 && ns >= state_->start.load()) {
      for (size_t i = 0; i < std::size(kOperations); ++i) {
        if (kOperations[i].end == kind) ++state_->clipped[i];
      }
    }
    return false;
  }
#ifdef N3_FPS60_SDK
  if (state_->live && (ns - state_->start.load() >= 15'000'000'000 || kind == Kind::Insert ||
                       kind == Kind::Publish || kind == Kind::Pair || kind == Kind::Published ||
                       kind == Kind::Ring)) return true;
#endif
  auto& lane = kind == Kind::Insert ? state_->detail : state_->light;
  if (state_->Append(lane, ns, tag, kind, fields)) return true;
  Break(Gap::Capacity);
  return false;
}

bool Control::Query(uint64_t ordinal, int64_t ns, Tag tag, Kind kind, Fields fields) {
  if (!state_ || !ordinal) return false;
  if (ordinal > kEarlyQueries) return Record(ns, tag, kind, fields);
  if (state_->Append(state_->early, ns, tag, kind, fields)) return true;
  Break(Gap::Capacity);
  return false;
}

bool Control::Sample(int64_t ns, Tag tag, Kind kind, Fields fields, const Block& block) {
#ifdef N3_FPS60_SDK
  if (state_ && state_->live) return Detail(ns);
#endif
  if (!Detail(ns) || (kind != Kind::Camera && kind != Kind::World &&
                      kind != Kind::Prepared && kind != Kind::Instance)) return false;
  if (state_->Append(state_->detail, ns, tag, kind, fields, &block)) return true;
  Break(Gap::Capacity);
  return false;
}

#ifdef N3_FPS60_SDK
actors::Tracker& Control::Actors() { return state_->actors; }

bool Control::Variants() const { return state_ && state_->live; }

void Control::SamplePixels() {
  if (Variants()) state_->sample_pixels = true;
}

scene::Frame* Control::BeginScene(const Draw& step) {
  if (!Variants() || !step.ticket.actors_token) return nullptr;
  auto& s = *state_->live;
  if (s.writer.test_and_set()) {
    Break(Gap::Contention);
    return nullptr;
  }
  // There is one producer. It also owns the unmodified previous input until
  // this step is sealed. A slow consumer can drop an old publication, never
  // race its storage or hold D up waiting for a presentation.
  for (bool stale : {false, true}) {
    for (auto& slot : s.slots) {
      if (&slot == s.previous) continue;
      auto stamp = slot.status.load();
      if (stale ? stamp < 3 : stamp != 0) continue;
      if (!slot.status.compare_exchange_strong(stamp, 1)) continue;
      if (stamp) Gpu(GpuEvent::Gap, step.tag, {12, stamp - 3, 1, 1});
      slot.frame.Begin({step.tag.epoch, step.tag.update, step.tag.draw, 0,
                        step.ticket.bank.serial});
      return &slot.frame;
    }
  }
  s.writer.clear();
  Break(Gap::Capacity);
  return nullptr;
}

void Control::AbandonScene(scene::Frame& frame, actors::Token token) {
  if (!Variants()) return;
  auto& s = *state_->live;
  for (auto& slot : s.slots) {
    if (&slot.frame != &frame || slot.status.load() != 1) continue;
    state_->actors.Lose(token);
    slot.status.store(0);
    s.writer.clear();
    return;
  }
}

void Control::SealScene(scene::Frame& frame, Draw& step, uint32_t uploaded, uint64_t swap) {
  if (!Variants()) return;
  auto& s = *state_->live;
  auto& actors = state_->actors;
  const auto& t = step.ticket;
  const auto tag = step.tag;
  if (!swap || swap > UINT64_MAX - 3 || step.scene != Scene::Full ||
      !t.phase.Mission() || t.epoch != Epoch() || tag.epoch != t.epoch ||
      tag.update != t.update || t.delta != double(0.025f) ||
      !actors.Close(t.actors_token, t.epoch, uploaded)) {
    Gpu(GpuEvent::SceneInput, tag, {10, t.epoch, Epoch(), uploaded});
    AbandonScene(frame, t.actors_token);
    return;
  }
  const Batch batch = s.timeline.Observe(t.epoch, t.bank.serial, step.entry_ns);
  step.planned = batch;
  const auto counts = actors.Resolve(s.token, t.actors_token,
                                     batch.count ? batch.turns[0] : Turn{}, s.motion);
  if (counts.lost) frame.Reject();
  const auto stats = frame.Seal(s.previous ? &s.previous->frame : nullptr,
                                std::span{s.motion}.first(counts.written), swap, batch);
  Gpu(GpuEvent::Scene, tag, {stats.draws, stats.palettes, stats.interpolated, stats.translations});
  Gpu(GpuEvent::SceneInput, tag, {stats.failure, stats.packets, stats.joints, counts.written});
  Gpu(GpuEvent::Skin, tag, {stats.materials, stats.instances, counts.instance_moved, stats.rejected});
  Gpu(GpuEvent::Match, tag, {stats.ordered, stats.associated, stats.paired, stats.color_pairs});
  Gpu(GpuEvent::PoseLoss, tag, {uint32_t(stats.camera), stats.unview, stats.prior_view, stats.invalid_field});
  Gpu(GpuEvent::Remap, tag, {stats.remapped, stats.partial, stats.unresolved, stats.roots});
  if (s.token) actors.Release(s.token);
  s.token = t.actors_token;
  for (auto& slot : s.slots) {
    if (&slot.frame != &frame) continue;
    s.previous = &slot;
    slot.status.store(stats.valid && Epoch() == t.epoch ? swap + 3 : 0);
    break;
  }
  s.writer.clear();
}

bool Control::Build(rex::gpu::frame::Views& views) {
  if (!Variants() || !views.swap || views.swap > UINT64_MAX - 3 ||
      views.origin.epoch != Epoch() || !views.origin.draw || !views.draws || !views.count)
    return false;
  for (auto& slot : state_->live->slots) {
    uint64_t expected = views.swap + 3;
    if (!slot.status.compare_exchange_strong(expected, 2)) continue;
    struct Read {
      std::atomic<uint64_t>& stamp;
      ~Read() { stamp.store(0); }
    } read{slot.status};
    const auto& f = slot.frame;
    const auto key = f.Key();
    const Tag tag{key.epoch, key.update, key.draw};
    if (key.epoch != views.origin.epoch || key.update != views.origin.update ||
        key.draw != views.origin.draw || key.swap != views.swap) return false;
    const auto batch = f.Schedule();
    uint32_t known = 0, changed = 0, moving = 0, errors = 0;
    uint32_t skipped = 0, bones = 0, parameters = 0, instances = 0, root_draws = 0;
    for (uint32_t i = 0; i < views.count; ++i) {
      auto& use = views.draws[i];
      use.changed = false;
      if (use.origin != views.origin) { ++errors; continue; }
      const auto result = f.Patch(use.packet, use.header, use.dynamic, use.used, use.constants);
      use.instance_start = result.instance_start;
      use.instance_size = result.instance_size;
      known += result.known;
      skipped += result.unsupported;
      bones += result.bones;
      parameters += result.parameters;
      instances += result.instance_size != 0;
      if (result.inconsistent) ++errors;
      moving += result.moved;
      root_draws += result.root_moved;
      use.changed = result.different != 0;
      changed += use.changed;
    }
    Gpu(GpuEvent::Variant, tag, {known, changed, moving, errors});
    Gpu(GpuEvent::Coverage, tag, {skipped, bones, parameters, instances});
    if (root_draws) Record(NowNs(), tag, Kind::RootMotion, {root_draws, changed, moving, errors});
    if (errors || !changed || key.epoch != Epoch() || !batch.count ||
        batch.count > 2 || f.Instances().size() > views.capacity ||
        (!f.Instances().empty() && !views.instances)) return false;
    views.written = 0;
    for (const auto& m : f.Instances()) {
      auto& target = views.instances[views.written++];
      target.upload = m.upload;
      target.address = m.address;
      std::memcpy(target.exact, m.original.data(), sizeof(target.exact));
      std::memcpy(target.variant, m.variant.data(), sizeof(target.variant));
    }
    views.first_ordinal = batch.turns[0].ordinal;
    views.sample_pixels = state_->sample_pixels;
    views.animated = moving != 0 || root_draws != 0;
    views.turns = batch.count;
    for (uint32_t i = 0; i < batch.count; ++i) views.presentation_ns[i] = batch.turns[i].deadline_ns;
    return true;
  }
  return false;
}


void Control::Vertices(Tag tag, const rex::gpu::frame::VertexInputs& inputs) {
  auto& s = *state_;
  if (s.live) return;
  const auto i = s.observed_draws.fetch_add(1, std::memory_order_relaxed);
  if (i >= s.kRegisterLimit) return;
  auto& r = s.registers[i];
  r.tag = tag;
  r.dynamic = inputs.dynamic;
  std::copy_n(inputs.used, std::size(r.used), r.used);
  std::copy_n(inputs.fetch_used, std::size(r.fetch_used), r.fetch_used);
  std::copy_n(inputs.floats, std::size(r.floats), r.floats);
  std::copy_n(inputs.fetches, std::size(r.fetches), r.fetches);
}

namespace {

// The probe works on private snapshots after all guest threads have left.
// A repeat of (camera address, installation site) is only a numerical
// candidate. It does not prove a camera lifetime, cut, viewport or GPU pass.
struct CameraCapture {
  CameraFrame frame{};
  uint64_t installation = 0;
  uint32_t mask = 0;
};

struct GeometryCapture {
  using Key = std::pair<uint64_t, uint64_t>;
  std::map<Key, CameraCapture> cameras;
  std::set<uint64_t> installations;
  std::vector<std::array<float, 3>> origins;
  std::vector<std::pair<Matrix, bool>> objects;
  std::set<uint32_t> uploads;
  std::vector<size_t> registers;
};

Matrix DecodeMatrix(const Block& block) {
  auto words = std::bit_cast<std::array<uint32_t, 16>>(block);
  if constexpr (std::endian::native == std::endian::little) {
    for (auto& w : words) w = std::byteswap(w);
  }
  return std::bit_cast<Matrix>(words);
}

Fields ProbeCamera(const GeometryCapture& prior, const GeometryCapture& current,
                   const Turn& turn) {
  Fields counts{current.installations.size(), 0, 0, 0};
  if (!turn.numerator || turn.exact()) return counts;
  for (const auto& [key, capture] : current.cameras) {
    const auto from = prior.cameras.find(key);
    if (capture.mask != 7 || from == prior.cameras.end() || from->second.mask != 7) continue;
    const auto& a = from->second.frame;
    const auto& b = capture.frame;
    if (a.epoch != b.epoch || a.step + 1 != b.step) continue;
    ++counts[1];
    // Estimate the cut threshold from the visible half-space of the
    // observed world origins. This is a diagnostic, never a cut decision.
    std::array<float, 127> depths;
    size_t n = 0;
    const auto& v = b.view;
    for (const auto& p : current.origins) {
      const float w = (p[0] * v[2] + p[1] * v[6] + p[2] * v[10] + v[14]) * b.projection[11];
      if (w > 0 && std::isfinite(w)) depths[n++] = w;
      if (n == depths.size()) break;
    }
    if (!n) continue;
    std::nth_element(depths.begin(), depths.begin() + n / 2, depths.begin() + n);
    const auto mid = InterpolateCamera(a, b, turn, depths[n / 2]);
    if (!mid) continue;
    ++counts[2];
    if (mid->combined != a.combined && mid->combined != b.combined && a.combined != b.combined) {
      ++counts[3];
    }
  }
  return counts;
}

// Compare *active* register contents against three consecutive columns,
// as written by the matrix setter. Several forms may coincide. Neither a
// match nor a fetch enclosing an upload establishes data provenance.
std::array<Fields, 3> ProbeRegisters(const GeometryCapture& capture, const auto* samples) {
  using Columns = std::array<uint32_t, 12>;
  std::map<Columns, uint32_t> candidates;
  auto add = [&](const Matrix& value, uint32_t bit) {
    Columns key;
    for (size_t i = 0; i < key.size(); ++i) {
      const float f = value[4 * (i % 4) + i / 4];
      if (!std::isfinite(f)) return;
      key[i] = std::bit_cast<uint32_t>(f);
    }
    candidates[key] |= bit;
  };
  for (const auto& [world, prepared] : capture.objects) add(world, prepared ? 2 : 1);
  size_t installed = 0;
  for (const auto& [_, lens] : capture.cameras) {
    if (lens.mask != 7 || installed++ >= 8) continue;
    add(lens.frame.view, 16);
    add(lens.frame.projection, 32);
    add(lens.frame.combined, 64);
    for (const auto& object : capture.objects) {
      add(Multiply(object.first, lens.frame.view), 4);
      add(Multiply(object.first, lens.frame.combined), 8);
    }
  }
  Fields inputs{}, forms{}, lenses{};
  for (size_t i : capture.registers) {
    const auto& r = samples[i];
    ++inputs[0];
    inputs[2] += r.dynamic;
    uint32_t matched = 0;
    unsigned run = 0;
    for (unsigned c = 0; c < 256; ++c) {
      run = ((r.used[c / 64] >> (c % 64)) & 1) ? run + 1 : 0;
      if (run < 3) continue;
      Columns columns;
      std::copy_n(r.floats + 4 * (c - 2), columns.size(), columns.begin());
      const auto found = candidates.find(columns);
      if (found != candidates.end()) matched |= found->second;
    }
    if (r.dynamic) {
      // All 256 bits are set for dynamic indexing. Old constants can match
      // by accident. Keep this count outside every static classification.
      lenses[3] += matched != 0;
    } else {
      if (matched & (16 | 32 | 64)) ++inputs[1];
      for (size_t j = 0; j < 4; ++j) forms[j] += (matched >> j) & 1;
      for (size_t j = 0; j < 3; ++j) lenses[j] += (matched >> (j + 4)) & 1;
    }
    for (unsigned c = 0; c < 96; ++c) {
      if (!((r.fetch_used[c / 32] >> (c % 32)) & 1)) continue;
      const auto descriptor = r.fetches[2 * c];
      if ((descriptor & 3) != 3) continue;  // Vertex fetch.
      const uint32_t address = descriptor & ~3u;
      const uint32_t words = (r.fetches[2 * c + 1] >> 2) & 0xffffff;
      const auto start = capture.uploads.lower_bound(address);
      if (start != capture.uploads.end() && uint64_t(*start) + 64 <= uint64_t(address) + 4 * words) {
        ++inputs[3];
        break;
      }
    }
  }
  return {inputs, forms, lenses};
}

}  // namespace

void Control::DrainGeometry() {
  auto& s = *state_;
  if (s.live) return;
  std::map<uint64_t, GeometryCapture> frames;
  std::map<uint64_t, const State::GeometryStep*> steps;
  for (size_t i = 0; i < s.geometry_size; ++i) {
    const auto& g = s.geometry[i];
    steps.emplace(g.tag.draw, &g);
  }
  for (size_t i = 0; i < s.detail.Size(); ++i) {
    const auto& e = s.detail.events[i];
    if (e.kind == Kind::Insert) continue;
    const auto it = steps.find(e.tag.draw);
    if (it == steps.end()) continue;
    const auto& g = *it->second;
    if (e.tag.epoch != g.tag.epoch || e.tag.update != g.tag.update) continue;
    auto& capture = frames[e.tag.draw];
    if (e.kind == Kind::Instance) {
      capture.uploads.insert(uint32_t(e.fields[2]));
      continue;
    }
    const auto value = DecodeMatrix(s.blocks[i]);
    if (e.kind == Kind::World || e.kind == Kind::Prepared) {
      capture.objects.emplace_back(value, e.kind == Kind::Prepared);
      if (e.kind == Kind::World) capture.origins.push_back({value[12], value[13], value[14]});
      continue;
    }
    if (e.kind != Kind::Camera) continue;
    const auto [id, site, offset, address] = e.fields;
    capture.installations.insert(id);
    auto& lens = capture.cameras[{address, site}];
    if (!id || (lens.installation && id != lens.installation)) lens.mask |= 8;
    lens.installation = id;
    auto& f = lens.frame;
    f.epoch = g.tag.epoch;
    f.step = g.serial;
    f.generation = address;
    f.pass = site;
    const uint32_t bit = offset == 308 ? 1 : offset == 372 ? 2 : offset == 436 ? 4 : 8;
    if (lens.mask & bit) lens.mask |= 8;  // Ambiguous installations.
    lens.mask |= bit;
    if (bit == 1) f.view = value;
    if (bit == 2) f.projection = value;
    if (bit == 4) f.combined = value;
  }
  const auto observed = s.observed_draws.load();
  const auto samples = std::min(observed, s.kRegisterLimit);
  size_t joined = 0;
  for (size_t i = 0; i < samples; ++i) {
    const auto& tag = s.registers[i].tag;
    const auto it = steps.find(tag.draw);
    if (it == steps.end() || it->second->tag.epoch != tag.epoch ||
        it->second->tag.update != tag.update) continue;
    frames[tag.draw].registers.push_back(i);
    ++joined;
  }
  if (s.start.load() >= 0) {
    Record(s.start.load(), {Epoch()}, Kind::VertexWindow, {observed, samples, joined});
  }
  const State::GeometryStep* previous = nullptr;
  const GeometryCapture empty;
  for (size_t i = 0; i < s.geometry_size; ++i) {
    const auto& g = s.geometry[i];
    const auto stats = s.actors.Resolve(previous ? previous->token : actors::Token{},
                                       g.token, g.interior, {});
    if (stats.lost) {
      previous = nullptr;
      continue;
    }
    Record(g.ns, g.tag, Kind::OwnerSet,
           {stats.entries, stats.omitted, stats.owners, stats.unknown});
    Record(g.ns, g.tag, Kind::Pieces,
           {stats.meshes, stats.insertions, stats.instance_candidates, stats.unlinked_uploads});
    Record(g.ns, g.tag, Kind::Motion,
           {stats.changed, stats.intermediate, stats.moved, stats.discarded});
    Record(g.ns, g.tag, Kind::InstanceMotion,
           {stats.linked, stats.instance_pairs, stats.instance_interiors, stats.instance_moved});
    Record(g.ns, g.tag, Kind::CameraPair,
           ProbeCamera(previous ? frames[previous->tag.draw] : empty, frames[g.tag.draw], g.interior));
    const auto& capture = frames[g.tag.draw];
    if (!capture.registers.empty()) {
      const auto [inputs, forms, lenses] = ProbeRegisters(capture, s.registers.get());
      Record(g.ns, g.tag, Kind::VertexInputs, inputs);
      Record(g.ns, g.tag, Kind::VertexForms, forms);
      Record(g.ns, g.tag, Kind::VertexLenses, lenses);
    }
    previous = &g;
  }
  if (auto lost = s.actors.Losses(); lost && s.start.load() >= 0) {
    Record(s.start.load(), {Epoch()}, Kind::GeometryLoss, {lost});
  }
}

bool Control::Early() const { return state_ && state_->queries.load() <= kEarlyQueries; }

bool Control::Gpu(GpuEvent kind, Tag tag, Fields fields) {
  if (!state_) return false;
  const auto ns = NowNs();
  auto& s = *state_;
  if (!tag.epoch) tag = {Epoch()};
  Lane* lane = &s.sdk_light;
  if (s.live && Window(ns)) {
    if (ns - s.start.load() >= 15'000'000'000) return true;
    switch (kind) {
      case GpuEvent::Mmio: case GpuEvent::Ib: case GpuEvent::IbRange:
      case GpuEvent::Work: case GpuEvent::Access: return true;
      default: break;
    }
  }
  if (kind == GpuEvent::Work || kind == GpuEvent::Access) {
    if (!Detail(ns)) return false;
    lane = &s.sdk_detail;
  } else if (!Window(ns)) {
    const bool query = kind == GpuEvent::Occlusion || kind == GpuEvent::Answer ||
                       (kind == GpuEvent::Gap && fields[0] == 5);
    if (kind != GpuEvent::Ring && kind != GpuEvent::GpuClock &&
        !(query && s.queries.load() <= kEarlyQueries)) return false;
    lane = &s.sdk_early;
  }
  // A diagnostic loss must not perturb the simulation observer's epoch.
  return s.Append(*lane, ns, tag, SdkKind(kind), fields);
}

void Control::LinkQuery(uint64_t id, uint64_t ordinal, Tag tag, int64_t end) {
  const auto index = state_->link_count.fetch_add(1);
  if (index >= state_->links.size()) {
    ++state_->lost_links;
    return;
  }
  state_->links[index] = {id, ordinal, tag, end};
}
#endif

bool Control::Export(std::ostream& out) const {
  if (!state_) return false;
  const auto& s = *state_;
  // Inspect private console-order copies only after stopping. Test the
  // exponent bits without touching the FP environment or exporting bytes.
  size_t nonfinite = 0;
  for (size_t i = 0; i < s.detail.Size(); ++i) {
    const auto kind = s.detail.events[i].kind;
    if (kind == Kind::Insert) continue;
    const auto& block = s.blocks[i];
    for (size_t j = 0; j < block.size(); j += 4) {
      if (kind == Kind::Instance && j % 16 == 12) continue;
      if ((block[j] & std::byte{0x7f}) == std::byte{0x7f} &&
          (block[j + 1] & std::byte{0x80}) != std::byte{}) {
        ++nonfinite;
        break;
      }
    }
  }
  out << "# n3_fps60_control=2 clock=steady_ns armed_ns=" << s.start.load()
      << " candidates=" << s.candidates << " queries=" << s.queries.load()
      << " certified=0 nonfinite=" << nonfinite << '\n';
  size_t early = s.early.Lost(), light = s.light.Lost(), detail = s.detail.Lost();
#ifdef N3_FPS60_SDK
  early += s.sdk_early.Lost();
  light += s.sdk_light.Lost() + s.lost_links.load();
  detail += s.sdk_detail.Lost();
  // Deferred, by unique reservation ID. The answer may predate the first
  // poll or race its return. Never shift the timestamp to invent causality.
  auto links = s.links;
  const size_t n = std::min(links.size(), s.link_count.load());
  std::sort(links.begin(), links.begin() + n,
            [](auto& a, auto& b) { return a.id < b.id; });
  auto link = [&](const Event& e) -> QueryLink* {
    const auto last = links.begin() + n;
    const auto match = std::lower_bound(links.begin(), last, e.fields[0],
        [](const auto& row, uint64_t id) { return row.id < id; });
    if (match == last || match->id != e.fields[0] || e.ns > match->end ||
        (match + 1 != last && (match + 1)->id == match->id) ||
        e.tag.epoch != match->tag.epoch || e.tag.draw != match->tag.draw ||
        e.tag.update != match->tag.update) return nullptr;
    return &*match;
  };
  size_t proven = 0;
  for (const auto* lane : {&s.sdk_early, &s.sdk_light}) {
    for (size_t i = 0; i < lane->Size(); ++i) {
      const auto& e = lane->events[i];
      if (e.kind != SdkKind(GpuEvent::Answer) || e.fields[3] < 1 || e.fields[3] > 3 ||
          e.fields[2] > UINT32_MAX) continue;
      if (auto* row = link(e); row && !row->written) {
        row->written = true;
        ++proven;
      }
    }
  }
#endif
  out << "# lost_early=" << early << " lost_light=" << light
      << " lost_detail=" << detail << " gaps=" << Gaps();
  for (size_t i = 0; i < std::size(kGaps); ++i) out << ' ' << kGaps[i] << '=' << s.gaps[i].load();
  out << "\n# missing";
  for (size_t i = 0; i < std::size(kMissing); ++i) {
    auto missing = s.missing[i].load();
#ifdef N3_FPS60_SDK
    if (i == size_t(Missing::QueryProducer)) missing -= std::min<uint64_t>(missing, proven);
#endif
    out << ' ' << kMissing[i] << '=' << missing;
  }
  std::array<size_t, size_t(Kind::Count)> counts{};
  std::vector<const Event*> ordered;
  const Lane* lanes[] = {
      &s.early, &s.light, &s.detail,
#ifdef N3_FPS60_SDK
      &s.sdk_early, &s.sdk_light, &s.sdk_detail,
#endif
  };
  for (const Lane* lane : lanes) {
    for (size_t i = 0; i < lane->Size(); ++i) {
      ++counts[size_t(lane->events[i].kind)];
      ordered.push_back(&lane->events[i]);
    }
  }
  // Missing closes include calls still in progress at shutdown and any
  // capacity loss. Only an observed return after the cutoff is "clipped".
  out << "\n# unclosed";
  for (const auto& op : kOperations) {
    const auto begins = counts[size_t(op.begin)], ends = counts[size_t(op.end)];
    out << ' ' << kNames[size_t(op.end)] << '=' << (begins > ends ? begins - ends : 0);
  }
  out << "\n# clipped";
  for (size_t i = 0; i < std::size(kOperations); ++i) {
    out << ' ' << kNames[size_t(kOperations[i].end)] << '=' << s.clipped[i].load();
  }
  out << "\nns,seq,epoch,update,draw,kind,a,b,c,d\n";
  std::ranges::sort(ordered, [](const Event* a, const Event* b) {
    return a->ns != b->ns ? a->ns < b->ns : a->sequence < b->sequence;
  });
  for (const auto* event : ordered) {
    auto [ns, seq, tag, kind, fields] = *event;
#ifdef N3_FPS60_SDK
    if (kind == SdkKind(GpuEvent::Answer) && fields[0]) {
      if (auto* match = link(*event)) fields[1] = match->ordinal;
    }
#endif
    out << ns << ',' << seq << ',' << tag.epoch << ',' << tag.update << ',' << tag.draw << ','
        << kNames[size_t(kind)];
    for (size_t i = 0; i < fields.size(); ++i) {
      out << ',';
      if (kind == Kind::Physics && i == 0) {
        out << std::setprecision(17) << std::bit_cast<double>(fields[i]);
      } else {
        out << fields[i];
      }
    }
    out << '\n';
  }
  out << "# end=1 events=" << ordered.size() << '\n';
  return out.good();
}

namespace {
std::atomic<Control*> active{};
std::unique_ptr<Control> session;
std::filesystem::path destination;
std::jthread watcher;
}  // namespace

Control* ActiveControl() { return active.load(std::memory_order_acquire); }

bool StartControl(const std::filesystem::path& trace, const std::filesystem::path& arm,
                  bool variants) {
  if (session) return false;
  if (trace.empty() && !variants) return true;
  destination = trace;
  if ((!destination.empty() && !destination.is_absolute()) || (!arm.empty() && !arm.is_absolute()))
    return false;
  session = std::make_unique<Control>(true, variants);
#ifdef N3_FPS60_SDK
  if (!destination.empty()) session->SamplePixels();
  if (!InstallGpu(*session)) {
    session.reset();
    return false;
  }
#endif
  if (arm.empty()) {
    session->Arm(NowNs());
  } else {
    watcher = std::jthread([arm](std::stop_token stop) {
      while (!stop.stop_requested()) {
        std::error_code error;
        if (std::filesystem::is_regular_file(arm, error)) {
          session->Arm(NowNs());
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    });
  }
  active.store(session.get(), std::memory_order_release);
  return true;
}

#ifdef N3_FPS60_SDK
void EndGuestObservation() {
  // One title only. No new guest hook can join a relaunch to the first title.
  // Keep the receiver and its buffers alive while GPU producers detach.
  active.store(nullptr);
  if (watcher.joinable()) watcher.request_stop();
}
#endif

bool StopControl() {
  active.store(nullptr);
  if (!session) return true;
#ifdef N3_FPS60_SDK
  RemoveGpu();
#endif
  if (watcher.joinable()) {
    watcher.request_stop();
    watcher.join();
  }
#ifdef N3_FPS60_SDK
  session->DrainGeometry();
#endif
  if (destination.empty()) {
    session.reset();
    return true;
  }
  std::ofstream file(destination, std::ios::out | std::ios::noreplace);
  const bool written = file && session->Export(file);
  file.close();
  session.reset();
  return written && file.good();
}

}  // namespace n3::fps60
