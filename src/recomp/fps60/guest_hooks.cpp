// Whole-function observers for the verified XEX. The generated declarations
// supply both the strong replacement's ABI and its always-original entry.
#include "generated/default/n3_recomp_init.h"
#include "fps60/control.h"
#include "frame_rate_hooks.h"
#ifdef N3_VULKAN_MISSION_FEED
#include "mission_feed.h"
#endif
#ifdef N3_VULKAN_MISSION_LIVE
#include "mission_attachment.h"
#include "mission_emitter.h"
#include "mission_weather.h"
#include "mission_effect_mesh.h"
#include "mission_live.h"
#include "mission_minimap.h"
#include "mission_bands.h"
#include "mission_ui_watch.h"
#include "recomp/xenos_video_options_hooks.h"
#include <rex/xenos/texture.h>
#include <cerrno>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <optional>
#include <utility>

#include <rex/kernel/heap.h>
#include <rex/kernel/thread_state.h>

namespace n3::fps60 {
namespace {

#ifdef N3_VULKAN_MISSION_LIVE
// Register the query before main, without touching the menu during static
// initialization. Its active output is immutable for the life of the device.
struct BindMissionOutput {
  BindMissionOutput() {
    n3_scene_bind_output([]() noexcept -> mission::OutputSize {
      const auto size = recomp::XenosPlayerVideoOptions().ActiveOutput();
      return {size.width, size.height};
    });
  }
} bind_mission_output;

struct ClearUpdateCaptures {
  ~ClearUpdateCaptures() {
    mission::attachments.clear();
    mission::sword_capture.clear();
  }
};

bool AttachmentWriterMapped() noexcept {
  static const bool mapped = [] {
    for (auto* entry = kPPCFuncMappings; entry->host; ++entry) {
      if (entry->address == 0x822493C8)
        return entry->host == sub_822493C8 && entry->host != __imp__sub_822493C8;
    }
    return false;
  }();
  return mapped;
}
#endif

constexpr uint32_t kGame = 0x82B58FD8, kReady = 0x82B476F8, kFree = 0x82B476FC;
constexpr uint32_t kEngine = 0x825E12F0;

// No unchecked GuestPtr, no saved mapping, no read after a lifetime ends.
// QueryProtect in SDK 0.15 checks the page table without taking the heap lock.
class Reader {
 public:
  explicit Reader(uint8_t* base) {
    auto* thread = rex::kernel::ThreadState::Get();
    if (thread && base) memory_ = thread->GetAddressSpace();
    if (memory_ && memory_->GetVirtualMembase() != base) memory_ = nullptr;
  }

  bool Copy(uint64_t address, void* out, size_t size) const {
    if (!memory_ || !address || address > UINT32_MAX || size > (uint64_t{1} << 32) - address) {
      return false;
    }
    auto* bytes = static_cast<std::byte*>(out);
    while (size) {
      auto va = static_cast<uint32_t>(address);
      auto* heap = memory_->LookupHeap(va);
      uint32_t protect = 0, state = 0;
      if (!heap || !heap->QueryProtect(va, &protect, &state) ||
          !(state & rex::kernel::kMemoryAllocationCommit) ||
          !(protect & rex::kernel::kMemoryProtectRead)) return false;
      // Split even on heaps with larger pages, including the E... alias.
      const auto chunk = std::min<size_t>(size, 4096 - (va & 4095));
      std::memcpy(bytes, memory_->TranslateVirtual(va), chunk);
      address += chunk;
      bytes += chunk;
      size -= chunk;
    }
    return true;
  }

  bool Word(uint64_t address, uint32_t& value) const {
    uint32_t raw;
    if ((address & 3) || !Copy(address, &raw, sizeof(raw))) return false;
    value = std::byteswap(raw);
    return true;
  }
  bool Byte(uint64_t address, uint8_t& value) const {
    return Copy(address, &value, 1);
  }
  uint32_t Physical(uint64_t va) const {
    if (!memory_ || !va || va > UINT32_MAX) return UINT32_MAX;
    return memory_->GetPhysicalAddress(static_cast<uint32_t>(va));
  }

#ifdef N3_VULKAN_MISSION_LIVE
  uint32_t ResolveExtent(uint32_t width, uint32_t height, uint32_t pitch, uint32_t format) const {
    const auto* info = rex::xenos::FormatInfo::Get(format);
    const bool depth = format == 22 || format == 23;
    if (!info || (!depth && info->type != rex::xenos::FormatType::kResolvable)) return 0;
    const auto stride = info->GetBytesPerBlock();
    if (!std::has_single_bit(stride) || stride > 16) return 0;
    return rex::xenos::GetTiledAddressUpperBound2D(width, height, pitch, std::countr_zero(stride));
  }
#endif

 private:
  rex::kernel::GuestAddressSpace* memory_ = nullptr;
};

// FC78 on U initializes the channel before returning to the loader. Keep
// identities, never guest addresses to revisit at a later wait or signal.
struct Channel {
  uint32_t ready = 0, free = 0, stop = 0, thread = 0;
};
struct Producer {
  Ticket ticket;
#ifdef N3_VULKAN_MISSION_LIVE
  std::optional<mission::CameraCue> cue;
  bool observe_cameras{};
#endif
  bool permit = false, physics = false, sent = false;
};
struct Wait {
  uint32_t handle = 0, stop = 0;
};
#ifdef N3_FPS60_SDK
struct MatrixSetter {
  uint32_t block{}, handle{};
  scene::Form form{};
  Matrix input{};
};
struct Recipe {
  uint64_t draw{};
  uint32_t host{}, caller{};
  scene::Packet packet;
  bool valid{}, armed{}, prepared{};
  uint32_t count{}, fields{};
  scene::Joint joints[scene::kPalette];
  MatrixSetter setters[4];
};

Matrix Unpack(const Block& block) {
  auto words = std::bit_cast<std::array<uint32_t, 16>>(block);
  if constexpr (std::endian::native == std::endian::little) {
    for (auto& word : words) word = std::byteswap(word);
  }
  return std::bit_cast<Matrix>(words);
}
#endif

struct Drawing : Draw {
  Wait wait;
  bool released = false;
  uint32_t full_engine = 0;
#ifdef N3_VULKAN_MISSION_LIVE
  bool emitter_world = false;
  bool history_world_seen = false;
  std::unique_lock<std::mutex> player_graph;
#endif
#ifdef N3_FPS60_SDK
  uint32_t uploaded = 0;
  scene::Frame* frame = nullptr;
  CameraFrame lens{};
  uint32_t device = 0;
  MatrixSetter globals[4]{};
  uint32_t globals_count = 0;
  Recipe recipe{};
#endif
};

thread_local Channel channel;
thread_local Producer* producer;
thread_local Drawing* drawing;
thread_local Wait acquired;
thread_local uint64_t publishing;
#ifdef N3_FPS60_SDK
void EndReservations(Control& control);
actors::Permit ActorPermit(const Ticket& t) {
  const auto& b = t.bank;
  return {t.epoch, t.update, b.engine, b.ready, t.free, b.stop, b.thread, b.index, b.serial};
}

actors::Token DrawingToken() {
  return drawing ? drawing->ticket.actors_token : actors::Token{};
}

thread_local actors::Birth* birth;
thread_local Producer* preparing;
thread_local uint32_t updating_actor;
thread_local uint32_t camera_list_lr;
thread_local actors::Pass* actor_pass;
thread_local actors::Body* actor_wrapper;
thread_local actors::Body* actor_body;
#endif

// Nested callbacks must not inherit ownership from an enclosing call.
template <class T>
struct Scope {
  T& slot;
  T previous;
  Scope(T& slot, T current) : slot(slot), previous(std::exchange(slot, current)) {}
  ~Scope() { slot = previous; }
};

#ifdef N3_VULKAN_MISSION_LIVE
namespace emitter = mission::emitter;
namespace weather = mission::weather;
namespace effect_mesh = mission::effect_mesh;
namespace history = mission::screen_history;

thread_local effect_mesh::Frame* mesh_frame;
thread_local effect_mesh::List* mesh_list;
thread_local effect_mesh::Graphic* mesh_graphic;
thread_local effect_mesh::Graphic* mesh_draw;

thread_local mission::EmitterBatch* emitter_frame;
thread_local const mission::ParticleCatalog* emitter_catalog;
thread_local emitter::Pass* emitter_pass;
thread_local emitter::Source* emitter_source;
thread_local emitter::Draw* emitter_draw;
struct CpuEmission {
  emitter::Draw& draw;
  bool device{}, accepted{};
};
thread_local CpuEmission* cpu_emission;
thread_local CpuEmission* cpu_device;

// 8224B310 renders three sweeps and closes every view before the final copy.
constexpr std::array<uint32_t, 3> kHistoryCameraOpen{0x8224B4D4, 0x8224B55C, 0x8224B658};
constexpr std::array<uint32_t, 3> kHistoryCameraClose{0x8224B4E4, 0x8224B570, 0x8224B668};

struct HistoryCameraSweep {
  std::array<uint32_t, 3> closed{};
  uint32_t count{}, context{}, device{}, scene_target{}, direct_camera{}, direct_mask{};
  uint32_t active_camera{}, active_target{}, active_sweep{}, faults{};

  void Reject(history::Fault reason) { faults |= history::FaultBit(reason); }

  void Open(const Reader& read, uint32_t engine, uint32_t phase, uint32_t ordinal, uint32_t from_call) {
    if (faults) return;
    uint32_t total;
    if (active_camera || !read.Word(uint64_t(engine) + 20400, total) || ordinal >= total ||
        (count && total != count) || closed[phase] != ordinal ||
        (phase && closed[phase - 1] != total)) {
      Reject(history::Fault::owner_sweep);
      return;
    }

    uint32_t host, gpu;
    if (!read.Word(uint64_t(engine) + 22156, host) || !host ||
        !read.Word(uint64_t(host) + 16, gpu) || !gpu ||
        (context && (host != context || gpu != device))) {
      Reject(history::Fault::owner_device);
      return;
    }
    uint32_t camera, target_id, bound;
    if (!from_call || !read.Word(uint64_t(engine) + 20424, camera) || camera != from_call ||
        !read.Word(uint64_t(camera) + 224, target_id)) {
      Reject(history::Fault::owner_camera);
      return;
    }
    if (!read.Word(uint64_t(gpu) + 12536, bound) || !bound) {
      Reject(history::Fault::owner_target);
      return;
    }

    auto scene = bound;
    if (target_id & 0x80000000u) {
      if ((direct_camera && direct_camera != camera) || (direct_mask & (1u << phase))) {
        Reject(history::Fault::owner_camera);
        return;
      }
      direct_camera = camera;
    } else {
      // Offscreen cameras bind entry+40 and restore context+184 on close.
      uint32_t entry, surface;
      if (target_id >= 2048 || !read.Word(uint64_t(engine) + 4 * (8942 + target_id), entry) ||
          !entry || !read.Word(uint64_t(entry) + 40, surface) || surface != bound ||
          !read.Word(uint64_t(host) + 184, scene) || !scene || bound == scene) {
        Reject(history::Fault::owner_target);
        return;
      }
    }

    if (scene_target && scene != scene_target) {
      Reject(history::Fault::owner_target);
      return;
    }
    count = total;
    context = host;
    device = gpu;
    scene_target = scene;
    active_camera = camera;
    active_target = bound;
    active_sweep = phase;
  }

  bool Closing(const Reader& read, uint32_t engine, uint32_t phase, uint32_t ordinal) {
    if (faults) return false;
    if (!active_camera || active_sweep != phase || closed[phase] != ordinal) {
      Reject(history::Fault::owner_sweep);
      return false;
    }
    uint32_t live;
    if (!read.Word(uint64_t(engine) + 22156, live) || live != context) {
      Reject(history::Fault::owner_device);
      return false;
    }
    if (!read.Word(uint64_t(engine) + 20424, live) || live != active_camera) {
      Reject(history::Fault::owner_camera);
      return false;
    }
    if (!read.Word(uint64_t(device) + 12536, live) || live != active_target) {
      Reject(history::Fault::owner_target);
      return false;
    }
    return true;
  }

  void Closed(const Reader& read, uint32_t engine, uint32_t phase) {
    uint32_t live;
    if (!read.Word(uint64_t(engine) + 20424, live) || live) {
      Reject(history::Fault::owner_camera);
      return;
    }
    if (!read.Word(uint64_t(device) + 12536, live) || live != scene_target) {
      Reject(history::Fault::owner_target);
      return;
    }
    if (active_target == scene_target) direct_mask |= 1u << phase;
    active_camera = 0;
    ++closed[phase];
  }
};

struct HistoryWorld {
  mission::EmitterBatch& batch;
  uint64_t lifetime;
  uint32_t context{}, device{}, camera{}, color_target{}, depth_target{}, width{}, height{};
  HistoryCameraSweep sweep{};
};

thread_local bool history_copy_pending;

// Bucket the rejected resolve without exporting guest addresses. Never used to authorize a copy.
constexpr uint32_t HistoryCopySite(uint32_t lr) {
  switch (lr) {
    case 0x823A9FD8: case 0x823AA008: return 1; // Shadow
    case 0x823AABFC: return 2; // Presentation
    case 0x822AB864: case 0x822ABB8C: case 0x822ABEAC: return 3; // Bloom
    case 0x822AB28C: return 4; // Depth of field
    case 0x822A5CA8: return 5; // Reflection
    case 0x8224C978: return 6; // Secondary view
    case 0x8224B5F4: case 0x822AB20C: return 7; // Water
    case 0x82201A04: return 8; // Occlusion
    case history::kUiResolve: return 9;
    case history::kWorldResolve: return 10;
    default: return 11;
  }
}

struct HistoryWriter {
  mission::EmitterTag producer{};
  emitter::ScreenHistory proof{};
  uint32_t faults{history::FaultBit(history::Fault::no_writer)};
  uint32_t foreign_site{}, foreign_step{};

  void Invalidate(history::Fault reason, history::Fault detail = history::Fault::none) {
    *this = {};
    faults = history::FaultBit(reason) | history::FaultBit(detail);
  }

  void Attach(const Reader& read, emitter::Pass& pass) {
    auto& diagnostics = pass.batch.diagnostics.history_detail;
    if (!producer.update_ns) {
      diagnostics.faults |= faults;
      diagnostics.foreign_site = foreign_site;
      diagnostics.foreign_step = foreign_step;
      return;
    }
    if (history_copy_pending) {
      diagnostics.reject(history::Fault::unknown_writer, history::Fault::submission_callback);
      return;
    }

    const auto& next = pass.batch.tag;
    if (proof.lifetime != history::CurrentLifetime()) {
      diagnostics.reject(history::Fault::lifetime);
      return;
    }
    using history::Fault;
    const bool same_visit = producer.bank.engine == next.bank.engine && producer.map == next.map &&
                            producer.generation == next.generation;
    const bool same_camera = producer.camera == next.camera && proof.camera == pass.camera;
    const bool same_device = proof.device == pass.device;
    const bool same_target = proof.color_target == pass.color_target;
    if (!same_visit) diagnostics.reject(Fault::owner, Fault::owner_scope);
    if (!same_camera) diagnostics.reject(Fault::owner, Fault::owner_camera);
    if (!same_device) diagnostics.reject(Fault::owner, Fault::owner_device);
    if (!same_target) diagnostics.reject(Fault::owner, Fault::owner_target);
    if (!same_visit || !same_camera || !same_device || !same_target) return;
    if (producer.bank.index == next.bank.index || producer.bank.serial + 1u != next.bank.serial ||
        producer.update_ns >= next.update_ns) {
      diagnostics.reject(history::Fault::sequence);
      return;
    }

    uint32_t effects, id, object;
    if (!history::HistoryObject(read, next.bank.engine, effects, id, object) ||
        effects != proof.effects || id != proof.texture_id || object != proof.texture.object) {
      diagnostics.reject(history::Fault::destination, history::Fault::destination_object);
      return;
    }
    if (history::ReadTexture(read, object) != proof.texture ||
        proof.texture.width != pass.width || proof.texture.height != pass.height) {
      diagnostics.reject(history::Fault::destination, history::Fault::destination_extent);
      return;
    }

    proof.consumer = next;
    pass.screen_history = &proof;
  }
};

struct HistoryResolve {
  history::Copy copy{};
  history::PushWindow window{};
  uint32_t device{}, source{}, end{}, callbacks{}, destination{}, rect{}, point{};
  bool inspect{}, track_foreign{}, base_subresource{}, interrupted{};
  bool read_copy{}, read_source{}, push_window{}, read_pass_flags{};
  uint8_t pass_flags{};
  history::ForeignResolve foreign{};
};

thread_local HistoryWorld* history_world;

thread_local weather::rain::Capture* rain;
thread_local weather::snow::Capture* snow;
thread_local weather::fog::Capture* fog;

// Objects can also be invited to draw in reflections and in auxiliary cameras.
// Only the direct camera from the two preceding sweeps owns these vertices.
bool DirectWeather(PPCContext& ctx) {
  const auto* w = history_world;
  if (!w || ctx.lr != 0x82208B60 || !emitter_catalog || emitter_frame != &w->batch ||
      !ctx.r3.u32 || ctx.r4.u32 != w->context || !w->camera ||
      w->batch.status != mission::EmitterStatus::complete) return false;
  const auto& s = w->sweep;
  return !s.faults && s.active_sweep == 2 && s.direct_mask == 3 &&
         s.direct_camera == w->camera && s.active_camera == w->camera &&
         s.active_target == w->color_target && s.scene_target == w->color_target &&
         s.context == w->context && s.device == w->device;
}

weather::Context LiveWeather(mission::WeatherKind kind, uint32_t object) {
  auto& w = *history_world;
  w.batch.diagnostics.weather.entries |= weather::bit(kind);
  return {w.batch, *emitter_catalog, w.device, w.context, w.camera, w.color_target,
          object, w.depth_target, w.width, w.height, kind};
}

void CloseWeather(HistoryWorld& w, bool current) {
  auto& out = w.batch.weather;
  if (!out.count) return;
  const auto& s = w.sweep;
  if (current && w.batch.status == mission::EmitterStatus::complete && !s.faults &&
      s.direct_mask == 7 && !s.active_camera && s.count && s.closed[2] == s.count &&
      s.direct_camera == w.camera && s.scene_target == w.color_target &&
      s.device == w.device && s.context == w.context) return;
  auto& d = w.batch.diagnostics.weather;
  const auto fault = static_cast<uint32_t>(current ? weather::Fault::sweep : weather::Fault::bank);
  d.reasons |= fault;
  for (uint32_t i = 0; i < out.count; ++i) d.failures[weather::index(out.draws[i].kind)] |= fault;
  d.rejected += out.count;
  d.accepted = d.submitted = 0;
  out.count = out.used = 0;
}

thread_local HistoryWriter history_writer;
thread_local HistoryResolve* history_resolve;

// Foreign threads cannot update D's writer. Fence their calls with an epoch
// and keep the handoff unavailable while any of these calls is in progress.
struct HistoryForeignCall {
  bool active;

  explicit HistoryForeignCall(bool enabled) : active(enabled) {
    if (!active) return;
    history::external_writers.fetch_add(1, std::memory_order_acq_rel);
    history::lifetime.fetch_add(1, std::memory_order_acq_rel);
  }

  ~HistoryForeignCall() {
    if (!active) return;
    history::lifetime.fetch_add(1, std::memory_order_acq_rel);
    history::external_writers.fetch_sub(1, std::memory_order_acq_rel);
  }
};

void DrawEmitterWorld(mission::Stream& stream, uint32_t engine, PPCContext& ctx, uint8_t* base) {
  // Only the outer world draw owns the scratch bank. A nested call to the
  // game must not clear it, even if no particle pass was eligible.
  Scope collecting(drawing->emitter_world, false);
  drawing->history_world_seen = true;
  auto& batch = stream.begin_emitters();
  HistoryWorld world{batch, history::CurrentLifetime()};
  Scope world_scope(history_world, &world);
  mission::EmitterBank bank;
  const Reader read(base);
  if (emitter::ReadBank(read, engine, bank)) {
    batch.tag.bank = bank;
    batch.status = mission::EmitterStatus::no_tag;
    if (const auto tag = stream.emitter_tag(bank);
        tag && tag->bank == bank && tag->map && tag->camera && tag->update_ns) {
      batch.tag = *tag;
      batch.status = mission::EmitterStatus::no_pass;
    }
  }

  const auto* profile = stream.maps.resident.load(std::memory_order_acquire);
  const auto* catalog = profile && profile->key == batch.tag.map &&
                        batch.status == mission::EmitterStatus::no_pass ? &profile->particles : nullptr;
  const bool capture_meshes = catalog && !catalog->meshes.empty() && !catalog->mesh_textures.empty();
  {
    Scope data(emitter_catalog, catalog && !catalog->families.empty() ? catalog : nullptr);
    Scope scope(emitter_frame, emitter_catalog || capture_meshes ? &batch : nullptr);
    if (capture_meshes) {
      effect_mesh::Frame frame{batch, *catalog};
      Scope mesh_scope(mesh_frame, &frame);
      __imp__sub_8224B310(ctx, base);
      if (!frame.saw_opaque || !frame.saw_list) effect_mesh::Record(batch.meshes, effect_mesh::Fault::list_missing);
      if (frame.invalid) batch.meshes.count = 0;
    } else {
      __imp__sub_8224B310(ctx, base);
    }
  }

  mission::EmitterBank end;
  const bool bank_changed = batch.tag.map && (!emitter::ReadBank(read, engine, end) || end != batch.tag.bank);
  if (bank_changed) batch.status = mission::EmitterStatus::bank_changed;
  if (capture_meshes && (bank_changed || stream.emitter_tag(end) != batch.tag ||
                         stream.maps.resident.load(std::memory_order_acquire) != profile)) {
    batch.meshes.count = 0;
    effect_mesh::Record(batch.meshes, effect_mesh::Fault::bank);
  }
  if (batch.weather.count)
    CloseWeather(world, !bank_changed && stream.emitter_tag(end) == batch.tag &&
                 stream.maps.resident.load(std::memory_order_acquire) == profile);
  const bool owns_history = batch.tag.update_ns && history_writer.producer == batch.tag;
  const bool has_history = batch.diagnostics.history_committed || owns_history;
  if (has_history &&
      (bank_changed || stream.emitter_tag(end) != batch.tag ||
       stream.maps.resident.load(std::memory_order_acquire) != profile ||
       world.lifetime != history::CurrentLifetime())) {
    batch.diagnostics.history_detail.reject(history::Fault::lifetime);
    if (batch.diagnostics.history_committed) batch.status = mission::EmitterStatus::bank_changed;
    history_writer.Invalidate(history::Fault::lifetime);
  }
  if (batch.status != mission::EmitterStatus::complete) {
    if (owns_history && history_writer.producer.update_ns) history_writer.Invalidate(history::Fault::owner);
    batch.count = 0;
    batch.material_count = 0;
    batch.fade_count = 0;
  }
  stream.publish_emitters(batch);
}

void DrawEmitterIndices(PPCContext& ctx, uint8_t* base, emitter::Draw& draw) {
  auto& diagnostics = draw.source.pass.batch.diagnostics;
  const bool expected = ctx.r3.u32 == draw.source.pass.device && ctx.r4.u32 == 4 &&
                        !ctx.r5.u32 && ctx.r6.u32 == draw.first_index &&
                        ctx.r7.u32 == draw.index_count;
  // A callback with mismatched arguments is a range fault once, not
  // also a missing device binding on return from the wrapper.
  if (std::exchange(draw.observed_callback, true)) {
    emitter::RecordFault(diagnostics, mission::EmitterFault::duplicate);
  } else if (expected) {
    emitter::RecordFault(diagnostics, emitter::ObserveRange(Reader(base), draw));
  } else {
    emitter::RecordFault(diagnostics, mission::EmitterFault::range);
  }
  __imp__sub_823A6C50(ctx, base);
}
#endif

Tag Current(Control& control) {
  if (drawing) return drawing->tag;
  if (producer) return {producer->ticket.epoch, producer->ticket.update};
  return {control.Epoch()};
}

Control* Watching() {
  auto* control = ActiveControl();
  return control && control->Window(NowNs()) ? control : nullptr;
}

Control* Detailed() {
  auto* control = ActiveControl();
  return control && control->Detail(NowNs()) ? control : nullptr;
}

void MissingRead(Control& control, Kind site, uint64_t id = 0) {
  control.Record(NowNs(), Current(control), Kind::Missing, {uint64_t(site), id});
  control.Break(Gap::Memory);
}

// Only U samples its prologue state. A later U can already be changing
// it before taking free while D is still working on the preceding bank.
bool ReadPhaseState(const Reader& read, Phase& phase) {
  uint32_t depth, request, sequence;
  uint8_t loading, paused, changing;
  if (!read.Word(kGame, phase.mode) || !read.Word(0x82B5B5EC, phase.state) ||
      !read.Byte(0x82B4766D, loading) || !read.Byte(0x82B4766E, paused) ||
      !read.Word(0x82B4772C, depth) || !read.Byte(kGame + 12, changing) ||
      !read.Word(kGame + 20, request) || !read.Word(0x82B47684, sequence)) {
    return false;
  }
  phase.flags = (loading ? 1u : 0u) | (paused ? 2u : 0u) | (depth ? 4u : 0u) |
                (changing ? 8u : 0u) | (request != UINT32_MAX ? 16u : 0u) |
                (!sequence ? 32u : 0u) | (n3::recomp::MovieOpen() ? 64u : 0u);
  // A sequence can also run at the end of the mission or under a window.
  if (sequence && phase.mode == 1) {
    uint8_t cinema;
    if (!read.Byte(uint64_t(sequence) + 52, cinema)) return false;
    if (cinema) phase.flags |= 128;
  }
  return true;
}

bool ReadPhase(Control& control, const Reader& read, Phase& phase, uint32_t site) {
  if (!ReadPhaseState(read, phase)) {
    MissingRead(control, Kind::Mode);
    return false;
  }
  control.Record(NowNs(), Current(control), Kind::Mode,
                 {site, phase.mode, phase.state, phase.flags});
  if (!phase.Mission()) control.Break(Gap::Scene);
  return phase.Mission();
}

bool ReadPublication(Control& control, const Reader& read, Ticket& ticket) {
  if (!ReadPhase(control, read, ticket.phase, 1)) return false;
  // U flipped W just before signalling ready. Its slot is still private.
  uint32_t engine, next, serial, global;
  if (!read.Word(kEngine, engine) || !engine || !read.Word(0x82B47748, next) || next > 1 ||
      !read.Word(uint64_t(engine) + 20392 + 4 * (next ^ 1u), serial) ||
      !read.Word(0x82B47724, global)) {
    MissingRead(control, Kind::Ready);
    return false;
  }
  ticket.bank = {channel.ready, engine, next ^ 1u, serial, channel.stop, channel.thread};
  if (global != serial) control.Break(Gap::Sequence);
  return global == serial;
}

// D entered the full branch with the engine in r3, after ready and the
// original stop probe. D alone flips R later in C268. Until it returns
// free, U can only write the other slot. Never read global N from D.
void JoinDrawing(Control& control, const Reader& read, uint32_t engine, Bank& bank) {
  bank = {drawing->wait.handle, engine, 0, 0, drawing->wait.stop,
          rex::kernel::ThreadState::GetBoundThreadID()};
  if (!engine || !read.Word(0x82B4774C, bank.index) || bank.index > 1 ||
      !read.Word(uint64_t(engine) + 20392 + 4 * bank.index, bank.serial)) {
    MissingRead(control, Kind::Full);
    return;
  }
  auto& ticket = drawing->ticket;
  ticket = control.Take(bank);
  if (!ticket.update) return;  // Already counted. Leave a newer epoch intact.
  if (ticket.epoch != drawing->tag.epoch || !ticket.phase.Mission()) {
#ifdef N3_FPS60_SDK
    control.Actors().Lose(ticket.actors_token);
#endif
    ticket = {};
    control.Break(Gap::Handoff);
    return;
  }
  drawing->tag.update = ticket.update;
  drawing->scene = Scene::Full;
#ifdef N3_FPS60_SDK
  if (ticket.actors_token && !control.Actors().Take(ticket.actors_token, ActorPermit(ticket))) {
    control.Actors().Lose(ticket.actors_token);
    ticket.actors_token = {};
  }
  drawing->frame = control.BeginScene(*drawing);
#endif
  const auto& phase = ticket.phase;
  control.Record(NowNs(), drawing->tag, Kind::Mode, {0, phase.mode, phase.state, phase.flags});
}

void Boundary(uint32_t site) {
  if (auto* control = Watching()) {
    control->Record(NowNs(), Current(*control), Kind::Boundary, {site});
    control->Break(Gap::Boundary);
  }
}

}  // namespace

uint64_t PublishingId() { return publishing; }

extern "C" void sub_8223FC78(PPCContext& ctx, uint8_t* base) {
  channel = {};
  Boundary(0x8223FC78);
  __imp__sub_8223FC78(ctx, base);
  // G16 initializes all four cells here, before loading and the first
  // ready. FD68 tears them down only after D acknowledges exit. Capture
  // once, even before Arm, and compare actual call arguments thereafter.
  if (auto* control = ActiveControl()) {
    const Reader read(base);
    if (!read.Word(kReady, channel.ready) || !read.Word(kFree, channel.free) ||
        !read.Word(0x82B476F0, channel.stop) || !read.Word(0x82B476EC, channel.thread) ||
        !channel.ready || !channel.free || !channel.stop || !channel.thread) {
      channel = {};
      MissingRead(*control, Kind::Boundary);
    }
  }
}

extern "C" void sub_8223FD68(PPCContext& ctx, uint8_t* base) {
  const auto retired = std::exchange(channel, Channel{});
  Boundary(0x8223FD68);
  __imp__sub_8223FD68(ctx, base);
  // D can take the stop path after its last wait, without drawing the bank.
  if (auto* control = Watching()) control->RetireChannel(retired.ready, retired.thread);
}

extern "C" void sub_8224E0B8(PPCContext& ctx, uint8_t* base) {
#ifdef N3_FPS60_SDK
  if (auto* c = ActiveControl()) c->Actors().Reset();
#endif
  Boundary(0x8224E0B8);
  __imp__sub_8224E0B8(ctx, base);
}

#ifdef N3_VULKAN_MISSION_LIVE
extern "C" void sub_82208CC0(PPCContext& ctx, uint8_t* base) {
  auto& capture = mission::sword_capture;
  const auto caller = ctx.lr;
  if (!producer || ctx.r5.u32 != 5010 || !capture.observes(caller))
    return __imp__sub_82208CC0(ctx, base);

  // Both producers keep the results of their marker queries in r27 and
  // r29 through the append. The deferred double-blade path uses emitter 0.
  const bool deferred = caller == 0x820B9830;
  const mission::SwordCapture::Call call{
    .caller = static_cast<uint32_t>(caller),
    .manager = ctx.r3.u32,
    .emitter = ctx.r4.u32,
    .data = ctx.r6.u32,
    .stack = ctx.r1.u32,
    .actor = ctx.r31.u32,
    .event = deferred ? ctx.r26.u32 : ctx.r25.u32,
    .frame = deferred ? ctx.r28.u32 : ctx.r26.u32,
    .channel = deferred ? 0u : ctx.r23.u32,
    .marker0 = ctx.r27.u32,
    .marker1 = ctx.r29.u32,
    .zero_tail = ctx.r7.u32 == 0 && ctx.r8.u32 == 0,
  };
  const int entry_errno = errno;
  const Reader reader(base);
  const auto pending = capture.before(reader, call);
  errno = entry_errno;
  __imp__sub_82208CC0(ctx, base);
  const int exit_errno = errno;
  capture.after(reader, pending, ctx.r3.u32);
  errno = exit_errno;
}

extern "C" void sub_8224E190(PPCContext& ctx, uint8_t* base) {
  const auto caller = ctx.lr;
  if (!producer || (caller != mission::EffectLinks::attach && caller != mission::EffectLinks::detach))
    return __imp__sub_8224E190(ctx, base);
  // Snapshot only the two dispatches from the linked-effect owner. The caller's
  // registers and errno still belong to the guest after its original call.
  auto saved_errno = errno;
  mission::attachments.effects.observe(Reader(base), caller, ctx.r31.u32, ctx.r3.u32,
      ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, [&] {
        errno = saved_errno;
        __imp__sub_8224E190(ctx, base);
        saved_errno = errno;
      });
  errno = saved_errno;
}

extern "C" void sub_821A9A60(PPCContext& ctx, uint8_t* base) {
  // Inspect the completed selection while the dispatcher's action is
  // still current. A second selection always invalidates the first cue.
  if (!producer || !producer->observe_cameras)
    return __imp__sub_821A9A60(ctx, base);
  const auto caller = ctx.lr;
  const auto dispatcher = ctx.r28.u32, trigger = ctx.r31.u32;
  const auto action = ctx.r29.u32, object = ctx.r3.u32;
  __imp__sub_821A9A60(ctx, base);
  const auto saved_errno = errno;
  producer->cue = caller == 0x821BFA64 && !ctx.r3.u32
      ? mission::camera_action(Reader(base), dispatcher, trigger, action, object)
      : mission::CameraCue{};
  errno = saved_errno;
}
#endif

#ifdef N3_VULKAN_MISSION_LIVE
extern "C" void sub_82281A18(PPCContext& ctx, uint8_t* base) {
  // Returns the camera event of a new frame of the cutscene, or null.
  const auto frame = ctx.r4.u32;
  __imp__sub_82281A18(ctx, base);
  if (ctx.r3.u32) mission::cinema_take.cut.store(frame, std::memory_order_relaxed);
}

extern "C" void sub_8222CB10(PPCContext& ctx, uint8_t* base) {
  // Starts the loaded cutscene, unless its clock already skips it.
  const auto sequence = ctx.r3.u32;
  __imp__sub_8222CB10(ctx, base);
  const auto saved_errno = errno;
  uint8_t active;
  if (Reader(base).Byte(uint64_t(sequence) + 52, active) && active) mission::cinema_take.start();
  errno = saved_errno;
}

// One snapshot for the two layers. The second call has already reused
// r31, so read the map object at the enclosing function's entry.
static thread_local const mission::MinimapView* active_minimap;

extern "C" void sub_821F3988(PPCContext& ctx, uint8_t* base) {
  const auto saved_errno = errno;
  const auto frame = mission::minimap_frame(Reader(base), ctx.r3.u32, mission::detail::kPlayerActor);
  const auto previous = std::exchange(active_minimap, &frame);
  errno = saved_errno;
  __imp__sub_821F3988(ctx, base);
  active_minimap = previous;
}

extern "C" void sub_8227BB40(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x821F3074 || ctx.lr == 0x821F30D8) {
    const mission::BandRect rect{ctx.r5.s32, ctx.r6.s32, ctx.r7.s32, ctx.r8.s32};
    const auto band = mission::cover_band(ctx.lr, ctx.r4.u32, rect);
    if (band != rect) {
      ctx.r5.s64 = band.x;
      ctx.r6.s64 = band.y;
      ctx.r7.s64 = band.width;
      ctx.r8.s64 = band.height;
    }
  } else if (ctx.lr == 0x821F3AB4 || ctx.lr == 0x821F3B28) {
    const mission::MinimapRect rect{ctx.r5.s32, ctx.r6.s32, ctx.r7.s32, ctx.r8.s32};
    const auto pass = ctx.lr == 0x821F3AB4 ? 8u : 2u;
    if (ctx.r4.u32 == pass && rect == mission::kMinimapQuad &&
        active_minimap && active_minimap->source.width) {
      const auto scaled = active_minimap->output;
      ctx.r5.s64 = scaled.x;
      ctx.r6.s64 = scaled.y;
      ctx.r7.s64 = scaled.width;
      ctx.r8.s64 = scaled.height;
      // Replace only the four by-value texture coordinates for this draw.
      const auto uv = active_minimap->source;
      const auto sp = ctx.r1.u32;
      REX_STACK_STORE_U32(sp + 116, uv.x);
      REX_STACK_STORE_U32(sp + 124, uv.y);
      REX_STACK_STORE_U32(sp + 132, uv.x + uv.width);
      REX_STACK_STORE_U32(sp + 140, uv.y + uv.height);
    }
  }
  __imp__sub_8227BB40(ctx, base);
}

extern "C" void sub_8223F6F0(PPCContext& ctx, uint8_t* base) {
  // The scene loader runs on U and blocks it until the mission is loaded.
  const auto saved_errno = errno;
  mission::begin_loading(Reader(base));
  errno = saved_errno;
  __imp__sub_8223F6F0(ctx, base);
}
#endif

extern "C" void sub_8223FE70(PPCContext& ctx, uint8_t* base) {
#ifdef N3_VULKAN_MISSION_LIVE
  const bool game_update = ctx.lr == mission_ui::kUpdateReturn;
  mission::attachments.begin_update(game_update);
  mission::sword_capture.begin_update(game_update && !producer);
  const ClearUpdateCaptures clear_captures;
#endif
  auto* control = Watching();
  Producer current;
  Scope scope(producer, &current);
#ifdef N3_VULKAN_MISSION_LIVE
  current.observe_cameras = game_update && !scope.previous;
#endif
  if (control) {
    current.ticket = {control->Epoch(), control->Next()};
    if (!control->Record(NowNs(), Current(*control), Kind::Update, {ctx.lr})) {
      current.ticket = {};
      control = nullptr;
    } else if (scope.previous || ctx.lr != 0x8223D7F4 || n3::recomp::MovieOpen()) {
      control->Break(Gap::Scene);
    }
  }
  __imp__sub_8223FE70(ctx, base);
#ifdef N3_VULKAN_MISSION_LIVE
  if (game_update) {
    if (const char* directory = mission_ui::ReportDirectory()) {
      const auto saved_errno = errno;
      mission_ui::Observe(directory, NowNs(), [base] {
        const Reader read(base);
        Phase phase{};
        const bool valid = ReadPhaseState(read, phase);
        return mission_ui::ReadUi(read, phase, valid);
      });
      errno = saved_errno;
    }
  }
#endif
#ifdef N3_FPS60_SDK
  if (control && !current.sent) control->Actors().Lose(current.ticket.actors_token);
#endif
  if (control && control->Record(NowNs(), Current(*control), Kind::Updated,
                                 {current.permit, current.physics, current.sent}) &&
      !current.sent && current.ticket.epoch == control->Epoch()) {
    control->Break(Gap::Handoff);
  }
}

extern "C" void sub_8225FBE8(PPCContext& ctx, uint8_t* base) {
  if (auto* control = Watching()) {
    const double delta = ctx.f1.f64;
    control->Record(NowNs(), Current(*control), Kind::Physics,
                    {std::bit_cast<uint64_t>(delta), ctx.r3.u32, ctx.lr});
    if (producer && producer->permit && !producer->physics && !producer->sent &&
        ctx.r3.u32 && ctx.lr == 0x82240304) {
      producer->physics = true;
      producer->ticket.delta = delta;
    } else if (!producer || producer->ticket.update) {
      control->Break(Gap::Delta);
    }
  }
  __imp__sub_8225FBE8(ctx, base);
}

extern "C" void sub_8252EF40(PPCContext& ctx, uint8_t* base) {
  const auto lr = ctx.lr;
  const auto handle = ctx.r3.u32, timeout = ctx.r4.u32;
  if (lr == 0x8223FEB8 && producer && producer->ticket.update &&
      handle && channel.free == handle && timeout == UINT32_MAX) {
    // U has processed state and may now block behind D. Invalidate a
    // transition here, before it can be hidden by a later publication.
    if (auto* control = Watching(); control && producer->ticket.epoch == control->Epoch()) {
      Phase phase;
      ReadPhase(*control, Reader(base), phase, 2);
    }
  }
  __imp__sub_8252EF40(ctx, base);
  const bool ready = lr == 0x8223D93C || lr == 0x8223D970;
  const bool probe = lr == 0x8223D94C || lr == 0x8223D97C;
  if (!ready && !probe && lr != 0x8223FEB8) return;
  auto* control = ActiveControl();
  if (!control) return;
  const auto result = ctx.r3.u32;
  const auto ns = NowNs();
  const bool watching = control->Window(ns);
  if (watching) control->Record(ns, Current(*control), Kind::Wait, {lr, handle, result});
  // The wait can straddle Arm. Keep only the actual arguments and results,
  // without reading guest synchronization cells on D.
  if (probe) {
    acquired.stop = !timeout && result == 0x102 ? handle : 0;
    if (watching && !acquired.stop) control->Break(Gap::Boundary);
  } else if (ready) {
    acquired = {timeout == UINT32_MAX && !result ? handle : 0};
    if (watching && !acquired.handle) control->Break(Gap::Handoff);
  } else if (watching) {
    if (producer && !producer->permit && timeout == UINT32_MAX && !result &&
        handle && channel.free == handle) {
      producer->permit = true;
      producer->ticket.free = handle;
    } else {
      control->Break(Gap::Handoff);
    }
  }
}

extern "C" void sub_8252F760(PPCContext& ctx, uint8_t* base) {
  auto* control = Watching();
  const auto lr = ctx.lr;
  const auto handle = ctx.r3.u32;
#ifdef N3_VULKAN_MISSION_FEED
  if (lr == 0x822403BC && handle && ctx.r4.u32 == 1) {
    const auto saved_errno = errno;
    static n3::mission::Capture capture;
    capture.offer(Reader(base));
    errno = saved_errno;
  }
#endif
#ifdef N3_VULKAN_MISSION_LIVE
  // C268 has drained removals and advanced R. Release before waking the
  // next update, never across the wait for presentation.
  if (lr == 0x822406D0 && drawing && handle && ctx.r4.u32 == 1 &&
      drawing->player_graph.owns_lock()) drawing->player_graph.unlock();
  if (lr == 0x822403BC && handle && ctx.r4.u32 == 1) {
    const auto saved_errno = errno;
    const Reader reader(base);
    Phase phase{};
    if (!ReadPhaseState(reader, phase)) phase.flags = UINT32_MAX;
    if (mission::mission_phase(phase.mode, phase.state, phase.flags) == mission::Result::ok)
      mission::attachments.seal(reader);
    else mission::attachments.clear();
    mission::offer_world(reader, phase.mode, phase.state, phase.flags,
                         producer && producer->cue ? &*producer->cue : nullptr,
                         recomp::DrawDistanceScale());
    mission::attachments.clear();
    mission::sword_capture.clear();
    errno = saved_errno;
  } else if (lr == 0x822403BC) {
    mission::attachments.clear();
    mission::sword_capture.clear();
  }
#endif
  if (control) {
    if (lr == 0x822403BC) {
      if (!producer || producer->sent || !handle || channel.ready != handle || ctx.r4.u32 != 1) {
        control->Break(Gap::Handoff);
      } else if (producer->ticket.update && producer->ticket.epoch == control->Epoch()) {
        if (!producer->permit || !producer->physics) control->Break(Gap::Handoff);
        else if (ReadPublication(*control, Reader(base), producer->ticket)) {
#ifdef N3_FPS60_SDK
          auto& ticket = producer->ticket;
          if (ticket.actors_token && !control->Actors().Seal(ticket.actors_token, ActorPermit(ticket))) {
            control->Actors().Lose(ticket.actors_token);
            ticket.actors_token = {};
          }
#endif
          producer->sent = control->Publish(producer->ticket);
        }
      }
      const auto bank = producer ? producer->ticket.bank : Bank{};
      control->Record(NowNs(), Current(*control), Kind::Ready,
                      {handle, bank.index, bank.serial, producer && producer->sent});
    } else if (lr == 0x822406D0 && drawing && !drawing->released && ctx.r4.u32 == 1 && handle) {
      // A discarded notification must still return its permit. There is
      // no ticket to certify or invalidate again in that case.
      if (drawing->ticket.update && drawing->ticket.free != handle) control->Break(Gap::Handoff);
      else drawing->released = true;
    } else {
      // Loading, shutdown wake, permission reset or an unexplained release.
      control->Break(Gap::Boundary);
    }
  }
  __imp__sub_8252F760(ctx, base);
  if (control) {
    control->Record(NowNs(), Current(*control), Kind::Release, {lr, handle, ctx.r3.u32});
    if (ctx.r3.u32 != 1) control->Break(Gap::Handoff);
  }
}

extern "C" void sub_82240418(PPCContext& ctx, uint8_t* base) {
  auto* control = Watching();
  Drawing current;
  Scope scope(drawing, &current);
  current.wait = std::exchange(acquired, Wait{});
#ifdef N3_VULKAN_MISSION_LIVE
  current.emitter_world = !scope.previous && ctx.lr == 0x8223D964 && ctx.r3.u32 == kGame;
  if (!current.emitter_world) history_writer.Invalidate(history::Fault::owner);
  Scope history_scope(history_world, static_cast<HistoryWorld*>(nullptr));
  if (!scope.previous) current.player_graph = std::unique_lock(mission::EffectLinks::drawing);
#endif
  if (control) {
    current.entry_ns = NowNs();
    current.tag = {control->Epoch(), 0, control->Next()};
    const bool normal = !scope.previous && ctx.lr == 0x8223D964 && ctx.r3.u32 == kGame;
    if (!control->Record(current.entry_ns, current.tag, Kind::Draw,
                         {ctx.lr, current.wait.handle, current.wait.stop})) {
      current.tag = {};
      control = nullptr;
    } else if (!normal) {
      current.scene = Scene::Menu;
      control->Break(Gap::Scene);
    } else if (!current.wait.handle || !current.wait.stop) {
      control->Break(Gap::Handoff);
    }
  }
  __imp__sub_82240418(ctx, base);
#ifdef N3_VULKAN_MISSION_LIVE
  if (!current.history_world_seen || n3::recomp::MovieOpen())
    history_writer.Invalidate(history::Fault::owner);
#endif
#ifdef N3_FPS60_SDK
  if (auto* active = ActiveControl()) EndReservations(*active);
#endif
  if (!control) return;
  if (n3::recomp::MovieOpen()) current.scene = Scene::Movie;
  if (!current.released && current.scene == Scene::Full) current.scene = Scene::Unknown;
  const auto end = NowNs();
  // None of the guest samples yet proves generation, pass and CP consumption.
  // Leave the verified set empty, even if we captured many transforms.
#ifdef N3_FPS60_SDK
  auto& token = current.ticket.actors_token;
  if (control->Variants()) {
    if (current.frame) control->AbandonScene(*current.frame, token);
    else if (token) control->Actors().Lose(token);
    token = {};
  }
  if (token && (current.scene != Scene::Full || !control->Detail(end) ||
                !control->Actors().Close(token, control->Epoch(), current.uploaded))) {
    control->Actors().Lose(token);
    token = {};
  }
  const auto result = control->FinishDraw(current, end, {});
  if (token && !result.batch.valid) control->Actors().Lose(token);
#else
  control->FinishDraw(current, end, {});
#endif
  if (control->Window(end) && control->Detail(current.entry_ns) && current.scene == Scene::Full) {
    if (!current.cameras) control->Unproven(Missing::Camera);
    if (!current.worlds) control->Unproven(Missing::World);
    if (!current.instances) control->Unproven(Missing::Instance);
  }
}

extern "C" void sub_8224B310(PPCContext& ctx, uint8_t* base) {
  // The trace can arm between entering this function and its helper. Keep
  // the nesting context even then, separately from ownership of the ticket.
  const uint32_t engine = drawing && ctx.lr == 0x822405B8 ? ctx.r3.u32 : 0;
  if (auto* control = Watching()) {
    Bank bank{};
    if (!drawing || drawing->scene != Scene::Unknown || ctx.lr != 0x822405B8 ||
        n3::recomp::MovieOpen()) {
      control->Break(Gap::Scene);
    } else if (drawing->tag.draw && drawing->wait.handle && drawing->wait.stop) {
      JoinDrawing(*control, Reader(base), engine, bank);
    }
    control->Record(NowNs(), Current(*control), Kind::Full,
                    {ctx.lr, bank.index, bank.serial, bank.thread});
  }
  uint32_t unused = 0;
  Scope scope(drawing ? drawing->full_engine : unused, engine);
#ifdef N3_VULKAN_MISSION_LIVE
  if (engine && drawing->emitter_world && !emitter_frame && !n3::recomp::MovieOpen()) {
    if (auto* stream = n3_scene_stream(); stream && stream->campaign) {
      DrawEmitterWorld(*stream, engine, ctx, base);
      return;
    }
  }
  Scope frame_scope(emitter_frame, static_cast<mission::EmitterBatch*>(nullptr));
  Scope mesh_scope(mesh_frame, static_cast<effect_mesh::Frame*>(nullptr));
  Scope world_scope(history_world, static_cast<HistoryWorld*>(nullptr));
#endif
  __imp__sub_8224B310(ctx, base);
}

#ifdef N3_VULKAN_MISSION_LIVE
extern "C" void sub_8224C190(PPCContext& ctx, uint8_t* base) {
  // 8224BB88 preserves its second-list flag in r30 and the engine in r31.
  if (auto* frame = mesh_frame; frame && ctx.lr == 0x8224BC08 && ctx.r30.u32 == 1 &&
      ctx.r3.u32 == frame->batch.tag.bank.engine && ctx.r31.u32 == ctx.r3.u32) {
    effect_mesh::List list{*frame};
    const bool eligible = effect_mesh::OpenList(Reader(base), list);
    Scope scope(mesh_list, eligible ? &list : nullptr);
    __imp__sub_8224C190(ctx, base);
    return;
  }
  Scope scope(mesh_list, static_cast<effect_mesh::List*>(nullptr));
  __imp__sub_8224C190(ctx, base);
}

extern "C" void sub_8226E808(PPCContext& ctx, uint8_t* base) {
  if (auto* list = mesh_list; mesh_frame && list && !list->opaque && &list->frame == mesh_frame &&
      ctx.lr == 0x8224C230) {
    effect_mesh::Graphic graphic{*list, ctx.r3.u32};
    const bool eligible = effect_mesh::InList(Reader(base), graphic, ctx.r30.u32, ctx.r4.u32);
    Scope scope(mesh_graphic, eligible ? &graphic : nullptr);
    __imp__sub_8226E808(ctx, base);
    effect_mesh::ClosePart(graphic);
    return;
  }
  Scope scope(mesh_graphic, static_cast<effect_mesh::Graphic*>(nullptr));
  __imp__sub_8226E808(ctx, base);
}

// 8226E330 keeps the object in r31 and the part in r30, 8226E808 in r29 and r31.
static uint32_t MeshObject(const PPCContext& ctx) {
  return mesh_list->opaque ? ctx.r31.u32 : ctx.r29.u32;
}

static uint32_t MeshDescriptor(const PPCContext& ctx) {
  return mesh_list->opaque ? ctx.r30.u32 : ctx.r31.u32;
}

extern "C" void sub_822D0C40(PPCContext& ctx, uint8_t* base) {
  auto* graphic = mesh_graphic;
  const bool own_part = mesh_frame && mesh_list && graphic && &graphic->list == mesh_list &&
                        ctx.lr == mesh_list->sites().open && MeshObject(ctx) == graphic->object;
  if (own_part) {
    effect_mesh::OpenPart(Reader(base), *graphic, ctx.r3.u32, ctx.r4.u32,
                          mesh_list->opaque ? ctx.r25.u32 : ctx.r24.u32, ctx.r7.u32, ctx.r6.u32);
  } else if (graphic && graphic->part.effect) {
    effect_mesh::Reject(graphic->part, effect_mesh::Fault::branch);
  }
  __imp__sub_822D0C40(ctx, base);
  if (own_part && graphic->part.effect && graphic->part.fault == effect_mesh::Fault::none &&
      (!Reader(base).Word(std::uint64_t{graphic->list.device} + 11408, graphic->part.declaration) ||
       !graphic->part.declaration)) effect_mesh::Reject(graphic->part, effect_mesh::Fault::declaration);
}

// A call of the open part from `site`, one of the return addresses of its list.
static bool FromMeshPart(const PPCContext& ctx, uint32_t effect_mesh::Sites::*site) {
  const auto* graphic = mesh_graphic;
  return mesh_frame && mesh_list && graphic && &graphic->list == mesh_list &&
         graphic->part.effect && graphic->part.fault == effect_mesh::Fault::none &&
         ctx.lr == mesh_list->sites().*site && MeshObject(ctx) == graphic->object &&
         MeshDescriptor(ctx) == graphic->part.descriptor && ctx.r3.u32 == graphic->part.piece &&
         ctx.r4.u32 == mesh_list->context && ctx.r5.u32 == graphic->part.effect;
}

static bool PreparingEffectMesh(const PPCContext& ctx) {
  return FromMeshPart(ctx, &effect_mesh::Sites::prepare);
}

extern "C" void sub_822CF5A0(PPCContext& ctx, uint8_t* base) {
  const bool eligible = FromMeshPart(ctx, &effect_mesh::Sites::draw);
  Scope scope(mesh_draw, eligible ? mesh_graphic : nullptr);
  __imp__sub_822CF5A0(ctx, base);
}

extern "C" void sub_822CF878(PPCContext& ctx, uint8_t* base) {
  const bool eligible = FromMeshPart(ctx, &effect_mesh::Sites::draw);
  Scope scope(mesh_draw, eligible ? mesh_graphic : nullptr);
  __imp__sub_822CF878(ctx, base);
}

extern "C" void sub_8224FC88(PPCContext& ctx, uint8_t* base) {
  const auto engine = uint64_t{ctx.r3.u32};
  uint32_t effects, id;
  const Reader read(base);
  const bool replaces_history = engine && ctx.r4.u32 < 2048 &&
      read.Word(engine + 304, effects) && effects &&
      read.Word(uint64_t(effects) + 124, id) && id == ctx.r4.u32;
  HistoryForeignCall changing(replaces_history);
  if (replaces_history) history_writer.Invalidate(history::Fault::lifetime);
  __imp__sub_8224FC88(ctx, base);
}

extern "C" void sub_822AACC8(PPCContext& ctx, uint8_t* base) {
  HistoryForeignCall changing(true);
  history_writer.Invalidate(history::Fault::lifetime);
  __imp__sub_822AACC8(ctx, base);
}

extern "C" void sub_822AB2A0(PPCContext& ctx, uint8_t* base) {
  HistoryForeignCall changing(true);
  history_writer.Invalidate(history::Fault::lifetime);
  __imp__sub_822AB2A0(ctx, base);
}

extern "C" void sub_823A0C50(PPCContext& ctx, uint8_t* base) {
  auto* resolve = history_resolve;
  const auto device = ctx.r3.u32, cursor = ctx.r4.u32;
  const bool related = resolve && ctx.lr == history::kCopyCaller && resolve->device == device;
  // The two other RC3 callers set RB_MODECONTROL to a raster mode before drawing to EDRAM.
  const bool edram = ctx.lr == 0x823A7280 || ctx.lr == 0x823A78A0;
  HistoryForeignCall foreign(!related && !edram && !drawing);
  const Reader read(base);
  const bool inspect = related && resolve->inspect;
  if (related && (inspect || resolve->track_foreign)) {
    ++resolve->callbacks;
    resolve->read_copy = history::ReadCopy(read, device, resolve->copy);
    if (inspect) {
      uint32_t published;
      resolve->push_window =
          history::ReadPushWindow(read, device, published, resolve->window) && published == cursor;
      resolve->read_source = read.Word(uint64_t(device) + 12536, resolve->source);
    }
    if (resolve->track_foreign && resolve->callbacks == 1) {
      if (resolve->read_copy && resolve->read_pass_flags) {
        resolve->foreign = history::ForeignWriteSpan(
            read, device, resolve->copy, resolve->destination, resolve->rect, resolve->point,
            resolve->base_subresource, (resolve->pass_flags & 0x10u) != 0);
      } else {
        resolve->foreign.fault = history::Fault::copy_read;
      }
    }
  } else if (!related && !edram) {
    if (resolve) resolve->interrupted = true;
    history_writer.Invalidate(history::Fault::unknown_writer, history::Fault::submission_callback);
  }
  __imp__sub_823A0C50(ctx, base);
  if (inspect && resolve->push_window && history::EncodedBinSetup(read, cursor, ctx.r3.u32))
    resolve->end = ctx.r3.u32;
}

extern "C" void sub_823A0D60(PPCContext& ctx, uint8_t* base) {
  auto* world = history_world;
  const auto device = ctx.r3.u32, destination = ctx.r6.u32, lr = uint32_t(ctx.lr);
  const bool world_site = world && lr == history::kWorldResolve;
  const bool base_subresource = !ctx.r8.u32 && !ctx.r9.u32;
  const bool full_base = !ctx.r5.u32 && !ctx.r7.u32 && base_subresource;
  HistoryForeignCall foreign(!drawing);
  const Reader read(base);

  auto* outer = history_resolve;
  if (outer) {
    outer->interrupted = true;
    history_writer.Invalidate(history::Fault::unknown_writer, history::Fault::submission_callback);
  }
  const auto producer = history_writer.producer;
  const auto producer_lifetime = history_writer.proof.lifetime;
  const auto protected_span = history_writer.proof.texture.span;
  history::Texture texture;
  if (full_base && world_site) texture = history::ReadTexture(read, destination);

  HistoryResolve resolve{.device = device, .destination = destination,
                         .rect = ctx.r5.u32, .point = ctx.r7.u32,
                         .inspect = world_site && device != 0,
                         .track_foreign = producer.update_ns != 0,
                         .base_subresource = base_subresource, .interrupted = outer != nullptr};
  if (resolve.track_foreign && device)
    resolve.read_pass_flags = read.Byte(uint64_t(device) + 10432, resolve.pass_flags);
  Scope scope(history_resolve, &resolve);
  Scope pending(history_copy_pending, history_copy_pending || resolve.track_foreign);
  // Consumer rejections from the preceding pass must not veto this writer.
  history::Diagnostics observed;
  auto* diagnostics = world_site ? &observed : nullptr;
  uint32_t effects{}, id{}, live;
  const auto engine = world_site ? world->batch.tag.bank.engine : 0;
  const auto version = history::CurrentLifetime();
  if (diagnostics) {
    ++diagnostics->world_candidates;
    using history::Fault;
    auto& sweep = world->sweep;
    if (sweep.faults) diagnostics->faults |= history::FaultBit(Fault::owner) | sweep.faults;
    if (!version || version != world->lifetime) diagnostics->reject(Fault::owner, Fault::lifetime);
    if (!engine || ctx.r31.u32 != engine) diagnostics->reject(Fault::owner, Fault::owner_scope);
    if (!world->camera || world->batch.status != mission::EmitterStatus::complete)
      diagnostics->reject(Fault::owner, Fault::owner_pass);
    if (!world->device || device != world->device || device != sweep.device || world->context != sweep.context)
      diagnostics->reject(Fault::owner, Fault::owner_device);

    uint32_t active, count, context, target;
    if (!read.Word(uint64_t(engine) + 20424, active) || active || sweep.direct_camera != world->camera)
      diagnostics->reject(Fault::owner, Fault::owner_camera);
    if (sweep.active_camera || sweep.direct_mask != 7 || !sweep.count ||
        !read.Word(uint64_t(engine) + 20400, count) || count != sweep.count ||
        sweep.closed != std::array{count, count, count})
      diagnostics->reject(Fault::owner, Fault::owner_sweep);
    if (!read.Word(uint64_t(engine) + 22156, context) || context != world->context)
      diagnostics->reject(Fault::owner, Fault::owner_device);
    if (!world->color_target || sweep.scene_target != world->color_target ||
        !read.Word(uint64_t(device) + 12536, target) || target != world->color_target)
      diagnostics->reject(Fault::owner, Fault::owner_target);

    if (!full_base || ctx.r4.u32 || ctx.r10.u32) diagnostics->reject(Fault::destination, Fault::destination_args);
    if (!history::HistoryObject(read, engine, effects, id, live) || live != destination)
      diagnostics->reject(Fault::destination, Fault::destination_object);
    if (full_base && !texture.span) diagnostics->reject(Fault::destination, Fault::destination_fetch);
    if (texture.span && (texture.format != history::kHistoryFormat ||
                         texture.width != world->width || texture.height != world->height))
      diagnostics->reject(Fault::destination, Fault::destination_extent);
  }

  __imp__sub_823A0D60(ctx, base);
  using history::Fault;
  if (resolve.track_foreign && history_writer.producer == producer &&
      history_writer.proof.lifetime == producer_lifetime &&
      history_writer.proof.texture.span == protected_span) {
    if (resolve.callbacks != 1 || resolve.interrupted) {
      history_writer.Invalidate(Fault::unknown_writer, Fault::submission_callback);
    } else if (!protected_span) {
      history_writer.Invalidate(Fault::unknown_writer, Fault::copy_extent);
    } else if (!resolve.foreign.span) {
      history_writer.Invalidate(Fault::unknown_writer, resolve.foreign.fault);
    } else if (resolve.foreign.span.overlaps(protected_span)) {
      history_writer.Invalidate(lr == history::kUiResolve ? Fault::possible_ui_write
                                                        : Fault::possible_overlap);
    }
    if (!history_writer.producer.update_ns) {
      history_writer.foreign_site = HistoryCopySite(lr);
      history_writer.foreign_step = resolve.foreign.step;
    }
  }
  if (!diagnostics) return;
  if (resolve.callbacks != 1 || resolve.interrupted) {
    diagnostics->reject(Fault::submission, Fault::submission_callback);
  } else {
    if (!resolve.read_source || !world->color_target || resolve.source != world->color_target)
      diagnostics->reject(Fault::owner, Fault::owner_target);
    if (resolve.read_copy) {
      diagnostics->copy_format = resolve.copy.format();
      history::CheckWorldCopy(resolve.copy, texture, *diagnostics);
    } else {
      diagnostics->reject(Fault::copy_state, Fault::copy_read);
    }
    if (!resolve.push_window) {
      diagnostics->reject(Fault::submission, Fault::submission_cursor);
    } else if (!resolve.end) {
      diagnostics->reject(Fault::submission, Fault::submission_bin);
    } else if (const auto result = history::CommittedDraw(read, device, resolve.end, resolve.window);
               result != Fault::none) {
      diagnostics->reject(Fault::submission, result);
    }
  }
  mission::EmitterBank bank;
  if (!emitter::ReadBank(read, engine, bank) || bank != world->batch.tag.bank)
    diagnostics->reject(Fault::submission, Fault::sequence);
  if (!version || version != history::CurrentLifetime())
    diagnostics->reject(Fault::submission, Fault::lifetime);
  constexpr auto blockers = history::FaultBit(Fault::owner) | history::FaultBit(Fault::destination) |
                            history::FaultBit(Fault::copy_state) | history::FaultBit(Fault::submission);
  auto& bank_diagnostics = world->batch.diagnostics.history_detail;
  bank_diagnostics.faults |= diagnostics->faults;
  bank_diagnostics.world_candidates += diagnostics->world_candidates;
  if (resolve.read_copy) bank_diagnostics.copy_format = diagnostics->copy_format;
  if (diagnostics->faults & blockers) return;

  ++bank_diagnostics.world_submitted;
  history_writer.producer = world->batch.tag;
  history_writer.proof = {{}, device, world->camera, world->color_target, effects, id, texture, version};
}

// These three classes own late effects. Never retain an active capture across
// nested calls of the same class or expose it to another world traversal.
extern "C" void sub_821FD7F8(PPCContext& ctx, uint8_t* base) {
  Scope scope(fog, static_cast<weather::fog::Capture*>(nullptr));
  if (DirectWeather(ctx)) {
    auto source = LiveWeather(mission::WeatherKind::fog, ctx.r3.u32);
    weather::fog::Capture capture{source};
    if (capture.open(Reader(base), ctx.lr)) {
      source.batch.diagnostics.weather.recognized |= weather::bit(source.kind);
      fog = &capture;
      __imp__sub_821FD7F8(ctx, base);
      return;
    }
  }
  __imp__sub_821FD7F8(ctx, base);
}

extern "C" void sub_822117E8(PPCContext& ctx, uint8_t* base) {
  Scope scope(snow, static_cast<weather::snow::Capture*>(nullptr));
  if (DirectWeather(ctx)) {
    auto source = LiveWeather(mission::WeatherKind::snow, ctx.r3.u32);
    weather::snow::Capture capture{source};
    if (capture.open(Reader(base))) {
      source.batch.diagnostics.weather.recognized |= weather::bit(source.kind);
      snow = &capture;
      __imp__sub_822117E8(ctx, base);
      return;
    }
  }
  __imp__sub_822117E8(ctx, base);
}

extern "C" void sub_823A6A10(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == weather::fog::kSubmitCaller && fog && emitter_frame == &fog->ctx.batch)
    fog->submit(Reader(base), ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  else if (ctx.lr == 0x82211AD8 && snow && emitter_frame == &snow->ctx.batch)
    snow->draw(Reader(base), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  __imp__sub_823A6A10(ctx, base);
}

extern "C" void sub_8220F530(PPCContext& ctx, uint8_t* base) {
  Scope scope(rain, static_cast<weather::rain::Capture*>(nullptr));
  if (DirectWeather(ctx) && emitter_frame->tag.map == mission::map_key("YW_AS")) {
    auto source = LiveWeather(mission::WeatherKind::rain, ctx.r3.u32);
    weather::rain::Capture capture{source};
    rain = &capture;
    __imp__sub_8220F530(ctx, base);
    capture.finish(Reader(base));
    return;
  }
  __imp__sub_8220F530(ctx, base);
}

extern "C" void sub_82204728(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x8220F808 && rain && emitter_frame == &rain->ctx.batch) {
    const Reader read(base);
    auto& stats = rain->ctx.batch.diagnostics.weather;
    ++stats.rain;
    stats.recognized |= weather::bit(mission::WeatherKind::rain);
    rain->reserve(read, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    __imp__sub_82204728(ctx, base);
    if (static_cast<int32_t>(ctx.r3.u32) >= 0) rain->reserved(read);
    return;
  }
  __imp__sub_82204728(ctx, base);
}

extern "C" void sub_823A6550(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x8220F83C && rain && emitter_frame == &rain->ctx.batch) {
    const Reader read(base);
    rain->publish(read, ctx.r3.u32);
    __imp__sub_823A6550(ctx, base);
    rain->finish(read);
    return;
  }
  __imp__sub_823A6550(ctx, base);
}

extern "C" void sub_82251630(PPCContext& ctx, uint8_t* base) {
  if (!emitter_frame || !emitter_catalog || ctx.lr != emitter::kParticlePassCaller ||
      ctx.r3.u32 != emitter_frame->tag.bank.engine) {
    Scope scope(emitter_pass, static_cast<emitter::Pass*>(nullptr));
    __imp__sub_82251630(ctx, base);
    return;
  }
  auto& batch = *emitter_frame;
  if (batch.status != mission::EmitterStatus::no_pass) {
    batch.status = mission::EmitterStatus::multiple_passes;
    Scope scope(emitter_pass, static_cast<emitter::Pass*>(nullptr));
    __imp__sub_82251630(ctx, base);
    return;
  }
  emitter::Pass pass{batch, *emitter_catalog};
  const Reader read(base);
  const bool eligible = emitter::OpenPass(read, pass);
  if (eligible && history_world && &history_world->batch == &batch) {
    history_world->context = pass.context;
    history_world->device = pass.device;
    history_world->camera = pass.camera;
    history_world->color_target = pass.color_target;
    history_world->depth_target = pass.depth_target;
    history_world->width = pass.width;
    history_world->height = pass.height;
    history_writer.Attach(read, pass);
  }
  Scope scope(emitter_pass, eligible ? &pass : nullptr);
  __imp__sub_82251630(ctx, base);
}

extern "C" void sub_822A9470(PPCContext& ctx, uint8_t* base) {
  if (!emitter_frame || !emitter_pass) {
    Scope scope(emitter_source, static_cast<emitter::Source*>(nullptr));
    __imp__sub_822A9470(ctx, base);
    return;
  }
  emitter::Source source{*emitter_pass, ctx.r3.u32};
  const bool eligible = ctx.lr == emitter::kEmitterCaller &&
                        ctx.r26.u32 == emitter_frame->tag.bank.engine &&
                        emitter::OpenSource(Reader(base), source, ctx.r4.u32, ctx.r10.u32);
  Scope scope(emitter_source, eligible ? &source : nullptr);
  __imp__sub_822A9470(ctx, base);
}

extern "C" void sub_822A73B0(PPCContext& ctx, uint8_t* base) {
  auto* source = emitter_source;
  if (!emitter_frame || !source || &source->pass != emitter_pass || ctx.lr != emitter::kChildCaller ||
      ctx.r4.u32 != source->pass.context) {
    Scope scope(emitter_draw, static_cast<emitter::Draw*>(nullptr));
    __imp__sub_822A73B0(ctx, base);
    return;
  }
  emitter::Draw draw{*source, ctx.r25.u32, ctx.r3.u32, ctx.r26.u32};
  const bool eligible = emitter::OpenDraw(Reader(base), draw, uint8_t(ctx.r8.u32));
  Scope scope(emitter_draw, eligible ? &draw : nullptr);
  __imp__sub_822A73B0(ctx, base);
}

// A CPU emitter submits two spans only when the active range wraps. Observe
// each wrapper separately and only consume it after a successful Begin and
// a normal return through the inline commit at 823A69F4.
extern "C" void sub_82278E80(PPCContext& ctx, uint8_t* base) {
  auto* draw = emitter_draw;
  if (!emitter_frame || !draw || !draw->immediate || emitter_source != &draw->source ||
      !emitter::ParticleImmediateSite(uint32_t(ctx.lr))) {
    Scope inactive(cpu_emission, static_cast<CpuEmission*>(nullptr));
    __imp__sub_82278E80(ctx, base);
    return;
  }
  auto& d = draw->source.pass.batch.diagnostics;
  ++d.cpu_attempts;
  const auto triangles = ctx.r6.u32;
  const bool exact = ctx.r3.u32 == draw->source.pass.context && ctx.r4.u32 == 4 &&
                     triangles && triangles <= 2 * mission::billboard::detail::kMaxElements && !(triangles & 1) &&
                     ctx.r5.u32 && !(ctx.r5.u32 & 3) && ctx.r5.u32 <= 65536 &&
                     ctx.r7.u32 && ctx.r8.u32 && ctx.r9.u32 == emitter::kImmediateStride;
  if (exact) {
    draw->site = uint32_t(ctx.lr);
    draw->cpu_ib = ctx.r7.u32;
    draw->cpu_vb = ctx.r8.u32;
    draw->cpu_vertices = ctx.r5.u32;
    draw->index_count = 3 * triangles;
  }
  CpuEmission call{*draw};
  {
    Scope scoped(cpu_emission, exact ? &call : nullptr);
    __imp__sub_82278E80(ctx, base);
  }
  if (!exact || !call.device || !call.accepted) {
    d.reject(!exact ? mission::Reject::cpu_range :
             !call.device ? mission::Reject::cpu_device : mission::Reject::cpu_begin);
    emitter::RecordFault(d, exact ? mission::EmitterFault::bindings : mission::EmitterFault::range);
    return;
  }
  ++d.cpu_commits;
  const auto before = d.accepted_elements;
  emitter::RecordFault(d, emitter::ObserveRange(Reader(base), *draw));
  d.cpu_elements += d.accepted_elements - before;
}

extern "C" void sub_823A6930(PPCContext& ctx, uint8_t* base) {
  auto* call = cpu_emission;
  const auto* draw = emitter_draw;
  uint32_t stride;
  const bool exact = call && &call->draw == draw && !call->device && ctx.lr == emitter::kDeviceImmediateCaller &&
                     ctx.r3.u32 == draw->source.pass.device && ctx.r4.u32 == 4 &&
                     !ctx.r5.u32 && ctx.r6.u32 == draw->cpu_vertices && ctx.r7.u32 == draw->index_count &&
                     ctx.r8.u32 == draw->cpu_ib && !ctx.r9.u32 && ctx.r10.u32 == draw->cpu_vb &&
                     Reader(base).Word(uint64_t{ctx.r1.u32} + 84, stride) && stride == emitter::kImmediateStride;
  if (exact) call->device = true;
  Scope scoped(cpu_device, exact ? call : nullptr);
  __imp__sub_823A6930(ctx, base);
}

extern "C" void sub_823A65F8(PPCContext& ctx, uint8_t* base) {
  auto* call = cpu_device;
  const auto* draw = emitter_draw;
  const bool exact = call && call == cpu_emission && &call->draw == draw && ctx.lr == emitter::kImmediateBeginCaller &&
                     ctx.r3.u32 == draw->source.pass.device && ctx.r4.u32 == 4 &&
                     !ctx.r5.u32 && ctx.r6.u32 == draw->cpu_vertices && ctx.r7.u32 == draw->index_count &&
                     !ctx.r8.u32 && ctx.r9.u32 == emitter::kImmediateStride;
  __imp__sub_823A65F8(ctx, base);
  // On error 823A6930 bypasses the copies and commit entirely.
  if (exact) call->accepted = !ctx.r3.u32;
}
#endif

extern "C" void sub_8224BC98(PPCContext& ctx, uint8_t* base) {
  if (auto* control = Watching()) {
    control->Record(NowNs(), Current(*control), Kind::Short, {ctx.lr});
    control->ObserveShort(drawing, ctx.lr,
                          drawing && drawing->full_engine && drawing->full_engine == ctx.r3.u32);
  }
  __imp__sub_8224BC98(ctx, base);
}

#ifdef N3_FPS60_SDK
// Whole-function observations of the same lifetime on both sides of the
// update/draw handoff. Only use values already loaded by the game. In
// particular a pointer match here never licenses another guest memory read.
namespace {

template <actors::Route route, auto original>
void ObserveBirth(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  auto current = c ? c->Actors().BeginBirth(route) : actors::Birth{};
  Scope scope(birth, c ? &current : nullptr);
  original(ctx, base);
  if (c) c->Actors().FinishBirth(current, ctx.r3.u32);
}

}  // namespace

extern "C" void sub_8224D1E8(PPCContext& ctx, uint8_t* base) {
  ObserveBirth<actors::Route::Actor, __imp__sub_8224D1E8>(ctx, base);
}

extern "C" void sub_8224CF28(PPCContext& ctx, uint8_t* base) {
  ObserveBirth<actors::Route::Rigid, __imp__sub_8224CF28>(ctx, base);
}

extern "C" void sub_8224D410(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  const auto engine = ctx.r3.u32;
  auto current = c ? c->Actors().BeginBirth(actors::Route::Camera) : actors::Birth{};
  Scope scope(birth, c ? &current : nullptr);
  __imp__sub_8224D410(ctx, base);
  if (c) c->Actors().FinishCamera(current, engine, ctx.r3.u32, ctx.r4.u32, ctx.r9.u32,
                                  ctx.r5.u32, ctx.r11.u32, ctx.r10.u32);
}

extern "C" void sub_82250078(PPCContext& ctx, uint8_t* base) {
  const auto lr = ctx.lr;
  __imp__sub_82250078(ctx, base);
  if (auto* c = ActiveControl()) {
    c->Actors().Found(birth, lr, ctx.r3.u32, ctx.r9.u32, ctx.r10.u32, ctx.r6.u32);
  }
}

extern "C" void sub_8226DF50(PPCContext& ctx, uint8_t* base) {
  if (auto* c = ActiveControl(); c && birth &&
      (ctx.lr == 0x8224D2B4 || ctx.lr == 0x8224CFD8)) {
    const bool actor = ctx.lr == 0x8224D2B4;
    c->Actors().Install(*birth, ctx.lr, ctx.r31.u32, actor ? ctx.r28.u32 : ctx.r30.u32,
                        ctx.r3.u32, ctx.r4.u32, actor ? ctx.r27.u32 : ctx.r7.u32,
                        actor ? ctx.r6.u32 : ctx.r8.u32, actor ? ctx.r11.u32 : ctx.r5.u32);
  }
  __imp__sub_8226DF50(ctx, base);
}

extern "C" void sub_8224DE10(PPCContext& ctx, uint8_t* base) {
#ifdef N3_VULKAN_MISSION_LIVE
  if (producer && ctx.lr == 0x82215648)
    mission::attachments.effects.removal(ctx.r3.u32, ctx.r4.u32);
#endif
  if (auto* c = ActiveControl()) c->Actors().RequestRemoval(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_8224DE10(ctx, base);
}

extern "C" void sub_82251D38(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  const auto engine = ctx.r3.u32, id = ctx.r4.u32;
  const uint64_t receipt = c ? c->Actors().Retire(engine, id) : 0;
#ifdef N3_VULKAN_MISSION_LIVE
  mission::EffectLinks::retiring(id);
#endif
  __imp__sub_82251D38(ctx, base);
#ifdef N3_VULKAN_MISSION_LIVE
  mission::EffectLinks::retiring(id);
#endif
  if (c) c->Actors().Destroyed(engine, id, receipt);
}

extern "C" void sub_8229D598(PPCContext& ctx, uint8_t* base) {
  // The live type-16 command supplies both IDs and the bone. The later U
  // and D loops have overwritten those registers. Never reread O or T.
  auto* c = ActiveControl();
  actors::Link link;
  uint32_t child = 0;
  if (c && ctx.lr == 0x822525EC && ctx.r3.u32 == ctx.r30.u32) {
    const uint64_t command = ctx.r4.u32;
    const Reader read(base);
    uint32_t parent, bone;
    if (command && read.Word(command + 4, parent) && read.Word(command + 8, bone) &&
        read.Word(command + 12, child)) {
      link = c->Actors().BeginLink(parent, ctx.r3.u32, child, bone);
    }
  }
  __imp__sub_8229D598(ctx, base);
  if (c) {
    // The rigid +72 is a blr. Its table lookup, child ID and receiver
    // survive alongside the old index r11 and incremented count r4.
    const bool installed = ctx.r5.u32 == 0x8218DA88 && ctx.r7.u32 == 0x820512B0 &&
                           ctx.r10.u32 == child && ctx.r8.u32 == 4 * child &&
                           ctx.r4.u32 == ctx.r11.u32 + 1;
    c->Actors().FinishLink(link, installed ? ctx.r11.u32 : UINT32_MAX, ctx.r9.u32, ctx.r3.u32);
  }
}

extern "C" void sub_8229D678(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  actors::Link edit;
  if (c) {
    uint32_t parent = UINT32_MAX;
    if (ctx.lr == 0x8229E39C) parent = ctx.r6.u32;
    else if (ctx.lr == 0x822526BC && ctx.r4.u32)
      Reader(base).Word(uint64_t(ctx.r4.u32) + 4, parent);
    // D678 compacts both arrays. Invalidate even if another edit overlaps.
    edit = c->Actors().BeginLink(parent, ctx.r3.u32, 0, 0);
  }
  __imp__sub_8229D678(ctx, base);
  if (c) c->Actors().FinishLink(edit, UINT32_MAX, 0, 0);
}

extern "C" void sub_8224AF78(PPCContext& ctx, uint8_t* base) {
#ifdef N3_VULKAN_MISSION_LIVE
  const bool mission_prepare = ctx.lr == 0x8224030C;
  if (mission_prepare) {
    const int saved_errno = errno;
    const auto* stream = n3_scene_stream();
    const Reader read(base);
    Phase phase{};
    if (stream && stream->campaign && AttachmentWriterMapped() &&
        ReadPhaseState(read, phase) &&
        mission::mission_phase(phase.mode, phase.state, phase.flags) == mission::Result::ok) {
      mission::attachments.begin_preparation(read, ctx.r3.u32);
    } else {
      mission::attachments.clear();
    }
    errno = saved_errno;
  }
#endif
  auto* c = Detailed();
  const bool valid = c && ctx.lr == 0x8224030C && producer && producer->permit &&
                     producer->physics && !producer->sent && producer->ticket.update &&
                     producer->ticket.epoch == c->Epoch();
  Scope scope(preparing, valid ? producer : nullptr);
  if (preparing) {
    auto& t = preparing->ticket;
    if (scope.previous || t.actors_token) {
      c->Actors().Lose(t.actors_token);
      preparing = nullptr;
    } else {
      t.actors_token = c->Actors().Begin(t.epoch, t.update, ctx.r3.u32);
    }
  }
  __imp__sub_8224AF78(ctx, base);
#ifdef N3_VULKAN_MISSION_LIVE
  if (mission_prepare) mission::attachments.finish_preparation();
#endif
}

#ifdef N3_VULKAN_MISSION_LIVE
extern "C" void sub_822493C8(PPCContext& ctx, uint8_t* base) {
  const auto parent = ctx.r31.u32;
  if (ctx.lr != 0x8229EE00 || !mission::attachments.preparing_body(parent) ||
      ctx.r3.u32 != ctx.r29.u32 || ctx.r27.u32 >= 12 ||
      ctx.r30.u32 != uint64_t{parent} + 596 + 4 * ctx.r27.u32 ||
      ctx.r4.u32 != uint64_t{ctx.r1.u32} + 96) {
    __imp__sub_822493C8(ctx, base);
    return;
  }

  const int entry_errno = errno;
  const Reader read(base);
  const auto child = mission::attachments.child(read, ctx.r3.u32, ctx.r27.u32, ctx.r1.u32);
  errno = entry_errno;
  __imp__sub_822493C8(ctx, base);
  const int exit_errno = errno;
  mission::attachments.written(read, child, ctx.r11.u32);
  errno = exit_errno;
}
#endif

extern "C" void sub_8224C3C0(PPCContext& ctx, uint8_t* base) {
  if (preparing && preparing == producer && ctx.lr == 0x8224B178) {
    if (auto* c = ActiveControl()) {
      c->Actors().Prepare(preparing->ticket.actors_token, ctx.lr, ctx.r3.u32, ctx.r9.u32,
                          ctx.r29.u32, ctx.r8.u32, ctx.r4.u32, ctx.r31.u32, ctx.r30.u32);
    }
  }
  __imp__sub_8224C3C0(ctx, base);
}

extern "C" void sub_8229E898(PPCContext& ctx, uint8_t* base) {
  const bool root = preparing && preparing == producer && ctx.lr == 0x8224B1C0 &&
                    ctx.r3.u32 == ctx.r31.u32;
  Scope scope(updating_actor, root ? ctx.r3.u32 : 0u);
  __imp__sub_8229E898(ctx, base);
}

extern "C" void sub_8226F630(PPCContext& ctx, uint8_t* base) {
  // At +100 the preceding +56 (LR EE00) still leaves r10 = setter,
  // r4 = stack matrix and r11 = O + 64*W. Type 6 skips that call.
  const auto parent = ctx.r31.u32, object = ctx.r3.u32, index = ctx.r27.u32;
  const auto source = uint64_t(ctx.r11.u32) + 16;
  const bool child = preparing && preparing == producer && updating_actor &&
                     ctx.lr == 0x8229EE18 && parent == updating_actor && index < 12 &&
                     ctx.r30.u32 == uint64_t(parent) + 596 + 4 * index &&
                     object == ctx.r29.u32 && ctx.r9.u32 == 0x820512B0 &&
                     ctx.r10.u32 == 0x822493C8 && ctx.r4.u32 == uint64_t(ctx.r1.u32) + 96 &&
                     source <= UINT32_MAX;
  __imp__sub_8226F630(ctx, base);
  if (child && ctx.r3.u32 == 1) {
    if (auto* c = ActiveControl()) {
      c->Actors().PrepareChild(preparing->ticket.actors_token, parent, object, index,
                               uint32_t(source));
    }
  }
}

extern "C" void sub_82089EE0(PPCContext& ctx, uint8_t* base) {
  const auto lr = ctx.lr;
  const auto list = ctx.r3.u32, camera = ctx.r30.u32, id = ctx.r29.u32, object = ctx.r31.u32;
  __imp__sub_82089EE0(ctx, base);
  if (preparing && preparing == producer && (lr == 0x8224B1F0 || lr == 0x8224B218)) {
    if (auto* c = ActiveControl()) {
      c->Actors().Append(preparing->ticket.actors_token, lr, list, camera, id, object);
    }
  }
}

extern "C" void sub_8224BA50(PPCContext& ctx, uint8_t* base) {
  Scope scope(camera_list_lr, uint32_t(ctx.lr));
  __imp__sub_8224BA50(ctx, base);
}

extern "C" void sub_8224C048(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  const auto token = DrawingToken();
  actors::Pass pass;
  Scope scope(actor_pass, &pass);
  Scope wrapper(actor_wrapper, static_cast<actors::Body*>(nullptr));
  Scope body(actor_body, static_cast<actors::Body*>(nullptr));
  if (c && token) {
    if (scope.previous) c->Actors().Lose(token);
    else pass = c->Actors().OpenPass(token, camera_list_lr, ctx.lr);
  }
#ifdef N3_VULKAN_MISSION_LIVE
  // 8224BA50 preserves the engine in r31.
  if (auto* frame = mesh_frame; frame && ctx.lr == 0x8224BAD0 &&
      ctx.r3.u32 == frame->batch.tag.bank.engine && ctx.r31.u32 == ctx.r3.u32) {
    effect_mesh::List list{*frame, true};
    const bool eligible = effect_mesh::OpenList(Reader(base), list);
    Scope meshes(mesh_list, eligible ? &list : nullptr);
    __imp__sub_8224C048(ctx, base);
    return;
  }
  Scope meshes(mesh_list, static_cast<effect_mesh::List*>(nullptr));
#endif
  __imp__sub_8224C048(ctx, base);
}

extern "C" void sub_822AD078(PPCContext& ctx, uint8_t* base) {
  const auto token = DrawingToken();
  actors::Pass pass;
  Scope scope(actor_pass, &pass);
  Scope wrapper(actor_wrapper, static_cast<actors::Body*>(nullptr));
  Scope body(actor_body, static_cast<actors::Body*>(nullptr));
  if (auto* c = ActiveControl(); c && token) {
    if (scope.previous) c->Actors().Lose(token);
    else if (ctx.r3.u32 && ctx.r3.u32 <= UINT32_MAX - 92)
      pass = c->Actors().OpenShadow(token, ctx.lr, ctx.r31.u32, ctx.r3.u32 + 92);
  }
  __imp__sub_822AD078(ctx, base);
}

extern "C" void sub_821460E0(PPCContext& ctx, uint8_t* base) {
  const bool filter = actor_pass && ctx.lr == 0x822AD214;
  const auto list = ctx.r29.u32, ordinal = ctx.r30.u32, filtered = ctx.r3.u32;
  const bool valid = filtered == ctx.r25.u32 && ctx.r28.u32 == uint64_t(ordinal) * 4 &&
                     ctx.r4.u32 == uint64_t(ctx.r1.u32) + 80;
  __imp__sub_821460E0(ctx, base);
  if (filter) {
    if (auto* c = ActiveControl())
      c->Actors().FilterShadow(*actor_pass, list, ordinal, valid ? filtered : 0);
  }
}

extern "C" void sub_82249478(PPCContext& ctx, uint8_t* base) {
  if (actor_pass && ctx.lr == 0x8224C104) {
    if (auto* c = ActiveControl()) {
      c->Actors().Dispatch(*actor_pass, ctx.lr, ctx.r29.u32, ctx.r27.u32, ctx.r30.u32,
                           ctx.r5.u32, ctx.r3.u32, ctx.r31.u32);
    }
  } else if (actor_wrapper && (ctx.lr == 0x8229F0F4 || ctx.lr == 0x8229F270)) {
    const bool shadow = ctx.lr == 0x8229F270;
    const auto parent = shadow ? ctx.r29.u32 : ctx.r30.u32;
    const auto cell = shadow ? ctx.r30.u32 : ctx.r29.u32;
    const auto vtable = shadow ? ctx.r8.u32 : ctx.r9.u32;
    const bool valid = ctx.r3.u32 == ctx.r31.u32 && vtable == 0x820512B0 &&
                       cell == uint64_t(parent) + 548 + 4ull * ctx.r27.u32 && !ctx.r5.u32;
    if (auto* c = ActiveControl()) {
      c->Actors().Visible(*actor_wrapper, ctx.lr, parent, ctx.r3.u32, ctx.r27.u32,
                          ctx.r11.u32, valid ? ctx.r10.u32 : 0, shadow ? ctx.r9.u32 : 0);
    }
  }
  __imp__sub_82249478(ctx, base);
}

extern "C" void sub_8229F040(PPCContext& ctx, uint8_t* base) {
  actors::Body current;
  Scope scope(actor_wrapper, &current);
  Scope body(actor_body, static_cast<actors::Body*>(nullptr));
  if (auto* c = ActiveControl(); c && actor_pass && ctx.lr == 0x8224C11C) {
    current = c->Actors().Consume(*actor_pass, actors::Route::Actor, ctx.lr,
                                  ctx.r27.u32, ctx.r30.u32, ctx.r3.u32);
  }
  __imp__sub_8229F040(ctx, base);
}

extern "C" void sub_8229F1B0(PPCContext& ctx, uint8_t* base) {
  actors::Body current;
  Scope scope(actor_wrapper, &current);
  Scope body(actor_body, static_cast<actors::Body*>(nullptr));
  if (auto* c = ActiveControl(); c && actor_pass && ctx.lr == 0x822AD3EC &&
      ctx.r3.u32 == ctx.r30.u32 && ctx.r27.u32 == 4ull * ctx.r29.u32) {
    current = c->Actors().ShadowActor(*actor_pass, ctx.r25.u32, ctx.r29.u32, ctx.r26.u32,
                                      ctx.r3.u32);
  }
  __imp__sub_8229F1B0(ctx, base);
}

extern "C" void sub_8226E330(PPCContext& ctx, uint8_t* base) {
  actors::Body current;
  Scope scope(actor_body, &current);
  if (auto* c = ActiveControl(); c && actor_pass) {
    if (actor_wrapper && ctx.lr == 0x8229F090) {
      current = c->Actors().ActorBody(*actor_wrapper, ctx.lr, ctx.r3.u32);
    } else if (actor_wrapper && ctx.lr == 0x8229F140) {
      current = c->Actors().ChildBody(*actor_wrapper, ctx.lr, ctx.r30.u32,
                                     ctx.r3.u32 == ctx.r31.u32 ? ctx.r3.u32 : 0, ctx.r27.u32);
    } else if (ctx.lr == 0x8224C11C) {
      current = c->Actors().Consume(*actor_pass, actors::Route::Rigid, ctx.lr,
                                    ctx.r27.u32, ctx.r30.u32, ctx.r3.u32);
    }
  }
#ifdef N3_VULKAN_MISSION_LIVE
  // From the list, or from the object that owns this one (0x8226E7D8).
  if (auto* list = mesh_list; mesh_frame && list && list->opaque && &list->frame == mesh_frame &&
      (ctx.lr == 0x8224C11C || ctx.lr == 0x8226E7D8)) {
    effect_mesh::Graphic graphic{*list, ctx.r3.u32};
    const bool eligible = effect_mesh::InList(Reader(base), graphic, 0, ctx.r4.u32);
    Scope meshes(mesh_graphic, eligible ? &graphic : nullptr);
    __imp__sub_8226E330(ctx, base);
    effect_mesh::ClosePart(graphic);
    return;
  }
  Scope meshes(mesh_graphic, static_cast<effect_mesh::Graphic*>(nullptr));
#endif
  __imp__sub_8226E330(ctx, base);
}

extern "C" void sub_8226EC70(PPCContext& ctx, uint8_t* base) {
  actors::Body current;
  Scope scope(actor_body, &current);
  if (auto* c = ActiveControl(); c && actor_pass && actor_wrapper) {
    if (ctx.lr == 0x8229F200) {
      current = c->Actors().ActorBody(*actor_wrapper, ctx.lr, ctx.r3.u32);
    } else if (ctx.lr == 0x8229F288) {
      current = c->Actors().ChildBody(*actor_wrapper, ctx.lr, ctx.r29.u32,
                                     ctx.r3.u32 == ctx.r31.u32 ? ctx.r3.u32 : 0, ctx.r27.u32);
    }
  }
  __imp__sub_8226EC70(ctx, base);
}

extern "C" void sub_8224CB18(PPCContext& ctx, uint8_t* base) {
  if (actor_body && ctx.lr == 0x8226E3DC) {
    if (auto* c = ActiveControl()) {
      c->Actors().Select(*actor_body, ctx.lr, ctx.r31.u32, ctx.r9.u32, ctx.r26.u32);
    }
  }
  __imp__sub_8224CB18(ctx, base);
}

namespace {

namespace frame = rex::gpu::frame;
using Site = frame::Site;
using Gpu = frame::Event;

uint32_t Thread() {
  const auto id = rex::kernel::ThreadState::GetBoundThreadID();
  return id == UINT32_MAX ? 0 : id;
}

Tag Source(Control& control) {
  auto tag = Current(control);
  return tag.epoch ? tag : Tag{control.Epoch()};
}

bool Same(Tag a, Tag b) {
  return a.epoch == b.epoch && a.update == b.update && a.draw == b.draw;
}

void Fault(Control& c, Tag tag, uint64_t cause, uint64_t id, uint64_t detail) {
  c.Gpu(Gpu::Gap, tag, {cause, id, detail, 1});
}

struct Range {
  uint32_t base, words;

  bool Valid() const {
    return !(base & 3) && words && words <= 0xfffff &&
           uint64_t(base) + 4ull * words <= 0x20000000;
  }
  bool Contains(uint32_t address, uint32_t length) const {
    return Valid() && address >= base && uint64_t(address) + length <= base + 4ull * words;
  }
  bool Overlaps(Range other) const {
    return base < other.base + 4ull * other.words && other.base < base + 4ull * words;
  }
  bool operator==(const Range&) const = default;
};

struct Reservation {
  Tag tag;
  uint32_t device = 0, thread = 0;
  frame::Marker marker;
};
struct Replay;

// The cells themselves live until RemoveGpu. A pin keeps the contents of
// one cell alive. Only the producer reinitializes an unpinned cell.
class ReplayPin {
 public:
  ReplayPin() = default;
  static ReplayPin Adopt(Replay* p) {
    ReplayPin pin;
    pin.ptr = p;
    return pin;
  }
  explicit ReplayPin(Replay* p);
  ReplayPin(const ReplayPin& other) : ReplayPin(other.ptr) {}
  ReplayPin(ReplayPin&& other) noexcept : ptr(std::exchange(other.ptr, nullptr)) {}
  ReplayPin& operator=(ReplayPin other) noexcept {
    std::swap(ptr, other.ptr);
    return *this;
  }
  ~ReplayPin();
  Replay* get() const { return ptr; }
  Replay& operator*() const { return *ptr; }
  Replay* operator->() const { return ptr; }
  explicit operator bool() const { return ptr != nullptr; }

 private:
  Replay* ptr = nullptr;
};

struct Transfer {
  Tag tag;
  uint32_t device, thread;
  Range range;
  frame::Marker markers[4]{};
  bool published = false;
  uint32_t descriptor = 0;
  ReplayPin launch{};
};

// Only the producer sees the list under construction.
constexpr size_t kSegments = 32;
struct TileList {
  Tag tag;
  uint64_t ring = 0;
  uint32_t device = 0, thread = 0, fence = 0, head = 0, count = 0;
  uint32_t starts[kSegments]{};
};
struct Replay {
  uint64_t ring;
  uint32_t root, side, tiled;
  Range kick;
  std::atomic<size_t> users{};
  uint64_t key = 0, chain = 0, revision = 0;
  Transfer entries[kSegments];
  // One producer publishes each entry before linking its guest node.
  // Only the unique claimant of an appended node can move its launch.
  std::atomic<uint32_t> count{}, next{};
  std::atomic<bool> ready{}, invalid{};
};
ReplayPin::ReplayPin(Replay* p) : ptr(p) {
  if (ptr) ++ptr->users;
}
ReplayPin::~ReplayPin() {
  if (ptr) --ptr->users;
}

// Each nonzero key owns a pin. Readers may touch only the permanent users
// counter until they have rechecked the full key, including the generation.
struct ReplayRoot {
  std::atomic<uint64_t> key{};
  ReplayPin Load() const;
  ReplayPin Exchange(Replay* next);
  bool Replace(Replay* expected, Replay* next);
};

struct Publication {
  uint8_t* memory;
  Tag tag;
  uint64_t id;
  uint32_t device, thread, ring, mask, start, count;
  Range pairs[256];
  bool sent, matched;
  uint64_t generation;
  bool synchronous = false;
  Replay* replay = nullptr;
  const Transfer* entry = nullptr;
  ReplayPin launch{};
};
struct Swap {
  Tag tag;
  uint64_t id;
  uint32_t device, thread;
  bool reserved = false;
};
struct QueryToken {
  Tag tag;
  uint64_t id = 0;
  uint32_t device = 0, thread = 0, object = 0, sample = 0;
  bool closed = false;
};
thread_local Swap* swapping;
thread_local QueryToken sun;
thread_local Reservation pending[4];
thread_local Transfer* transfer;
thread_local Publication* publication;
thread_local TileList tiles;
thread_local Replay* playing;

// The absolute dword offset, not (address, length), distinguishes two
// consecutive laps and repeated tile playback. No ring memory on the CP side.
struct Slot {
  enum class State : uint8_t { Free, Owned, Retiring };
  std::atomic<State> state{State::Free};
  uint64_t generation = 0, position = 0;
  Range range{};
  frame::Binding binding;
  ReplayPin launch, replay;

  void Clear() {
    generation = 0;
    launch = {};
    replay = {};
  }

  bool Acquire() {
    auto expected = State::Free;
    return state.compare_exchange_strong(expected, State::Owned, std::memory_order_acquire);
  }

  // A concurrent publisher/consumer must drop its own pins on exit.
  // Configure never waits for a slot or writes through another owner.
  void Retire() {
    if (state.exchange(State::Retiring, std::memory_order_acq_rel) != State::Free) return;
    Clear();
    state.store(State::Free, std::memory_order_release);
  }

  struct Guard {
    Slot& slot;
    ~Guard() {
      auto expected = State::Owned;
      if (!slot.state.compare_exchange_strong(expected, State::Free, std::memory_order_acq_rel)) {
        slot.Clear();
        slot.state.store(State::Free, std::memory_order_release);
      }
    }
  };
};
struct Ring {
  uint64_t generation;
  uint32_t base, mask;
  uint64_t cursor;
  std::atomic_flag writing{};
  std::atomic<bool> invalid{};
};
struct Tracker {
  explicit Tracker(Control& c) : control(c) {}
  Control& control;
  std::atomic<size_t> allocated{};
  std::array<Ring, 32> rings{};
  std::atomic<Ring*> live{};
  std::array<Slot, 8192> slots{};
  // Independent predecessor pins keep live markers searchable without
  // retaining the entire path from an old IB to the newest queue tail.
  static constexpr size_t kLists = 1024;
  std::array<ReplayRoot, kLists> predecessors{};
  std::array<Replay, kLists> lists{};
  std::atomic<size_t> used{};  // High-water mark, only bounds the search.

  // D may append the next launch before the helper has submitted the
  // current one. Only CP acknowledgment moves the consumer to a new list.
  ReplayRoot queued, active;
  // Dropping a chain also invalidates direct launches still in the ring.
  std::atomic<uint64_t> revision{1};
  // A reservation may still be in an IB after the primary is acknowledged.
  // High 32 bits = unique reservation number, low 32 = address and swap bit.
  std::atomic<uint64_t> next_marker{1};
  std::array<std::atomic<uint64_t>, 64> live_markers{};

  ~Tracker() {
    // Release internal pins while all the counters still exist.
    for (auto& slot : slots) slot.Clear();
    for (auto& list : lists) {
      for (auto& item : list.entries) item.launch = {};
    }
  }
};
std::unique_ptr<Tracker> tracker;

Replay* Cell(uint64_t key) {
  return key ? &tracker->lists[key % tracker->lists.size()] : nullptr;
}

ReplayPin ReplayRoot::Load() const {
  const auto first = key.load();
  if (!first) return {};
  ReplayPin pin(Cell(first));
  if (key.load() != first) return {};
  return pin;
}

ReplayPin ReplayRoot::Exchange(Replay* next) {
  if (next) ++next->users;
  return ReplayPin::Adopt(Cell(key.exchange(next ? next->key : 0)));
}

bool ReplayRoot::Replace(Replay* expected, Replay* next) {
  auto old = expected->key;
  if (next) ++next->users;
  if (key.compare_exchange_strong(old, next ? next->key : 0)) {
    --expected->users;
    return true;
  }
  if (next) --next->users;
  return false;
}

bool ConsumeMarker(frame::Marker marker) {
  if (!marker.version) return false;
  auto& slots = tracker->live_markers;
  auto& slot = slots[(marker.version >> 32) % slots.size()];
  return slot.compare_exchange_strong(marker.version, 0);
}

void Cancel(Replay* list) {
  if (!list) return;
  list->invalid = true;
  // A binding may already have left the ring. Withdraw its exact capability
  // as well. Never clear a newer version in a reused marker slot.
  const auto count = list->count.load();
  for (auto i = list->tiled; i < count; ++i) {
    for (const auto& m : list->entries[i].markers) {
      if (m.version) ConsumeMarker(m);
    }
  }
}

void Invalidate(const Range* range, const Transfer* keep = nullptr) {
  for (auto& slot : tracker->live_markers) {
    auto version = slot.load();
    if (!version) continue;
    const uint32_t address = uint32_t(version) & ~3u;
    const uint32_t length = (version & 1) ? 20 : 8;
    if (range && (address + length <= range->base ||
                  address >= range->base + 4ull * range->words)) continue;
    if (keep && std::ranges::any_of(keep->markers,
        [version](const auto& m) { return m.version == version; })) continue;
    slot.compare_exchange_strong(version, 0);
  }
}

void Reserve(Control& c, Tag tag, uint32_t device, frame::Marker marker) {
  // Swap reservations invalidate even on rejection, at the allocation site.
  if (marker.site != Site::Swap) {
    const Range span{marker.address, 2};
    Invalidate(&span);
  }
  Reservation* empty = nullptr;
  for (auto& p : pending) {
    if (p.marker.id && (p.marker.address == marker.address || !Same(p.tag, tag))) {
      Fault(c, p.tag, p.marker.site == Site::Swap ? 3 : 5, p.marker.id, 1);
      ConsumeMarker(p.marker);
      p = {};
    }
    if (!p.marker.id) empty = &p;
  }
  auto& t = *tracker;
  const auto ticket = t.next_marker.fetch_add(1);
  if (!empty || ticket > UINT32_MAX) {
    Fault(c, tag, 11, marker.id, 1);
    return;
  }
  marker.version = (ticket << 32) | marker.address | uint64_t(marker.site == Site::Swap);
  auto& slot = t.live_markers[ticket % t.live_markers.size()];
  if (slot.exchange(marker.version)) Fault(c, tag, 11, marker.id, 3);
  *empty = {tag, device, Thread(), marker};
}

void EndReservations(Control& control) {
  // An unsubmitted site cannot survive into another drawing scope, even
  // before arming when there is no CSV draw ID. Published copies are on CP.
  for (auto& item : pending) {
    if (!item.marker.id) continue;
    ConsumeMarker(item.marker);
    Fault(control, item.tag, item.marker.site == Site::Swap ? 3 : 5, item.marker.id, 17);
    item = {};
  }
  if (sun.id) {
    Fault(control, sun.tag, 5, sun.id, 18);
    sun = {};
  }
}

struct Release {
  std::atomic_flag& flag;
  ~Release() { flag.clear(std::memory_order_release); }
};

constexpr uint32_t kAlias = 0xC0000000;
constexpr uint32_t kFirst = 4 + 488 + 4;  // block link, worker header, 0x86

bool IsWord(const Reader& read, uint64_t va, uint32_t expected) {
  uint32_t actual;
  return read.Word(va, actual) && actual == expected;
}

// 9098 may flush an empty segment. Remember the initial buffer, not the
// device's live command cursor. Only the sealed 0x81 records decide lengths.
void ObserveTile(Control& c, const PPCContext& ctx, const Reader& read) {
  const uint64_t d = ctx.r3.u32;
  uint32_t fence, head, start;
  if (!d || !read.Word(d + 13536, fence) || !fence) {
    tiles = {};
    return;
  }
  auto* ring = tracker->live.load();
  const auto tag = Source(c);
  const auto thread = Thread();
  if (ctx.lr != 0x823A9258 || !ring || !thread || !tag.draw || tag.epoch != c.Epoch() ||
      !read.Word(d + 13572, head) || !head || !read.Word(d + 14028, start) || !start) {
    tiles = {};
    return;
  }
  if (!tiles.head) tiles = {tag, ring->generation, uint32_t(d), thread, fence, head};
  if (tiles.device != d || tiles.head != head || tiles.fence != fence ||
      tiles.thread != thread || !Same(tiles.tag, tag) || tiles.ring != ring->generation ||
      tiles.count >= kSegments) {
    tiles.count = kSegments + 1;
    return;
  }
  const auto physical = read.Physical(start);
  if (!tiles.count || tiles.starts[tiles.count - 1] != physical) {
    tiles.starts[tiles.count++] = physical;
  }
}

bool HasMarkers(const Replay& list) {
  const auto n = list.count.load();
  const auto& slots = tracker->live_markers;
  for (auto i = list.tiled; i < n; ++i) {
    for (const auto& m : list.entries[i].markers) {
      if (m.version && slots[(m.version >> 32) % slots.size()].load() == m.version) return true;
    }
  }
  return false;
}

bool Busy(const Replay& list) {
  const auto n = list.count.load();
  return list.next.load() != list.tiled + n || tracker->active.key.load() == list.key ||
         HasMarkers(list);
}

ReplayPin AllocateReplay() {
  auto& t = *tracker;
  const auto used = t.used.load();
  for (size_t i = 0; i < used; ++i) {
    auto& edge = t.predecessors[i];
    auto old = edge.Load();
    // Only the registry and this local pin may remain. The CP can still
    // be reading a marker after both the primary and the helper retired.
    if (!old || old->users.load() != 2 || HasMarkers(*old)) continue;
    const auto n = old->count.load();
    if (!old->invalid && old->next.load() != old->tiled + n) {
      // A detached queue may never finish. Keep unclaimed predecessors
      // while the same chain is queued, including a concurrent promotion.
      auto tail = t.queued.Load();
      if (tail ? tail->chain == old->chain : t.queued.key.load() != 0) continue;
    }
    if (edge.Replace(old.get(), nullptr)) {
      // No outstanding claim can reach an abandoned forward link now.
      for (uint32_t j = old->tiled; j < n; ++j) old->entries[j].launch = {};
    }
  }

  for (size_t i = 0; i < t.lists.size(); ++i) {
    if (i >= used) {
      // The prefix grows in order. A failed CAS means another allocator
      // has already exposed this index to the predecessor scan.
      size_t limit = i;
      t.used.compare_exchange_strong(limit, i + 1);
    }
    auto& r = t.lists[i];
    size_t empty = 0;
    if (r.users.load() || !r.users.compare_exchange_strong(empty, 1)) continue;
    auto pin = ReplayPin::Adopt(&r);
    if (r.key > UINT64_MAX - t.lists.size()) continue;
    // Never reset users. A reader with a stale key may be pinning the
    // counter, but cannot pass the second key check for this generation.
    r.key = (r.key ? r.key : i) + t.lists.size();
    r.chain = r.key;
    r.revision = t.revision.load();
    r.count = r.next = 0;
    r.ready = r.invalid = false;
    return pin;
  }
  return {};
}

// 8178 has closed the block. The 23-word interrupt IB still belongs to D.
// Accept just the single-block, two-tile program 86 (81 ... 81) 87.
ReplayPin Seal(const TileList& list, const Transfer& kick, const PPCContext& ctx,
               const Reader& read) {
  const uint64_t d = kick.device, ib = ctx.r30.u32, head = list.head;
  const Range block{read.Physical(head), 4224 / 4};
  const uint32_t root = kAlias + block.base;
  uint32_t end, side, side_block;
  if (!head || !list.count || list.count > kSegments || !Same(list.tag, kick.tag) ||
      list.thread != kick.thread || list.device != d || ctx.r7.u32 != 2 ||
      !IsWord(read, d + 13536, 0) || !IsWord(read, d + 13544, list.fence) ||
      !IsWord(read, d + 13572, list.head) || !block.Valid() || !block.base ||
      !kick.range.Valid() || kick.range != Range{read.Physical(ib), 23} ||
      block.Overlaps(kick.range) || !IsWord(read, ib, 0x1057C) ||
      !IsWord(read, ib + 4, 0x823B0518) || !IsWord(read, ib + 8, root) ||
      !read.Word(head, end) || !read.Word(head + 4, side) || !IsWord(read, head + 8, 2) ||
      !read.Word(d + 13552, side_block) || !side_block || side <= kAlias ||
      side - kAlias != read.Physical(side_block) || side >= kAlias + 0x20000000 ||
      !IsWord(read, head + kFirst - 4, 0x86000000) ||
      end <= root + kFirst + 4 || end > root + kFirst + 4 + 8 * list.count ||
      (end - root - kFirst - 4) % 8 || read.Physical(head + (end - root)) != end - kAlias ||
      !IsWord(read, head + (end - root) - 4, 0x87000000) ||
      !IsWord(read, head + (end - root), kAlias)) return {};

  auto pin = AllocateReplay();
  if (!pin) {
    Fault(tracker->control, list.tag, 11, list.tag.draw, 21);
    return {};
  }
  auto& r = *pin;
  r.ring = list.ring;
  r.root = root;
  r.side = side;
  r.kick = kick.range;
  r.tiled = (end - root - kFirst - 4) / 8;
  for (uint32_t i = 0; i < r.tiled; ++i) {
    const uint32_t offset = kFirst + i * 8;
    uint32_t command, address;
    if (!read.Word(head + offset, command) || command >> 24 != 0x81 ||
        !read.Word(head + offset + 4, address) || address != list.starts[i]) return {};
    const Range span{address, command & 0xFFFFFF};
    if (!span.Valid() || span.Overlaps(block) || span.Overlaps(kick.range)) return {};
    for (uint32_t j = 0; j < i; ++j) {
      if (span.Overlaps(r.entries[j].range)) return {};
    }
    // Never duplicate a swap or query reservation in a repeated segment.
    r.entries[i] = {list.tag, list.device, list.thread, span};
    r.entries[i].descriptor = root + offset;
  }
  r.count.store(r.tiled);
  return pin;
}

bool Collides(const Replay& list, Range span) {
  if (span.Overlaps({list.root - kAlias, 4224 / 4}) || span.Overlaps(list.kick)) return true;
  const auto n = list.count.load();
  for (uint32_t i = 0; i < n; ++i) {
    const auto& prior = list.entries[i];
    if (span.Overlaps(prior.range) ||
        (i >= list.tiled && span.Overlaps({prior.descriptor - kAlias - 4, 4}))) return true;
  }
  return false;
}

template <class Visit>
void VisitChain(Replay& tail, Visit visit) {
  visit(&tail);
  const auto used = tracker->used.load();
  for (size_t i = 0; i < used; ++i) {
    auto prior = tracker->predecessors[i].Load();
    if (prior && prior.get() != &tail && prior->chain == tail.chain) visit(prior.get());
  }
}

// 81B8 has constructed the complete node, but has not yet stored its address
// in the preceding link (823A8238). r28 is that link, already translated.
bool Append(Replay& r, const Transfer& item, const PPCContext& ctx, const Reader& read) {
  const uint32_t n = r.count.load();
  if (r.invalid || r.revision != tracker->revision.load() || !n ||
      n >= kSegments || !item.descriptor) return false;
  const auto& first = r.entries[0];
  const uint64_t va = item.descriptor;
  const Range node{read.Physical(va), 4};
  const uint32_t alias = kAlias + node.base;
  const uint32_t tail = r.entries[n - 1].descriptor + (n == r.tiled ? 12 : 8);
  // Check every outstanding predecessor, not just the tail. The collision
  // can be in the node itself while its reservation is in another buffer.
  bool collision = false;
  VisitChain(r, [&](Replay* list) {
    if (list != &r && !Busy(*list)) return;
    bool overlap = Collides(*list, node) || Collides(*list, item.range);
    if (const auto* child = item.launch.get()) {
      overlap |= Collides(*list, {child->root - kAlias, 4224 / 4});
      for (uint32_t i = 0; i < child->tiled; ++i) overlap |= Collides(*list, child->entries[i].range);
    }
    if (overlap) {
      Cancel(list);
      collision = true;
    }
  });
  if (node.Valid()) Invalidate(&node);
  if (item.range.Valid()) Invalidate(&item.range, &item);
  // The tail of the previous list moves from D+13572 to D+13592
  // (823B063C). The actual previous link in r28 proves which list it is.
  if (collision || !node.Valid() || !item.range.Valid() ||
      item.device != first.device || item.thread != first.thread || item.thread != Thread() ||
      !item.tag.draw || !item.tag.update || item.tag.epoch != first.tag.epoch ||
      item.tag.epoch != tracker->control.Epoch() ||
      (item.launch && (item.launch->ring != r.ring || item.launch->invalid ||
                       item.launch->kick != item.range || item.launch.get() == &r ||
                       item.launch->chain != item.launch->key || Collides(*item.launch, node))) ||
      ctx.r31.u32 != va || ctx.r28.u32 != tail || ctx.r30.u32 != alias ||
      ctx.r3.u32 != alias || ctx.r4.u32 != alias + 16 ||
      read.Physical(va + 15) != node.base + 15 ||
      !IsWord(read, va, alias + 16) || !IsWord(read, va + 4, 0x81000000 | item.range.words) ||
      !IsWord(read, va + 8, item.range.base) || !IsWord(read, va + 12, kAlias) ||
      node.Overlaps(item.range)) return false;
  if (item.launch) item.launch->chain = r.chain;
  r.entries[n] = item;
  r.entries[n].descriptor = alias + 4;
  r.count.store(n + 1);
  if (item.launch || item.markers[0].version) {
    // The tail itself can carry a marker when a direct submit detaches
    // the chain. Register before any failure can orphan a forward link.
    tracker->predecessors[r.key % tracker->lists.size()].Exchange(&r);
  }
  if (r.invalid) return false;
  if (item.launch && !tracker->queued.Replace(&r, item.launch.get())) return false;
  return true;
}

// The worker holds its own dispatch state throughout AFFB8. Its private
// header copy survives the change of block and the restart for tile 1.
bool EnterReplay(Replay& r, const PPCContext& ctx, const Reader& read) {
  const uint64_t state = ctx.r4.u32;
  const uint32_t next = r.next.load();
  if (!r.ready || r.invalid || r.revision != tracker->revision.load() || ctx.lr != 0x823B0414 ||
      state != uint64_t(r.entries[0].device) + 10436 || state != ctx.r31.u32 ||
      !IsWord(read, state + 112, r.side) || !IsWord(read, state + 116, 2)) return false;
  if (!next || next == r.tiled) return ctx.r3.u32 == r.root + kFirst - 4;
  const uint32_t i = next - r.tiled;
  return next >= 2 * r.tiled && i < r.count.load() && ctx.r3.u32 == r.entries[i].descriptor;
}

const Transfer* Claim(Replay& r, const PPCContext& ctx, const Reader& read, ReplayPin& launch) {
  auto* ring = tracker->live.load();
  uint32_t next = r.next.load();
  const uint32_t i = next < r.tiled ? next : next - r.tiled;
  const uint32_t tile = next >= r.tiled && next < 2 * r.tiled;
  if (!ring || ring->generation != r.ring || r.invalid || r.revision != tracker->revision.load() ||
      tracker->active.key.load() != r.key ||
      i >= r.count.load() || transfer || publishing || !Thread()) return nullptr;
  auto& item = r.entries[i];
  const uint64_t state = uint64_t(item.device) + 10436;
  if (ctx.r31.u32 != state || ctx.r28.u32 != item.device || ctx.r3.u32 != item.device ||
      ctx.r30.u32 != item.descriptor || ctx.r10.u32 != (0x81000000 | item.range.words) ||
      ctx.r5.u32 != 1 || ctx.r4.u32 != uint64_t(ctx.r1.u32) + 80 ||
      !IsWord(read, state + 44, tile) || !IsWord(read, ctx.r4.u32, item.range.words) ||
      !IsWord(read, uint64_t(ctx.r4.u32) + 4, item.range.base) ||
      item.tag.epoch != tracker->control.Epoch() ||
      !r.next.compare_exchange_strong(next, next + 1)) return nullptr;
  // Only a single-use node can own a launch. Repeated tile entries stay
  // read-only even if both occurrences are being submitted at once.
  if (i >= r.tiled) launch = std::move(item.launch);
  return &item;
}

void DropReplay() {
  auto& t = *tracker;
  ++t.revision;
  auto queued = t.queued.Exchange(nullptr);
  auto active = t.active.Exchange(nullptr);
  if (queued) VisitChain(*queued, Cancel);
  if (active && (!queued || active->chain != queued->chain)) VisitChain(*active, Cancel);
  else Cancel(active.get());
}

void Configure(uint64_t cp, uint64_t generation, uint32_t base, uint32_t mask) {
  auto& t = *tracker;
  auto& c = t.control;
  // Superseded primaries will never reach TakeRing. Retire their pins
  // under the same slot ownership as publication and acknowledgement.
  if (t.live.exchange(nullptr)) {
    for (auto& slot : t.slots) slot.Retire();
  }
  DropReplay();
  Invalidate(nullptr);
  const auto index = t.allocated.fetch_add(1);
  if (index >= t.rings.size() || !cp || !generation || !mask || (mask & (mask + 1)) ||
      (base & 3) || uint64_t(base) + 4ull * (uint64_t(mask) + 1) > 0x20000000) {
    t.live.store(nullptr);
    Fault(c, {c.Epoch()}, 1, generation, 1);
    return;
  }
  auto& r = t.rings[index];
  r.generation = generation;
  r.base = base;
  r.mask = mask;
  c.Gpu(Gpu::Ring, {c.Epoch()}, {generation, cp, base, mask});
  t.live.store(&r);
}

bool Validate(Publication& p, const Ring& r, uint32_t end, uint32_t advanced) {
  if (p.sent || p.generation != r.generation || !p.id || p.id != PublishingId() ||
      !p.thread || p.thread != Thread() || r.mask != p.mask || !p.count ||
      p.count * 3 > advanced ||
      ((p.start + 3 * p.count) & r.mask) != end) return false;
  const Reader read(p.memory);
  uint32_t base, mask, position;
  const uint64_t d = p.device;
  if (!read.Word(d + 13996, base) || !read.Word(d + 14000, mask) ||
      !read.Word(d + 10444, position) || base != p.ring || mask != p.mask || position != end ||
      read.Physical(base) != r.base) return false;
  for (uint32_t i = 0; i < p.count; ++i) {
    const auto& pair = p.pairs[i];
    if (!pair.Valid()) return false;
    uint32_t index = p.start + i * 3;
    for (uint32_t expected : {0xC0013F00u, pair.base, pair.words}) {
      uint64_t offset = 4ull * (index++ & mask);
      uint32_t actual;
      if (read.Physical(base + offset) != r.base + offset ||
          !read.Word(base + offset, actual) || actual != expected) return false;
    }
  }
  return true;
}

void PublishRing(uint64_t generation, uint32_t end) {
  auto& t = *tracker;
  auto& c = t.control;
  auto* ring = t.live.load();
  auto* p = publication;
  const auto tag = p ? p->tag : Source(c);
  if (!ring || ring->generation != generation || ring->invalid || end > ring->mask ||
      ring->writing.test_and_set(std::memory_order_acquire)) {
    DropReplay();
    Invalidate(nullptr);
    if (ring) ring->invalid = true;
    c.Gpu(Gpu::Mmio, tag, {0, generation, 0, end});
    Fault(c, tag, 1, generation, 2);
    return;
  }
  Release leave{ring->writing};
  const uint32_t prior = uint32_t(ring->cursor) & ring->mask;
  const uint32_t advanced = (end - prior) & ring->mask;
  ring->cursor += advanced;  // Also count primary words inserted without ringing the doorbell.
  if (!p || !Validate(*p, *ring, end, advanced)) {
    DropReplay();
    if (p || c.Window(NowNs()) || c.Early()) Invalidate(nullptr);
    c.Gpu(Gpu::Mmio, tag, {0, generation, prior, end});
    Fault(c, tag, 1, p ? p->id : 0, 3);
    if (p) p->sent = true;
    return;
  }
  p->sent = p->matched = true;
  c.Gpu(Gpu::Mmio, tag, {p->id, generation, p->start, end});
  const bool direct = p->synchronous && transfer && !transfer->published &&
      transfer->device == p->device &&
      transfer->thread == p->thread && Same(transfer->tag, p->tag) &&
      p->count == 1 && transfer->range == p->pairs[0];
  const bool deferred = p->entry && p->replay && !p->replay->invalid &&
      p->replay->revision == t.revision.load() &&
      p->replay->key == t.active.key.load() && p->replay->ring == generation &&
      p->entry->device == p->device && Same(p->entry->tag, tag) && tag.epoch == c.Epoch() &&
      p->count == 1 && p->pairs[0] == p->entry->range;
  const auto* source = direct ? transfer : deferred ? p->entry : nullptr;
  if (direct) {
    transfer->published = true;
    // 8A40 only takes this branch with no outstanding worker list.
    if (auto old = t.queued.Exchange(nullptr)) {
      if (old->next.load() != old->tiled + old->count.load()) Cancel(old.get());
    }
  } else if (!deferred) {
    DropReplay();
    Fault(c, tag, 3, p->id, 2);
  }
  for (uint32_t i = 0; i < p->count; ++i) {
    Invalidate(&p->pairs[i], source);
    const uint64_t position = ring->cursor - 3ull * (p->count - i);
    auto& slot = t.slots[position % t.slots.size()];
    if (!slot.Acquire()) {
      Cancel(p->replay);
      Fault(c, tag, 11, p->id, 2);
      continue;
    }
    Slot::Guard release{slot};
    if (t.live.load() != ring) continue;
    if (slot.generation == generation) {
      // Never overwrite a still live version with a different lap.
      Cancel(p->replay);
      Cancel(slot.replay.get());
      Cancel(slot.launch.get());
      slot.Clear();
      Fault(c, tag, 2, slot.binding.publication, 1);
      continue;
    }
    slot.generation = generation;
    slot.position = position;
    slot.range = p->pairs[i];
    slot.replay = ReplayPin(deferred ? p->replay : nullptr);
    auto* launch = direct ? transfer->launch.get() : deferred ? p->launch.get() : nullptr;
    slot.launch = ReplayPin(launch && launch->ring == generation ? launch : nullptr);
    if (direct && slot.launch) t.queued.Exchange(slot.launch.get());
    const frame::Origin origin = source ? frame::Origin{tag.epoch, tag.update, tag.draw}
                                        : frame::Origin{tag.epoch};
    slot.binding = {origin, p->id, i};
    if (source) std::copy_n(source->markers, 4, slot.binding.markers);
  }
}

bool TakeRing(uint64_t generation, uint64_t position, uint32_t address, uint32_t words,
              frame::Binding& binding) {
  auto& t = *tracker;
  auto& slot = t.slots[position % t.slots.size()];
  auto* r = t.live.load();
  if (!r || r->generation != generation || r->invalid || !slot.Acquire()) return false;
  Slot::Guard release{slot};
  if (t.live.load() != r || slot.generation != generation || slot.position != position) return false;
  slot.generation = 0;
  auto launch = std::move(slot.launch);
  auto replay = std::move(slot.replay);
  if (slot.range != Range{address, words}) {
    Cancel(launch.get());
    Cancel(replay.get());
    return false;
  }
  binding = slot.binding;
  if (replay && (replay->invalid || replay->ring != generation ||
                 replay->revision != t.revision.load() ||
                 binding.origin.epoch != t.control.Epoch())) {
    Cancel(launch.get());
    for (const auto& m : binding.markers) ConsumeMarker(m);
    binding = {{binding.origin.epoch}, binding.publication, binding.ordinal};
    Fault(t.control, {binding.origin.epoch}, 3, binding.publication, 22);
  } else if (launch) {
    if (launch->invalid || launch->revision != t.revision.load() ||
        binding.origin.epoch != t.control.Epoch() ||
        (replay && t.active.key.load() != replay->key)) {
      Cancel(launch.get());
    } else {
      launch->ready = true;
      if (replay) {
        if (!t.active.Replace(replay.get(), launch.get())) Cancel(launch.get());
      } else {
        t.active.Exchange(launch.get());
      }
      // DropReplay may have run between validating the slot and promotion.
      if (launch->revision != t.revision.load() || launch->invalid) {
        t.active.Replace(launch.get(), nullptr);
        Cancel(launch.get());
      }
    }
  }
  return true;
}

}  // namespace

bool InstallGpu(Control& control) {
  if (tracker) return false;
  tracker = std::make_unique<Tracker>(control);
  static const frame::Observer observer{
      [] { return tracker->control.Next(); },
      [] { return tracker->control.Epoch(); },
      [] {
        const auto ns = NowNs();
        auto& c = tracker->control;
        if (c.Variants()) return c.Window(ns) ? 1u : 0u;
        return c.Detail(ns) ? 2u : c.Window(ns) ? 1u : 0u;
      },
      ConsumeMarker,
      [](Gpu kind, frame::Origin tag, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
        return tracker->control.Gpu(kind, {tag.epoch, tag.update, tag.draw}, {a, b, c, d});
      },
      Configure, PublishRing, TakeRing,
      [](frame::Origin tag, const frame::VertexInputs& inputs) {
        tracker->control.Vertices({tag.epoch, tag.update, tag.draw}, inputs);
      },
      [](frame::Views& views) { return tracker->control.Build(views); },
      control.Variants()};
  if (frame::Install(&observer)) return true;
  tracker.reset();
  return false;
}

void RemoveGpu() {
  if (!tracker) return;
  frame::Remove();
  tracker.reset();
}

extern "C" void sub_823A9098(PPCContext& ctx, uint8_t* base) {
  if (auto* c = Watching()) ObserveTile(*c, ctx, Reader(base));
  __imp__sub_823A9098(ctx, base);
}

extern "C" void sub_823AB368(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x823A8238 && ActiveControl()) {
    if (auto r = tracker->queued.Load()) {
      if (transfer && !transfer->published && Append(*r, *transfer, ctx, Reader(base))) {
        transfer->published = true;  // Reservations now belong to the queued copy.
      } else {
        // The guest has already written the node, even on an unrecognized
        // caller or a full/invalid list. Its range may alias any predecessor.
        VisitChain(*r, Cancel);
        if (transfer) Cancel(transfer->launch.get());
        Fault(tracker->control, transfer ? transfer->tag : Tag{tracker->control.Epoch()},
              3, ctx.r28.u32, 23);
      }
    }
  }
  __imp__sub_823AB368(ctx, base);
}

extern "C" void sub_823AFFB8(PPCContext& ctx, uint8_t* base) {
  // The CP can promote a child inside AFFB8, before playing goes out of scope.
  auto pin = Watching() ? tracker->active.Load() : ReplayPin{};
  auto* r = pin.get();
  if (r && (playing || !EnterReplay(*r, ctx, Reader(base)))) {
    if (!r->invalid) Fault(tracker->control, r->entries[0].tag, 3, r->next.load(), 24);
    Cancel(r);
    r = nullptr;
  }
  Scope scope(playing, r);
  __imp__sub_823AFFB8(ctx, base);
}

extern "C" void sub_823A8A40(PPCContext& ctx, uint8_t* base) {
  auto* c = ActiveControl();
  Transfer current{c ? Source(*c) : Tag{}, ctx.r3.u32, c ? Thread() : 0, {ctx.r5.u32, ctx.r6.u32}};
  Scope scope(transfer, c ? &current : nullptr);
  if (c) {
    if (ctx.lr == 0x823B084C) {
      const auto list = std::exchange(tiles, TileList{});
      if (!scope.previous && list.head && c->Window(NowNs()) &&
          ctx.r8.u32 == uint64_t(current.device) + 13592) {
        current.launch = Seal(list, current, ctx, Reader(base));
        if (current.launch) current.descriptor = ctx.r4.u32;
        if (!current.launch) Fault(*c, current.tag, 3, current.tag.draw, 21);
      }
    } else if (!scope.previous && ctx.lr == 0x823B07F8 && !ctx.r7.u32 &&
               ctx.r8.u32 == uint64_t(current.device) + 13592) {
      current.descriptor = ctx.r4.u32;
    } else if (!scope.previous && (ctx.lr == 0x823A916C || ctx.lr == 0x823A9250) &&
               ctx.r8.u32 == uint64_t(current.device) + 13572 && !ctx.r7.u32) {
      current.descriptor = ctx.r4.u32;
    }
    size_t used = 0;
    for (auto& p : pending) {
      if (!p.marker.id || !current.range.Contains(p.marker.address, 4)) continue;
      auto item = std::exchange(p, Reservation{});
      if (!Same(current.tag, item.tag) || current.device != item.device ||
          current.thread != item.thread || scope.previous ||
          !current.range.Contains(item.marker.address, item.marker.site == Site::Swap ? 20 : 8)) {
        ConsumeMarker(item.marker);
        Fault(*c, item.tag, item.marker.site == Site::Swap ? 3 : 5, item.marker.id, 3);
        continue;
      }
      current.markers[used++] = item.marker;
    }
  }
  __imp__sub_823A8A40(ctx, base);
  if (c && !current.published && (current.markers[0].id || c->Window(NowNs()))) {
    for (const auto& m : current.markers) {
      if (!m.id) continue;
      ConsumeMarker(m);
      if (m.site != Site::Swap) Fault(*c, current.tag, 5, m.id, 15);
    }
    Fault(*c, current.tag, 3, current.markers[0].id, 4);
  }
}

extern "C" void sub_823A93C0(PPCContext& ctx, uint8_t* base) {
  auto* swap = swapping;
  const bool site = ctx.lr == 0x823AA66C && ctx.r4.u32 == 64;
  const bool expected = swap && swap->id && swap->device &&
                        ctx.r3.u32 == swap->device && swap->thread == Thread();
  __imp__sub_823A93C0(ctx, base);
  auto* c = ActiveControl();
  if (!site || !c) return;
  const Reader read(base);
  const uint64_t v = ctx.r3.u32;
  const uint32_t address = read.Physical(v + 32);
  // VdSwap zeros all 64 dwords from v+4, including the fetch and padding.
  // A retired marker may lie anywhere in that span after ring reuse.
  // At most one 4 KiB page boundary can fall inside this allocation.
  const Range span{read.Physical(v + 4), 64};
  const bool contiguous = v && !(v & 3) && span.Valid() &&
                          address == span.base + 28 && read.Physical(v + 259) == span.base + 255;
  Invalidate(contiguous ? &span : nullptr);
  if (!expected) return;
  // VdSwap can return before writing a single word. If the old site already
  // has a swap header, a later execution cannot by itself prove replacement.
  uint32_t previous = 0;
  const bool valid = swap->thread && contiguous && address && swap->thread == Thread() &&
                     !swap->reserved && Same(swap->tag, Source(*c)) &&
                     read.Word(v + 32, previous);
  swap->reserved = true;
  c->Gpu(Gpu::SwapPacket, swap->tag, {swap->id, valid ? address : 0, swap->device, valid ? 1u : 2u});
  if (valid && previous != 0xC0036400) {
    Reserve(*c, swap->tag, swap->device, {Site::Swap, address, 0, swap->id});
  } else {
    Fault(*c, swap->tag, 3, swap->id, valid ? 19 : 5);
  }
}
#endif

extern "C" void sub_823AA520(PPCContext& ctx, uint8_t* base) {
  auto* control = Watching();
  const auto id = control ? control->Next() : 0;
#ifdef N3_FPS60_SDK
  const auto tag = control ? Source(*control) : Tag{};
#else
  const auto tag = control ? Current(*control) : Tag{};
#endif
  const bool opened = control && control->Record(NowNs(), tag, Kind::Swap, {id, ctx.lr, ctx.r3.u32});
  if (opened && n3::recomp::MovieOpen()) control->Break(Gap::Scene);
#ifdef N3_FPS60_SDK
  Swap swap{tag, opened ? id : 0, ctx.r3.u32, opened ? Thread() : 0};
  Scope scope(swapping, &swap);
  // 406D0 returned its bank before AAC2C. D has finished recording the body,
  // but has not yet made the swap visible to the CP.
  if (opened && drawing && drawing->frame && drawing->released && !scope.previous &&
      ctx.lr == 0x823AAC2C && ctx.r3.u32 == drawing->device && !n3::recomp::MovieOpen()) {
    control->SealScene(*std::exchange(drawing->frame, nullptr), *drawing, drawing->uploaded, id);
    drawing->ticket.actors_token = {};
  } else if (opened && control->Variants() && tag.draw) {
    control->Gpu(Gpu::SceneInput, tag, {11, ctx.lr, drawing && drawing->frame,
        drawing ? uint64_t(drawing->released) + 2 * (ctx.r3.u32 == drawing->device) : 0});
  }
#endif
  __imp__sub_823AA520(ctx, base);
#ifdef N3_FPS60_SDK
  if (opened && !tag.draw) {
    // The transfer can publish and consume the marker inside this call.
    Fault(*control, tag, 3, id, 17);
    for (auto& item : pending) {
      if (item.marker.site == Site::Swap && item.marker.id == id) {
        ConsumeMarker(item.marker);
        item = {};
      }
    }
  }
  if (opened && !swap.reserved) {
    control->Gpu(Gpu::SwapPacket, tag, {id, 0, swap.device, 7});
    Fault(*control, tag, 3, id, 6);
  }
#endif
  if (opened) control->Record(NowNs(), tag, Kind::Swapped, {id});
}

namespace {

#ifdef N3_FPS60_SDK
bool ReadSun(const Reader& read, uint64_t device, uint64_t object, bool begin,
             uint32_t& sample, uint32_t& address) {
  uint32_t cursor, blocks, va, reg, actual, header, value;
  if (!device || !object || !read.Word(device, cursor) || cursor < 12 ||
      !read.Word(object + 144, blocks) || blocks != 1 ||
      !read.Word(object + 24, va) || !va || (va & 3) ||
      !read.Word(cursor - 12, reg) || reg != 0x2325 ||
      !read.Word(cursor - 8, actual) || !read.Word(cursor - 4, header) ||
      header != 0xC0005B00 || !read.Word(cursor, value) || value != 21) return false;
  // Address translation only. Neither half of the counter block belongs
  // to this reader while the CP may be writing it.
  sample = read.Physical(va);
  address = read.Physical(cursor - 4);
  return sample && sample <= 0x20000000 - 64 &&
         read.Physical(uint64_t(va) + 63) == sample + 63 &&
         actual == sample + (begin ? 32 : 0) && address && address <= 0x20000000 - 8 &&
         read.Physical(uint64_t(cursor) + 3) == address + 7;
}
#endif

struct Poll {
  uint64_t id = 0, attempts = 0;
  uint32_t query = 0, output = 0;
  Tag tag;
  bool valid = false, opened = false;
#ifdef N3_FPS60_SDK
  uint64_t token = 0;
  uint32_t sample_va = 0;
#endif
};
thread_local Poll poll;

}  // namespace

#ifdef N3_FPS60_SDK
extern "C" void sub_823A3938(PPCContext& ctx, uint8_t* base) {
  const auto lr = ctx.lr;
  const uint32_t device = ctx.r3.u32, object = ctx.r4.u32, mode = ctx.r5.u32;
  const bool begin = lr == 0x823A3F18 && mode == 1;
  auto* c = ActiveControl();
  if (c && !c->Early() && !c->Window(NowNs())) c = nullptr;
  const auto thread = c ? Thread() : 0;
  const auto tag = c ? Source(*c) : Tag{};
  __imp__sub_823A3938(ctx, base);
  if (!c) return;
  uint32_t sample, address;
  if ((!begin && (lr != 0x823A3F98 || mode)) || !thread || thread != Thread() ||
      !Same(tag, Source(*c)) || !ReadSun(Reader(base), device, object, begin, sample, address)) {
    Fault(*c, tag, 5, sun.id, 2);
    sun = {};
    return;
  }
  if (begin) {
    if (sun.id) Fault(*c, sun.tag, 5, sun.id, 3);
    sun = {tag, c->Next(), device, thread, object, sample};
  } else {
    if (!sun.id || sun.closed || !Same(sun.tag, tag) || object != sun.object ||
        thread != sun.thread || device != sun.device || sample != sun.sample) {
      Fault(*c, tag, 5, sun.id, 4);
      sun = {};
      return;
    }
    sun.closed = true;
  }
  Reserve(*c, tag, device, {begin ? Site::Begin : Site::End, address,
                            sample + (begin ? 32u : 0u), sun.id});
}
#endif

extern "C" void sub_823A4030(PPCContext& ctx, uint8_t* base) {
  // Same consumer, same stack slot. Remember the start once even if the
  // first wait precedes arming. Never sample the output on a pending return.
  auto* control = ctx.lr == 0x82201764 ? ActiveControl() : nullptr;
  const auto output = ctx.r4.u32;
  if (control) {
    if (!poll.id) {
      poll = {control->NextQuery(), 0, ctx.r3.u32, output, Current(*control), true};
#ifdef N3_FPS60_SDK
      poll.tag = Source(*control);
      if (sun.closed && sun.object == poll.query && Same(sun.tag, poll.tag) &&
          sun.thread == Thread()) {
        const Reader read(base);
        uint32_t va, blocks, type, device;
        if (read.Word(poll.query, device) && device == sun.device &&
            read.Word(uint64_t(poll.query) + 4, type) && type == 9 &&
            read.Word(uint64_t(poll.query) + 144, blocks) && blocks == 1 &&
            read.Word(uint64_t(poll.query) + 24, va) && read.Physical(va) == sun.sample) {
          poll.token = sun.id;
          poll.sample_va = va;
        }
      }
      sun = {};
#endif
      poll.opened = control->Query(poll.id, NowNs(), poll.tag, Kind::QueryBegin,
                                   {poll.id, poll.query});
      if (poll.opened) control->Unproven(Missing::QueryProducer);
    }
    ++poll.attempts;
    poll.valid &= poll.query && poll.query == ctx.r3.u32 && poll.output == output &&
                  ctx.r5.u32 == 4 && uint64_t(ctx.r1.u32) + 248 == output;
  }
  __imp__sub_823A4030(ctx, base);
  if (!control || ctx.r3.u32 == 1) return;
  if (!poll.opened) {
    poll = {};
    return;
  }
  const auto end = NowNs();
  uint32_t result = 0;
  const bool capture = poll.id <= Control::kEarlyQueries || control->Window(end);
  const bool valid = capture && !ctx.r3.u32 && poll.valid && Reader(base).Word(output, result);
  if (capture && !valid) {
    control->Unproven(Missing::QueryResult);
    control->Break(Gap::Memory);
  }
#ifdef N3_FPS60_SDK
  const bool saved =
#endif
      control->Query(poll.id, end, poll.tag, Kind::QueryEnd,
                     {poll.id, ctx.r3.u32, valid ? uint64_t(result) : UINT64_MAX, poll.attempts});
#ifdef N3_FPS60_SDK
  // With a four-byte type-9 result the real 823A4120 loop leaves the
  // final block pointer in r11 and the sum in r10. __restgprlr_22 preserves
  // both. The 823A4064 shortcut leaves r11=1, even on a later retry.
  if (saved && valid && poll.token && ctx.r11.u32 == poll.sample_va &&
      ctx.r10.u32 == result && Same(poll.tag, Source(*control))) {
    control->LinkQuery(poll.token, poll.id, poll.tag, end);
  } else if (capture) {
    Fault(*control, poll.tag, 5, poll.id, 5);
  }
#endif
  poll = {};
}

namespace {

bool Intent(Control& control, const PPCContext& ctx, uint8_t* base, uint64_t id, Tag tag,
            bool& opened) {
  const auto ns = NowNs();
  const Reader read(base);
  const uint64_t device = ctx.r3.u32, pairs = ctx.r4.u32;
  const uint32_t count = ctx.r5.u32;
  uint8_t mode = 0;
  uint32_t start = 0, mask = 0, ring = 0;
  const bool known = device && read.Byte(device + 10433, mode);
  const bool normal = known && !(mode & 4);
  opened = control.Record(ns, tag, Kind::Publish,
                          {id, count, ctx.lr, known ? uint64_t(mode & 4) : 255});
#ifdef N3_FPS60_SDK
  // Before arming only retain the transient ring identity for an early
  // query transfer. No publication rows outside the light window.
  if (!opened && (!control.Early() || control.Window(ns))) return false;
#else
  if (!opened) return false;
  control.Unproven(Missing::Publication);
#endif
  if (known && !normal) return false;
  if (publishing || count > 256) {
    if (!opened) return false;
    control.Record(ns, tag, Kind::Missing, {uint64_t(Kind::Pair), id, count});
    control.Break(publishing ? Gap::Handoff : Gap::Capacity);
    return false;
  }
#ifdef N3_FPS60_SDK
  if (known && !count) {
    if (opened) Fault(control, tag, 1, id, 8);
    return false;
  }
#endif
  if (!known || !count || !pairs || !read.Word(device + 10444, start) ||
      !read.Word(device + 14000, mask) || !read.Word(device + 13996, ring) ||
      !ring || start > mask) {
    if (opened) MissingRead(control, Kind::Publish, id);
    return false;
  }
  if (opened && !control.Record(ns, tag, Kind::Ring, {id, ring, start, mask})) return false;
#ifdef N3_FPS60_SDK
  auto& p = *publication;
  p.memory = base;
  p.tag = tag;
  p.id = id;
  p.device = ctx.r3.u32;
  p.thread = Thread();
  p.ring = ring;
  p.mask = mask;
  p.start = start;
  p.count = count;
  p.sent = p.matched = false;
  const auto* ring_state = tracker->live.load();
  p.generation = ring_state ? ring_state->generation : 0;
#endif
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t words, address;
    if (!read.Word(pairs + 8 * i, words) || !read.Word(pairs + 8 * i + 4, address)) {
      if (opened) MissingRead(control, Kind::Pair, id);
      return false;
    }
#ifdef N3_FPS60_SDK
    p.pairs[i] = {address, words};
#endif
    if (opened && !control.Record(ns, tag, Kind::Pair, {id, i, address, words})) return false;
  }
  return true;
}

}  // namespace

extern "C" void sub_823A85F0(PPCContext& ctx, uint8_t* base) {
  auto* control = Watching();
#ifdef N3_FPS60_SDK
  if (!control) {
    auto* c = ActiveControl();
    if (c && c->Early() && std::ranges::any_of(tracker->live_markers,
        [](const auto& slot) { return slot.load() != 0; })) control = c;
  }
  Publication record;
  Scope current(publication, &record);
  record.synchronous = ctx.lr == 0x823A8AF0;
  if (control && ctx.lr == 0x823B00B0 && playing) {
    record.replay = playing;
    if (!current.previous) record.entry = Claim(*playing, ctx, Reader(base), record.launch);
    if (!record.entry) {
      if (!playing->invalid) Fault(*control, playing->entries[0].tag, 3, playing->next.load(), 25);
      Cancel(playing);
    }
  }
#endif
  const auto id = control ? control->Next() : 0;
#ifdef N3_FPS60_SDK
  const auto tag = record.entry ? record.entry->tag : control ? Source(*control) : Tag{};
#else
  const auto tag = control ? Current(*control) : Tag{};
#endif
  const auto device = ctx.r3.u32;
  bool opened = false;
  const bool complete = control && Intent(*control, ctx, base, id, tag, opened);
#ifdef N3_FPS60_SDK
  if (!complete) publication = nullptr;
#endif
  Scope scope(publishing, complete ? id : uint64_t{0});
  __imp__sub_823A85F0(ctx, base);
#ifdef N3_FPS60_SDK
  if (record.replay && (!complete || !record.matched)) Cancel(record.replay);
  if (opened && (!complete || !record.matched)) {
    control->Unproven(Missing::Publication);
    Fault(*control, tag, 1, id, 4);
  }
#endif
  // This return proves neither the ring position nor CP acknowledgement.
  if (opened) {
    control->Record(NowNs(), tag, Kind::Published,
                    {id, complete, device, rex::kernel::ThreadState::GetBoundThreadID()});
  }
}

namespace {

struct Installation {
  uint64_t origin;
  uint32_t engine;
  uint32_t table{}, id{}, object{};
  uint64_t life{};
};
struct Mesh {
  uint64_t id;
  uint32_t effect;
};
struct Flush {
  uint32_t manager;
  uint64_t id = 0;
  uint32_t vb = 0, offset = 0, bytes = 0, physical = UINT32_MAX;
};
thread_local Installation* installing;
thread_local Mesh* mesh;
thread_local Flush* flushing;

void Camera(Control& control, const PPCContext& ctx, const Reader& read) {
  uint32_t camera, host;
  if (!installing || ctx.lr != 0x8224C8D4 || !ctx.r31.u32 ||
      installing->engine != ctx.r31.u32) {
    control.Unproven(Missing::Scope);
    return;
  }
  const uint64_t engine = ctx.r31.u32;
  if (!read.Word(engine + 20424, camera) || !camera || !read.Word(engine + 22156, host) ||
      host != ctx.r3.u32) {
    MissingRead(control, Kind::Camera);
    return;
  }
  // Already installed, just before the global binder. No claim about later
  // inline mirror replacements, sky projection changes or parameter writes.
#ifdef N3_FPS60_SDK
  if (drawing && drawing->frame) {
    uint32_t device;
    drawing->globals_count = 0;
    drawing->recipe.valid = false;
    const auto& a = *installing;
    const auto life = a.life && camera == a.object &&
        control.Actors().CameraLife(a.engine, a.table, a.id, camera, host) == a.life ? a.life : 0;
    drawing->lens = {drawing->tag.epoch, drawing->ticket.bank.serial, life, installing->origin};
    if (!read.Word(uint64_t(host) + 16, device) || !device ||
        (drawing->device && drawing->device != device)) {
      drawing->frame->Reject();
      return;
    }
    drawing->device = device;
  }
#endif
  const auto id = control.Next();
  const auto ns = NowNs();
  for (uint32_t offset : {308u, 372u, 436u}) {
    Block block;
    if (!read.Copy(uint64_t(camera) + offset, block.data(), block.size())) {
      MissingRead(control, Kind::Camera, id);
      return;
    }
    if (!control.Sample(ns, Current(control), Kind::Camera,
                        {id, installing->origin, offset, camera}, block)) return;
#ifdef N3_FPS60_SDK
    if (drawing && drawing->frame) {
      auto& lens = drawing->lens;
      (offset == 308 ? lens.view : offset == 372 ? lens.projection : lens.combined) = Unpack(block);
    }
#endif
  }
#ifdef N3_FPS60_SDK
  if (drawing && drawing->frame && installing->origin == scene::kMain) {
    drawing->frame->Camera(drawing->lens);
  }
#endif
  control.Unproven(Missing::Packet);
  if (drawing) ++drawing->cameras;
  else control.Unproven(Missing::Scope);
  control.Unproven(Missing::Generation);
}

Mesh World(const PPCContext& ctx, uint8_t* base, uint32_t site) {
#ifdef N3_FPS60_SDK
  if (drawing) drawing->recipe.valid = false;
#endif
  auto* control = Detailed();
  if (!control) return {};
  const auto id = control->Next();
  // X is not necessarily the final world. The accessory route can multiply
  // it by a bone, and grouped calls can use a temporary. Keep both stages.
  Block block;
  if (!Reader(base).Copy(ctx.r6.u32, block.data(), block.size())) {
    MissingRead(*control, Kind::World, id);
    return {};
  }
  if (!control->Sample(NowNs(), Current(*control), Kind::World,
                       {id, ctx.lr, site, ctx.r7.u32 != 0}, block)) return {};
#ifdef N3_FPS60_SDK
  if (const auto token = DrawingToken()) {
    if (drawing->frame && (drawing->lens.pass == scene::kMain ||
                           drawing->lens.pass == scene::kShadow)) {
      auto& r = drawing->recipe;
      r.draw = drawing->tag.draw;
      r.host = ctx.r4.u32;
      r.caller = uint32_t(ctx.lr);
      r.packet = {};
      r.packet.world = Unpack(block);
      r.packet.lens = drawing->lens;
      auto& b = r.packet.binding;
      b.mesh = ctx.r3.u32;
      b.effect = ctx.r5.u32;
      if (ctx.lr == 0x8226E5EC || ctx.lr == 0x8226EEB8) {
        const bool shadow = ctx.lr == 0x8226EEB8;
        b.object = ctx.r31.u32;
        b.part = shadow ? ctx.r28.u32 : ctx.r25.u32;
        b.lod = shadow ? ctx.r19.u32 : ctx.r26.u32;
        if (!shadow) r.packet.order = control->Actors().NextOrder(token).value_or(scene::kNoOrder);
      }
      r.valid = b.mesh && b.effect && r.host;
      r.armed = r.prepared = false;
      r.count = r.fields = 0;
    }
    control->Actors().Mesh(token, actor_body ? *actor_body : actors::Body{},
                           {uint32_t(ctx.lr), ctx.r31.u32, ctx.r25.u32, ctx.r28.u32,
                            ctx.r26.u32, ctx.r30.u32, ctx.r3.u32}, block);
  }
#endif
  if (drawing) ++drawing->worlds;
  else control->Unproven(Missing::Scope);
  control->Unproven(Missing::Owner);
  control->Unproven(Missing::Generation);
  control->Unproven(Missing::Packet);
  return {id, ctx.r5.u32};
}

#ifdef N3_FPS60_SDK
// Called inside the matching unlock, with the guest vectors still live.
// Compare the stored X pointers as values. Never dereference an address
// remembered at insertion after returning to the game.
struct InstanceLists {
  actors::Group groups[200];
  uint32_t vectors[200];
  uint32_t group = 0, member = 0;

  bool Begin(const Reader& read, actors::Tracker& tracker, actors::Token token,
             uint64_t manager, uint64_t upload, uint32_t total) {
    uint32_t count;
    if (!read.Word(manager + 7204, count) || !count || count > std::size(groups)) return false;
    for (uint32_t i = 0; i < count; ++i) {
      auto& g = groups[i];
      const auto address = manager + 4 + 36 * i;
      uint32_t end;
      if (!read.Word(address, g.category) || !read.Word(address + 4, g.mesh) ||
          !read.Word(address + 8, g.descriptor) || !read.Word(address + 12, g.lod) ||
          !read.Word(address + 24, vectors[i]) || !read.Word(address + 28, end) ||
          !vectors[i] || end <= vectors[i] || ((vectors[i] | end) & 3)) return false;
      g.count = (end - vectors[i]) / 4;
    }
    return tracker.BeginUpload(token, uint32_t(manager), upload, {groups, count}, total);
  }

  bool Next(const Reader& read, uint32_t& source) {
    if (group >= std::size(groups) ||
        !read.Word(uint64_t(vectors[group]) + 4 * member, source)) return false;
    if (++member == groups[group].count) {
      ++group;
      member = 0;
    }
    return true;
  }
};
#endif

void Instances(Control& control, const PPCContext& ctx, const Reader& read) {
  // Only the lock/unlock pair inside this flush. Resolve the destination
  // afresh from the live VB at unlock, never by revisiting a saved guest VA.
  const uint64_t manager = ctx.r30.u32, vb = ctx.r3.u32;
  uint32_t pass, buffer, cursor, total, source, resource;
  if (!flushing || !flushing->id || !manager || manager != flushing->manager ||
      !vb || vb != flushing->vb || !read.Word(manager + 7220, pass) || pass > 2 ||
      !read.Word(manager + 7224 + 8 * pass, buffer) || buffer != vb ||
      !read.Word(manager + 7228 + 8 * pass, cursor) ||
      !read.Word(manager + 7208, total) || !total || total > 5000 || cursor > 5000 - total ||
      !read.Word(manager + 7388, source) || !source || !read.Word(vb + 12, resource) ||
      64 * cursor != flushing->offset || 64 * total != flushing->bytes) {
    MissingRead(control, Kind::Flush);
    return;
  }
  const uint64_t dest = uint64_t(resource & ~3u) + 64 * cursor;
  const auto ns = NowNs();
  const auto tag = Current(control);
  const auto id = flushing->id;
  control.Record(ns, tag, Kind::Flush, {id, pass, cursor, total});
#ifdef N3_FPS60_SDK
  if (drawing) drawing->uploaded += total;
  InstanceLists lists;
  const auto token = DrawingToken();
  bool bound = token && lists.Begin(read, control.Actors(), token, manager, id, total);
#endif
  if (!drawing) control.Unproven(Missing::Scope);
  control.Unproven(Missing::Owner, total);
  control.Unproven(Missing::Generation, total);
  control.Unproven(Missing::Upload, total);
  control.Unproven(Missing::Packet, total);
  for (uint32_t i = 0; i < total; ++i) {
    const uint64_t va = dest + 64 * i;
    const uint64_t physical = uint64_t(flushing->physical) + 64 * i;
    Block temporary, actual;
    if (physical + 63 >= UINT32_MAX || read.Physical(va) != physical ||
        read.Physical(va + 63) != physical + 63 ||
        !read.Copy(uint64_t(source) + 64 * i, temporary.data(), temporary.size()) ||
        !read.Copy(va, actual.data(), actual.size()) || actual != temporary) {
      control.Unproven(Missing::Instance, total - i);
      MissingRead(control, Kind::Instance, id);
      return;
    }
    if (!control.Sample(ns, tag, Kind::Instance, {id, i, physical, (physical & 4095) > 4032},
                        actual)) {
      control.Unproven(Missing::Instance, total - i);
      return;
    }
#ifdef N3_FPS60_SDK
    if (bound) {
      uint32_t pointer;
      bound = lists.Next(read, pointer) &&
              control.Actors().Upload(token, id, i, pointer, uint32_t(physical), actual);
    }
#endif
    if (drawing) ++drawing->instances;
  }
}

}  // namespace

extern "C" void sub_8224C858(PPCContext& ctx, uint8_t* base) {
  Installation current{ctx.lr, ctx.r3.u32};
#ifdef N3_FPS60_SDK
  if (drawing && drawing->frame) {
    if (ctx.lr == scene::kMain && ctx.r4.u32 == 4 * ctx.r5.u32) {
      current.table = ctx.r6.u32;
      current.id = ctx.r5.u32;
    } else if (ctx.lr == scene::kShadow) {
      current.table = ctx.r5.u32;
      current.id = ctx.r4.u32;
    }
    current.object = ctx.r11.u32;
    if (auto* c = ActiveControl(); c && current.id) {
      current.life = c->Actors().CameraLife(current.engine, current.table, current.id, current.object);
    }
  }
#endif
  Scope scope(installing, &current);
#ifdef N3_VULKAN_MISSION_LIVE
  auto* world = history_world;
  const auto camera = ctx.r11.u32, ordinal = ctx.r29.u32, engine = ctx.r3.u32;
#endif
  __imp__sub_8224C858(ctx, base);
#ifdef N3_VULKAN_MISSION_LIVE
  if (world && world->batch.tag.update_ns) {
    const auto phase = std::find(kHistoryCameraOpen.begin(), kHistoryCameraOpen.end(), current.origin);
    if (phase != kHistoryCameraOpen.end()) {
      if (engine != world->batch.tag.bank.engine) world->sweep.Reject(history::Fault::owner_scope);
      else world->sweep.Open(Reader(base), engine, uint32_t(phase - kHistoryCameraOpen.begin()), ordinal, camera);
    }
  }
#endif
}

#ifdef N3_VULKAN_MISSION_LIVE
extern "C" void sub_8224C8F0(PPCContext& ctx, uint8_t* base) {
  auto* world = history_world;
  if (world && world->batch.tag.update_ns) {
    const auto site = std::find(kHistoryCameraClose.begin(), kHistoryCameraClose.end(), ctx.lr);
    if (site != kHistoryCameraClose.end()) {
      const auto phase = uint32_t(site - kHistoryCameraClose.begin());
      const auto engine = ctx.r3.u32;
      if (engine != world->batch.tag.bank.engine) {
        world->sweep.Reject(history::Fault::owner_scope);
      } else {
        const Reader read(base);
        const bool closing = world->sweep.Closing(read, engine, phase, ctx.r29.u32);
        __imp__sub_8224C8F0(ctx, base);
        if (closing) world->sweep.Closed(read, engine, phase);
        return;
      }
    }
  }
  __imp__sub_8224C8F0(ctx, base);
}
#endif

extern "C" void sub_82296120(PPCContext& ctx, uint8_t* base) {
  if (auto* control = Detailed()) Camera(*control, ctx, Reader(base));
  __imp__sub_82296120(ctx, base);
}

extern "C" void sub_822CDDE8(PPCContext& ctx, uint8_t* base) {
  Mesh current = World(ctx, base, 0x822CDDE8);
  Scope scope(mesh, &current);
#ifdef N3_VULKAN_MISSION_LIVE
  if (PreparingEffectMesh(ctx)) {
    Scope prepare(mesh_graphic->part.preparing, true);
    __imp__sub_822CDDE8(ctx, base);
    return;
  }
#endif
  __imp__sub_822CDDE8(ctx, base);
}

extern "C" void sub_822CF4B8(PPCContext& ctx, uint8_t* base) {
  Mesh current = World(ctx, base, 0x822CF4B8);
  Scope scope(mesh, &current);
#ifdef N3_VULKAN_MISSION_LIVE
  if (PreparingEffectMesh(ctx)) {
    Scope prepare(mesh_graphic->part.preparing, true);
    __imp__sub_822CF4B8(ctx, base);
    return;
  }
#endif
  __imp__sub_822CF4B8(ctx, base);
}

extern "C" void sub_82295990(PPCContext& ctx, uint8_t* base) {
#ifdef N3_VULKAN_MISSION_LIVE
  if (mesh_frame && mesh_list && mesh_graphic && &mesh_graphic->list == mesh_list &&
      mesh_graphic->part.preparing && (ctx.lr == 0x822CDEAC || ctx.lr == 0x822CF58C) &&
      ctx.r3.u32 == mesh_graphic->part.effect) {
    effect_mesh::ObserveWorld(Reader(base), mesh_graphic->part);
  }
#endif
  if (auto* control = Detailed()) {
    Block block;
    if (!mesh || !mesh->id || mesh->effect != ctx.r3.u32 ||
        (ctx.lr != 0x822CDEAC && ctx.lr != 0x822CF58C)) {
      control->Unproven(Missing::Scope);
    } else if (!Reader(base).Copy(0x825DAF50, block.data(), block.size())) {
      MissingRead(*control, Kind::Prepared, mesh->id);
    } else {
      control->Sample(NowNs(), Current(*control), Kind::Prepared, {mesh->id, ctx.lr}, block);
#ifdef N3_FPS60_SDK
      if (drawing && drawing->frame && drawing->recipe.valid) {
        auto& r = drawing->recipe;
        if (r.packet.binding.effect == ctx.r3.u32 && !r.prepared) {
          r.prepared = true;
          r.packet.world = Unpack(block);
        } else {
          r.valid = false;
        }
      }
#endif
    }
  }
  __imp__sub_82295990(ctx, base);
}

#ifdef N3_FPS60_SDK
namespace {
Recipe* ActiveRecipe() {
  if (!drawing || !drawing->frame) return nullptr;
  auto& r = drawing->recipe;
  return r.draw == drawing->tag.draw && r.valid && r.prepared ? &r : nullptr;
}

bool CaptureSetter(const Reader& read, const PPCContext& ctx, MatrixSetter& setter,
                   scene::Form form) {
  Block block;
  if (!ctx.r3.u32 || !read.Copy(ctx.r5.u32, block.data(), block.size())) return false;
  setter = {ctx.r3.u32, ctx.r4.u32, form, Unpack(block)};
  return true;
}

// The selector and the effective VS binding are both needed. Dirty masks alone
// miss values inherited from an earlier pass. An equal register file alone
// can't distinguish an actor from its neighbour.
bool Material(const Reader& read, uint32_t effect, uint32_t device, const MatrixSetter& setter,
              bool global, scene::Parameter& p) {
  const auto h = setter.handle;
  const uint32_t i = (h >> 1) & 0x1ffff;
  const bool shared = global || (h & 1);
  uint32_t e, j, words, table, mask, mapped, stage, d;
  if (!read.Word(uint64_t(effect) + 260, e) || !e || (!global && e != setter.block) ||
      !read.Word(uint64_t(e) + 700, d) || d != device ||
      !read.Word(uint64_t(e) + 536, j) || !j ||
      !read.Word(uint64_t(e) + (shared ? 292 : 288), words) || words > 2048 || i / 64 >= words)
    return false;
  if (shared) {
    uint32_t z, special, enabled;
    if (!read.Word(uint64_t(e) + 256, z) || !z || (global && z != setter.block) ||
        !read.Word(uint64_t(e) + 696, special)) return false;
    if (special) {
      if (!read.Word(0x825B0980, enabled)) return false;
      if (enabled && (!read.Word(0x825E053C, j) || !j)) return false;
    }
  }
  uint8_t bits;
  if (!read.Word(uint64_t(j) + (shared ? 32 : 0), mask) || !mask ||
      !read.Byte(uint64_t(mask) + i / 8, bits) || !(bits & (0x80 >> (i % 8))) ||
      !read.Word(uint64_t(j) + (shared ? 68 : 64), table) || !table ||
      !read.Word(uint64_t(table) + 16*i, mapped) || (mapped >> 18) != (h >> 18) ||
      !read.Word(uint64_t(table) + 16*i + 4, stage)) return false;
  p = {setter.form, stage & 1023u, 1u + ((stage >> 10) & 3), setter.input};
  return p.columns >= 3 && p.base + p.columns <= 256;
}

bool MeshMap(const Reader& read, uint32_t model, uint32_t& geometry) {
  uint32_t index;
  return read.Word(0x82B47FF0, index) && index < 256 &&
         read.Word(uint64_t(model) + 28 + 4 * index, geometry) && geometry;
}

bool ReadPalette(Recipe& r, const PPCContext& ctx, const Reader& read) {
  const auto& b = r.packet.binding;
  const auto count = ctx.r5.u32;
  const auto lr = uint32_t(ctx.lr);
  const bool shadow = lr == 0x822CE384 || lr == 0x822CE494;
  const bool split = lr == 0x822CE090 || lr == 0x822CE384 || lr == 0x822CE6D8;
  if (!count || count > scene::kPalette || ctx.r3.u32 != b.effect ||
      !(shadow || split || lr == 0x822CE18C || lr == 0x822CE7D4 ||
        lr == 0x822CE840 || lr == 0x822CE8B0 || lr == 0x822CE4F4)) return false;
  uint32_t link, technique, base, a, size, map;
  if (!read.Word(uint64_t(b.effect) + 416, link) || !link ||
      !read.Word(0x82B47F58, technique) || technique >= 128 ||
      !read.Word(uint64_t(b.effect) + 420 + 4 * technique, base) ||
      base > 256 - 3 * count || !MeshMap(read, b.mesh, a) ||
      !read.Word(uint64_t(a) + 64, size) || !size || size > 500 ||
      !read.Word(uint64_t(a) + 68, map) || !map) return false;
  const uint32_t piece = !split ? a : shadow ? ctx.r31.u32 : ctx.r30.u32;
  const uint32_t ordinal = !split ? 0 : shadow ? ctx.r24.u32 : ctx.r26.u32;
  uint32_t selected = 0;
  if (split) {
    uint32_t begin, end, part, n;
    if (!piece || !read.Word(uint64_t(b.mesh) + 84, begin) || !begin ||
        !read.Word(uint64_t(b.mesh) + 88, end) || end < begin ||
        ordinal >= (end - begin) / 4 || !read.Word(uint64_t(begin) + 4*ordinal, part) ||
        part != piece || !read.Word(uint64_t(part) + 64, n) || n != count ||
        !read.Word(uint64_t(part) + 68, selected) || !selected) return false;
  } else if (count != size) return false;

  std::array<uint32_t, 50> first, second;
  std::array<Block, 50> matrices;
  if (!read.Copy(ctx.r4.u32, matrices.data(), count * sizeof(Block)) ||
      (split && !read.Copy(selected, second.data(), count * 4)) ||
      (!split && !read.Copy(map, first.data(), count * 4))) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const auto j = split ? std::byteswap(second[i]) : i;
    if (j >= size) return false;
    auto& bone = r.joints[i];
    bone.index = j;
    if (split) {
      if (!read.Word(uint64_t(map) + 4*j, bone.bone)) return false;
    } else {
      bone.bone = std::byteswap(first[i]);
    }
    bone.view_space = Unpack(matrices[i]);
  }
  auto& binding = r.packet.binding;
  binding.technique = technique;
  binding.piece = piece;
  binding.piece_index = ordinal;
  binding.source = lr;
  r.packet.palette_base = base;
  r.count = count;
  return true;
}

bool VerifyPalette(const Recipe& r, const Reader& read) {
  std::array<uint32_t, 12 * scene::kPalette> words;
  if (!read.Copy(uint64_t(drawing->device) + 1920 + r.packet.palette_base * 16,
                 words.data(), 48 * r.count)) return false;
  for (uint32_t i = 0; i < r.count; ++i) {
    for (uint32_t j = 0; j < 12; ++j) {
      if (std::byteswap(words[12*i+j]) !=
          std::bit_cast<uint32_t>(r.joints[i].view_space[4*(j%4) + j/4])) return false;
    }
  }
  return true;
}

void FinishPacket(Recipe& r, uint32_t primitive, uint32_t count, bool extended,
                  const Reader& read) {
  const auto device = drawing->device;
  uint32_t cursor, flags;
  if (!count || count > 65535 || !device || !read.Word(device, cursor) ||
      cursor < 48 || (cursor & 3)) return;
  // In the long form eight dwords follow the indexed draw. Never scan a
  // stream for a matching header. The caller and cursor must agree.
  const auto va = cursor - (extended ? 48 : 16);
  auto& p = r.packet;
  p.address = read.Physical(va);
  if (!p.address || p.address >= 0x20000000 || read.Physical(cursor) != p.address + cursor - va ||
      !read.Word(va, p.header) || p.header != 0xC0032201 ||
      !read.Word(va + 8, flags) || (flags >> 16) != count ||
      (flags & 63) != (primitive & 63)) return;
  std::array<scene::Parameter, scene::kMaterials> params;
  uint32_t n = 0;
  for (uint32_t i = 0; i < r.fields; ++i) {
    if (Material(read, p.binding.effect, device, r.setters[i], false, params[n])) ++n;
  }
  for (uint32_t i = 0; i < drawing->globals_count; ++i) {
    if (Material(read, p.binding.effect, device, drawing->globals[i], true, params[n])) ++n;
  }
  if (r.count || n || p.instance_size)
    drawing->frame->Add(p, std::span(r.joints, r.count), std::span(params.data(), n));
}

struct InstanceBatch {
  Recipe* owner{};
  uint32_t first{}, count{}, capacity{};
};
thread_local InstanceBatch* batch_draw;
thread_local Recipe* triple_draw;
thread_local uint32_t primitive_site;
}  // namespace

extern "C" void sub_821FA590(PPCContext& ctx, uint8_t* base) {
  if (auto* r = ActiveRecipe(); r && mesh && mesh->effect == r->packet.binding.effect &&
      r->fields < std::size(r->setters)) {
    scene::Form form;
    bool selected = true;
    switch (ctx.lr) {
      case 0x82295B34: form = scene::Form::World; break;
      case 0x82295B5C: form = scene::Form::WorldView; break;
      case 0x82295BD0: form = scene::Form::WorldClip; break;
      default: selected = false; break;
    }
    if (selected && CaptureSetter(Reader(base), ctx, r->setters[r->fields], form)) ++r->fields;
  }
  __imp__sub_821FA590(ctx, base);
}

extern "C" void sub_822988D0(PPCContext& ctx, uint8_t* base) {
  if (drawing && drawing->frame && installing && drawing->globals_count < std::size(drawing->globals)) {
    scene::Form form;
    bool selected = true;
    switch (ctx.lr) {
      case 0x822962C8: form = scene::Form::View; break;
      case 0x8229630C: form = scene::Form::Projection; break;
      case 0x82296334: form = scene::Form::ViewClip; break;
      default: selected = false; break;
    }
    if (selected && CaptureSetter(Reader(base), ctx, drawing->globals[drawing->globals_count], form))
      ++drawing->globals_count;
  }
  __imp__sub_822988D0(ctx, base);
}

extern "C" void sub_82296890(PPCContext& ctx, uint8_t* base) {
  auto* r = ActiveRecipe();
  if (r) r->armed = false;
  const bool captured = r && ReadPalette(*r, ctx, Reader(base));
  __imp__sub_82296890(ctx, base);
  if (r && (!captured || ctx.r3.u32 != 1 || !VerifyPalette(*r, Reader(base)))) r->valid = false;
}

extern "C" void sub_822C92D8(PPCContext& ctx, uint8_t* base) {
#ifdef N3_VULKAN_MISSION_LIVE
  if (mesh_draw && mesh_draw == mesh_graphic && &mesh_draw->list == mesh_list && mesh_frame &&
      ctx.lr == mesh_list->sites().bind && mesh_draw->part.fault == effect_mesh::Fault::none) {
    auto& part = mesh_draw->part;
    if (ctx.r3.u32 == part.geometry && ctx.r4.u32 == mesh_list->context && ctx.r31.u32 == part.effect)
      effect_mesh::GeometryBinding(Reader(base), part, ctx.r5.u32, ctx.r6.u32);
    else
      effect_mesh::Reject(part, effect_mesh::Fault::binding);
  }
#endif
  if (auto* r = ActiveRecipe()) {
    const auto lr = uint32_t(ctx.lr);
    const bool site = lr == 0x822CE0D8 || lr == 0x822CE3E4 || lr == 0x822CE720 ||
                      lr == 0x822CF62C || lr == 0x822CF774 || lr == 0x822CF900 ||
                      lr == 0x822CF9C4 || lr == 0x822CFC70;
    auto& b = r->packet.binding;
    uint32_t part = b.piece;
    if (!r->count && !MeshMap(Reader(base), b.mesh, part)) part = 0;
    r->armed = site && part && part == ctx.r3.u32 && ctx.r4.u32 == r->host;
  }
  __imp__sub_822C92D8(ctx, base);
}

// These emitters outlive the setup call. Keep the exact function extent,
// including all three stencil passes and the final partial instance batch.
extern "C" void sub_822CF938(PPCContext& ctx, uint8_t* base) {
  Recipe* r = ActiveRecipe();
  if (r && (ctx.lr != 0x822CE854 || ctx.r3.u32 != r->packet.binding.mesh ||
            ctx.r4.u32 != r->host || ctx.r5.u32 != r->packet.binding.effect)) r = nullptr;
  Scope scope(triple_draw, r);
  __imp__sub_822CF938(ctx, base);
  if (r) r->armed = false;
}

extern "C" void sub_822C93A0(PPCContext& ctx, uint8_t* base) {
  InstanceBatch batch{};
  auto* r = ActiveRecipe();
  uint32_t piece;
  const uint64_t start = uint64_t(ctx.r8.u32) * 64;
  const uint64_t size = uint64_t(ctx.r9.u32) * 64;
  if (r && !r->count && ctx.lr == 0x822CFBC8 && flushing && flushing->id &&
      (r->caller == 0x822B98B0 || r->caller == 0x822B9D4C) &&
      r->host == ctx.r4.u32 && r->packet.binding.mesh == ctx.r30.u32 &&
      r->packet.binding.effect == ctx.r31.u32 && ctx.r7.u32 == flushing->vb &&
      start >= flushing->offset && size && start + size <= uint64_t(flushing->offset) + flushing->bytes &&
      uint64_t(flushing->physical) + flushing->bytes <= 0x20000000 &&
      MeshMap(Reader(base), ctx.r30.u32, piece) && piece == ctx.r3.u32 &&
      Reader(base).Word(uint64_t(piece) + 48, batch.capacity) && batch.capacity) {
    batch.owner = r;
    batch.first = flushing->physical + uint32_t(start - flushing->offset);
    batch.count = ctx.r9.u32;
    r->packet.binding.piece = piece;
    r->packet.binding.source = uint32_t(ctx.lr);
  }
  Scope scope(batch_draw, &batch);
  __imp__sub_822C93A0(ctx, base);
}

extern "C" void sub_82278DF8(PPCContext& ctx, uint8_t* base) {
  Scope scope(primitive_site, uint32_t(ctx.lr));
#ifdef N3_VULKAN_MISSION_LIVE
  if (auto* draw = emitter_draw; emitter_frame && draw && !draw->immediate && &draw->source == emitter_source &&
      emitter::ParticleIndexedSite(uint32_t(ctx.lr))) {
    auto& diagnostics = draw->source.pass.batch.diagnostics;
    ++diagnostics.indexer;
    const auto triangles = ctx.r6.u32;
    const auto first_index = ctx.r7.u32;
    const bool exact = ctx.r3.u32 == draw->source.pass.context && ctx.r4.u32 == 4 &&
                       triangles && triangles <= 2 * mission::billboard::detail::kMaxElements && !(triangles & 1) &&
                       first_index % 6 == 0 && !ctx.r8.u32;
    if (exact) {
      draw->site = uint32_t(ctx.lr);
      draw->observed_callback = false;
      draw->first_index = first_index;
      draw->index_count = 3 * triangles;
    } else {
      emitter::RecordFault(diagnostics, mission::EmitterFault::range);
    }
    {
      Scope indexed(draw->indexed, exact);
      __imp__sub_82278DF8(ctx, base);
    }
    if (exact && !draw->observed_callback) emitter::RecordFault(diagnostics, mission::EmitterFault::bindings);
    return;
  }
#endif
  __imp__sub_82278DF8(ctx, base);
}

extern "C" void sub_823A6C50(PPCContext& ctx, uint8_t* base) {
  auto* r = ActiveRecipe();
  const auto count = ctx.r7.u32, primitive = ctx.r4.u32;
  const auto lr = uint32_t(ctx.lr);
  uint8_t flags = 0;
  const uint32_t site = lr == 0x82278E4C ? primitive_site : lr;
  const bool group = r && batch_draw && batch_draw->owner == r &&
                     (site == 0x822C9560 || site == 0x822C95A4) &&
                     ctx.r29.u32 < batch_draw->count && ctx.r26.u32 == batch_draw->count;
  const bool triple = r && r == triple_draw &&
                      (site == 0x822CFA30 || site == 0x822CFA9C || site == 0x822CFACC);
  const bool single = site == 0x822CE110 || site == 0x822CE41C || site == 0x822CE758 ||
                      site == 0x822CF648 || site == 0x822CF790 || site == 0x822CF91C;
  const bool use = r && (group || ((single || triple) && r->armed)) &&
                   drawing->device == ctx.r3.u32 &&
                   Reader(base).Byte(uint64_t(ctx.r3.u32) + 10432, flags);
  if (r && !triple) r->armed = false;
  if (use) {
    auto& p = r->packet;
    p.binding.occurrence = site;
    p.instance_start = p.instance_size = 0;
    if (group) {
      const auto from = ctx.r29.u32;
      p.instance_start = batch_draw->first + 64 * from;
      p.instance_size = 64 * std::min(batch_draw->capacity, batch_draw->count - from);
    }
  }
#ifdef N3_VULKAN_MISSION_LIVE
  if (mesh_draw && mesh_draw == mesh_graphic && &mesh_draw->list == mesh_list && mesh_frame &&
      lr == emitter::kDeviceIndexedCaller && site == mesh_list->sites().submit) {
    auto& part = mesh_draw->part;
    auto& list = mesh_draw->list;
    ++list.ordinal;
    if (std::exchange(part.submitted, true)) {
      effect_mesh::Reject(part, effect_mesh::Fault::duplicate);
    } else {
      ++list.frame.batch.meshes.submitted;
      if (part.fault == effect_mesh::Fault::none && list.frame.batch.meshes.count <
          list.frame.batch.meshes.list.size()) {
        effect_mesh::Reject(part, effect_mesh::InspectDraw(Reader(base), *mesh_draw, ctx.r3.u32,
                            primitive, ctx.r5.u32, ctx.r6.u32, count));
      }
    }
  }
  if (auto* draw = emitter_draw; emitter_frame && draw && draw->indexed && &draw->source == emitter_source &&
      lr == emitter::kDeviceIndexedCaller && emitter::ParticleIndexedSite(site) && site == draw->site) {
    DrawEmitterIndices(ctx, base, *draw);
  } else
#endif
  {
    __imp__sub_823A6C50(ctx, base);
  }
  if (use && ActiveRecipe() == r) FinishPacket(*r, primitive, count, flags & 4, Reader(base));
}
#endif

extern "C" void sub_822B9168(PPCContext& ctx, uint8_t* base) {
  auto* control = Detailed();
  const auto lr = ctx.lr;
  const auto lod = ctx.r6.u32;
  const bool descriptor = ctx.r8.u32 != 0;
#ifdef N3_FPS60_SDK
  const bool shadow = lr == 0x8226EDB8;
  const actors::Piece part{uint32_t(lr), ctx.r31.u32, shadow ? ctx.r28.u32 : ctx.r25.u32,
                           shadow ? ctx.r25.u32 : ctx.r28.u32,
                           shadow ? ctx.r19.u32 : ctx.r26.u32, shadow ? 0u : ctx.r30.u32,
                           ctx.r5.u32};
  const uint32_t descriptor_address = ctx.r8.u32;
  const actors::Registration registration{ctx.r3.u32, ctx.r4.u32, ctx.r7.u32};
  const auto owner = actor_body ? *actor_body : actors::Body{};
#endif
  __imp__sub_822B9168(ctx, base);
  // Success registers a pointer. Do not snapshot X early or treat this as
  // evidence that a particular record or sub-batch consumed it.
  if (control) {
    control->Record(NowNs(), Current(*control), Kind::Insert, {lr, ctx.r3.u32, lod, descriptor});
#ifdef N3_FPS60_SDK
    if (const auto token = DrawingToken()) {
      control->Actors().Insert(token, owner, part, lod, descriptor_address, ctx.r3.u32,
                               registration);
    }
#endif
    if (ctx.r3.u32 == 1) control->Unproven(Missing::Owner);
  }
}

extern "C" void sub_822B9358(PPCContext& ctx, uint8_t* base) {
  Flush current{ctx.r3.u32};
  Scope scope(flushing, &current);
  __imp__sub_822B9358(ctx, base);
}

extern "C" void sub_823A03E8(PPCContext& ctx, uint8_t* base) {
  auto* control = ctx.lr == 0x822B9510 ? Detailed() : nullptr;
  const auto vb = ctx.r3.u32, offset = ctx.r4.u32, bytes = ctx.r5.u32;
  __imp__sub_823A03E8(ctx, base);
  if (control) {
    const auto physical = Reader(base).Physical(ctx.r3.u32);
    if (!flushing || flushing->id || physical == UINT32_MAX) {
      MissingRead(*control, Kind::Flush);
    } else {
      *flushing = {flushing->manager, control->Next(), vb, offset, bytes, physical};
    }
  }
}

extern "C" void sub_823A0458(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x822B9534) {
    if (auto* control = Detailed()) Instances(*control, ctx, Reader(base));
  }
  __imp__sub_823A0458(ctx, base);
}

}  // namespace n3::fps60
