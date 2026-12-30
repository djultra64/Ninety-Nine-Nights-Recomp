#include "fps60/actors.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <tuple>
#include <utility>

namespace n3::fps60::actors {
namespace {

constexpr uint32_t kIds = 30000, kSteps = 128, kEntries = 2048, kLists = 8, kPieces = 4096;
constexpr uint32_t kChildren = 12;
constexpr uint64_t kVersion = 1ull << 16;
bool Normal(uint32_t id) { return id >= 10 && id < kIds; }

struct Life {
  uint64_t boundary, version;
  uint32_t engine, table, id, object, model;
  Route route;
};

struct Attachment {
  uint64_t version;
  uint32_t id, bone;
};

struct Slot {
  // High bits advance at *every* selection and removal. Low bits count open
  // selections. Only the first of overlapping births could publish, but its
  // version necessarily changed before the second selection opened.
  std::atomic<uint64_t> version{};
  std::atomic<uint64_t> retiring{};
  std::atomic<uint32_t> destructors{};
  std::atomic_flag copying{};
  Life occupant{};
  // A missed installation or compaction invalidates the whole previous array.
  std::atomic<uint64_t> revision{};
  uint64_t installed = 0, parent_version = 0;
  Attachment children[kChildren]{};
};

struct Entry {
  Life life;
  uint32_t camera, list, ordinal;
  bool live_at_close = false;
  uint32_t first = 0, children = 0;  // Contiguous U observations before either append.
  uint64_t parent = 0, revision = 0;  // Parent generation | ID for a child only.
  uint32_t index = 0, bone = 0, source = 0;
};

struct List {
  uint32_t address, count, next;
  bool shadow;
  uint16_t entries[kEntries];
};

struct Sample {
  uint32_t entry, root, part, descriptor, mesh, lod;
  bool instance, shadow;
  uint16_t color;  // One-based next principal sample, or a shadow's unique witness.
  World x;  // For an instance this is valid only after validating the entire upload.
  Registration registration;
  uint64_t upload;
  uint32_t physical;
};

enum class Stage : uint8_t { Updating = 1, Ready, Drawing, Closed };

constexpr uint64_t Stamp(Token t, Stage stage) {
  return (t.index << 8) | static_cast<uint8_t>(stage);
}

struct Step {
  std::atomic<uint64_t> stamp{};  // Zero while available. Serial and stage change together.
  Permit permit{};
  uint64_t boundary = 0;
  Entry pending{};
  uint32_t scope = 0, dispatched = 0, active = 0;
  uint32_t lists = 0, used = 0, size = 0, filtered = 0, next_shadow = 0;
  uint32_t first_pending = 0, rows = 0, received = 0;
  uint64_t version = 0;
  Counts counts;
  List list[kLists];
  uint16_t shadow_roots[kEntries];
  Entry entries[kEntries];
  Sample samples[kPieces];

  List* Find(uint32_t address) {
    for (uint32_t i = 0; i < lists; ++i) {
      if (list[i].address == address) return &list[i];
    }
    return nullptr;
  }

  // Scratch for one transfer at a time. Reused at close and for indexing
  // after close. Never reorder the original observations.
  uint16_t sorted[kPieces];
  uint32_t known = 0;
  bool indexed = false;

  auto Key(uint32_t i) const {
    const auto& s = samples[i];
    const auto& e = entries[s.entry - 1];
    const auto& a = e.life;
    return std::tuple{a.id, a.version, a.route, a.object, a.model, e.camera, e.parent,
                      e.parent ? e.revision : 0, e.index, e.bone, s.shadow, s.part,
                      s.shadow ? samples[s.color - 1].descriptor : s.descriptor, s.mesh,
                      s.lod, s.instance, s.registration.category};
  }

  void Index() {
    if (indexed) return;
    for (uint32_t i = 0; i < size; ++i) {
      if (samples[i].entry) sorted[known++] = static_cast<uint16_t>(i);
    }
    std::sort(sorted, sorted + known, [&](auto a, auto b) { return Key(a) < Key(b); });
    indexed = true;
  }

  bool Unique(uint32_t rank) const {
    const auto key = Key(sorted[rank]);
    return (!rank || key != Key(sorted[rank - 1])) &&
           (rank + 1 == known || key != Key(sorted[rank + 1]));
  }
};

bool Adjacent(const Permit& a, const Permit& b) {
  return a.epoch == b.epoch && a.update < b.update && a.engine == b.engine &&
         a.ready == b.ready && a.free == b.free && a.stop == b.stop && a.thread == b.thread &&
         a.bank != b.bank && uint64_t(a.serial) + 1 == b.serial;
}

Matrix Decode(const World& x) {
  auto words = std::bit_cast<std::array<uint32_t, 16>>(x);
  if constexpr (std::endian::native == std::endian::little) {
    for (auto& word : words) word = std::byteswap(word);
  }
  return std::bit_cast<Matrix>(words);
}

bool SameInstancePose(const World& a, const World& b) {
  // Each pass owns its four auxiliary words. In particular the color
  // descriptor may supply a different final word from the shadow pass.
  for (size_t j = 0; j < 64; j += 16) {
    if (!std::equal(a.begin() + j, a.begin() + j + 12, b.begin() + j)) return false;
  }
  return true;
}

}  // namespace

struct Tracker::State {
  Slot slots[kIds];
  std::atomic<uint64_t> boundary{1}, domain{}, losses{};
  std::atomic<uint64_t> retirements{}, cleared{};
  std::atomic<uint64_t> allocated{};
  const uint32_t capacity;
  // No clearing or allocating large buffers on a guest thread.
  std::unique_ptr<Step[]> steps;
  explicit State(bool streaming)
      : capacity(streaming ? 8 : kSteps),
        steps(std::make_unique_for_overwrite<Step[]>(capacity)) {}

  Step& At(Token t) const { return steps[(t.index - 1) % capacity]; }

  Step* Get(Token t, Stage stage) const {
    if (!t || t.index > (UINT64_MAX >> 8)) return nullptr;
    auto& step = At(t);
    return step.stamp.load() == Stamp(t, stage) ? &step : nullptr;
  }

  void Invalidate(uint32_t id) {
    if (Normal(id)) slots[id].version.fetch_add(kVersion);
    else if (id >= kIds) ++boundary;
  }

  bool Domain(uint32_t engine, uint32_t table) {
    const uint64_t next = (uint64_t(engine) << 32) | table;
    auto prior = domain.load();
    if (prior == next) return true;
    domain.compare_exchange_strong(prior, next);
    if (prior == next || !prior) return true;
    ++boundary;
    return false;
  }

  bool Retiring(const Slot& slot) const {
    return slot.destructors.load() || (slot.retiring.load() >> 32) > cleared.load();
  }

  bool Live(const Life& a) const {
    return a.version && slots[a.id].version.load() == a.version &&
           !Retiring(slots[a.id]) && a.boundary == boundary.load();
  }

  bool Linked(const Entry& e) const {
    if (!e.parent) return true;
    const auto& parent = slots[e.parent % kVersion];
    return parent.version.load() == (e.parent & ~(kVersion - 1)) &&
           !Retiring(parent) && parent.revision.load() == e.revision;
  }
};

Tracker::Tracker(bool streaming) : state_(std::make_unique<State>(streaming)) {}
Tracker::~Tracker() = default;

void Tracker::Reset() {
  state_->domain = 0;
  state_->cleared = state_->retirements.load();
  ++state_->boundary;
}

uint64_t Tracker::Losses() const { return state_->losses.load(); }

Birth Tracker::BeginBirth(Route route) const {
  Birth b;
  b.route = route;
  b.boundary = state_->boundary.load();
  return b;
}

void Tracker::Found(Birth* b, uint32_t lr, uint32_t id, uint32_t limit, uint32_t cell,
                    uint32_t r6) {
  // Even a caller outside either wrapper can reuse a formerly observed ID.
  if (!b || std::exchange(b->found, true) || !Normal(id)) {
    if (b) b->valid = false;
    state_->Invalidate(id);
    return;
  }
  auto& slot = state_->slots[id];
  const auto prior = slot.version.fetch_add(kVersion + 1);
  b->version = prior + kVersion;
  b->id = id;
  b->table = cell - 4 * id;
  b->valid = !(prior % kVersion) && !state_->Retiring(slot) && id < limit &&
             cell > 4 * id && !r6 &&
             lr == (b->route == Route::Actor ? 0x8224D240u :
                    b->route == Route::Camera ? 0x8224D448u : 0x8224CF68u);
}

void Tracker::Install(Birth& b, uint32_t lr, uint32_t engine, uint32_t id, uint32_t object,
                      uint32_t model, uint32_t installed, uint32_t table, uint32_t reloaded) {
  if (id != b.id) state_->Invalidate(id);
  b.valid = b.valid && b.route != Route::Camera && !b.installed && id == b.id && engine && object && model &&
            object == installed && b.table == table && table == reloaded &&
            lr == (b.route == Route::Actor ? 0x8224D2B4u : 0x8224CFD8u);
  b.installed = true;
  b.engine = engine;
  b.object = object;
  b.model = model;
}

bool Tracker::FinishCamera(Birth& b, uint32_t engine, uint32_t id, uint32_t object,
                           uint32_t installed, uint32_t table, uint32_t reloaded, uint32_t host) {
  b.valid = b.valid && b.route == Route::Camera && !b.installed && id == b.id &&
            engine && object && object == installed && table == b.table && table == reloaded && host;
  b.installed = true;
  b.engine = engine;
  b.object = object;
  b.model = host;
  return FinishBirth(b, id);
}

uint64_t Tracker::CameraLife(uint32_t engine, uint32_t table, uint32_t id, uint32_t object,
                             uint32_t host) const {
  if (!Normal(id)) return 0;
  auto& slot = state_->slots[id];
  if (slot.copying.test_and_set()) return 0;
  const auto a = slot.occupant;
  slot.copying.clear();
  if (a.route != Route::Camera || a.engine != engine || a.table != table || a.id != id ||
      a.object != object || (host && a.model != host) || !state_->Live(a)) return 0;
  return a.version | id;
}

bool Tracker::FinishBirth(Birth& birth, uint32_t result) {
  const auto b = std::exchange(birth, Birth{});
  if (result != b.id) state_->Invalidate(result);
  if (!b.id) return false;
  auto& slot = state_->slots[b.id];
  bool publish = b.valid && b.installed && result == b.id &&
                 slot.version.load() == b.version + 1 && !state_->Retiring(slot) &&
                 b.boundary == state_->boundary.load() && state_->Domain(b.engine, b.table);
  if (publish) {
    if (!slot.copying.test_and_set()) {
      slot.occupant = {b.boundary, b.version, b.engine, b.table, b.id, b.object, b.model, b.route};
      slot.copying.clear();
    } else {
      ++state_->losses;
      publish = false;
    }
  }
  const auto prior = slot.version.fetch_sub(1);
  return publish && prior == b.version + 1 && b.boundary == state_->boundary.load();
}

void Tracker::RequestRemoval(uint32_t engine, uint32_t id) {
  if (Normal(id)) state_->slots[id].retiring = (++state_->retirements << 32) | engine;
  state_->Invalidate(id);
}

uint64_t Tracker::Retire(uint32_t engine, uint32_t id) {
  uint64_t request = 0;
  if (Normal(id)) {
    auto& slot = state_->slots[id];
    request = slot.retiring.load();
    ++slot.destructors;
  }
  state_->Invalidate(id);
  // Only release the request observed on entry, including direct removals
  // with no queued request. A different engine's request stays pending.
  return uint32_t(request) == engine ? request : engine;
}

void Tracker::Destroyed(uint32_t engine, uint32_t id, uint64_t retirement) {
  if (Normal(id) && engine && uint32_t(retirement) == engine) {
    auto& slot = state_->slots[id];
    // A late return cannot release a newer request. A newer return cannot
    // make the slot reusable while an earlier destructor is still executing.
    slot.retiring.compare_exchange_strong(retirement, 0);
    --slot.destructors;
  }
}

Link Tracker::BeginLink(uint32_t parent, uint32_t object, uint32_t child, uint32_t bone) {
  Link link;
  if (parent >= kIds) ++state_->boundary;
  if (!Normal(parent)) return link;
  auto& slot = state_->slots[parent];
  link.parent = parent;
  link.revision = slot.revision.fetch_add(kVersion + 1);
  link.parent_version = slot.version.load();
  link.object = object;
  link.child = child;
  link.bone = bone;
  if (Normal(child)) link.child_version = state_->slots[child].version.load();
  return link;
}

void Tracker::FinishLink(Link& pending, uint32_t index, uint32_t table, uint32_t object) {
  const auto link = std::exchange(pending, Link{});
  if (!link.parent) return;
  auto& slot = state_->slots[link.parent];
  const auto next = link.revision + kVersion;
  if (index < kChildren && link.child_version && link.child != link.parent &&
      !(link.revision % kVersion) && !slot.copying.test_and_set()) {
    auto& child = state_->slots[link.child];
    if (!child.copying.test_and_set()) {
      const auto& a = slot.occupant;
      const auto& b = child.occupant;
      if (a.version == link.parent_version && b.version == link.child_version &&
          a.route == Route::Actor && b.route == Route::Rigid && a.object == link.object &&
          b.object == object && a.table == table && b.table == table && a.engine == b.engine &&
          state_->Live(a) && state_->Live(b) && slot.revision.load() == next + 1) {
        if (slot.installed != link.revision || slot.parent_version != a.version)
          std::fill_n(slot.children, kChildren, Attachment{});
        slot.children[index] = {b.version, b.id, link.bone};
        slot.parent_version = a.version;
        slot.installed = next;
      }
      child.copying.clear();
    }
    slot.copying.clear();
  }
  slot.revision.fetch_sub(1);
}

Token Tracker::Begin(uint64_t epoch, uint64_t update, uint32_t engine) {
  for (uint32_t i = 0; epoch && update && engine && i < state_->capacity; ++i) {
    const Token token{state_->allocated.fetch_add(1) + 1};
    if (!token || token.index > (UINT64_MAX >> 8)) break;
    auto& s = state_->At(token);
    uint64_t empty = 0;
    if (!s.stamp.compare_exchange_strong(empty, Stamp(token, Stage::Updating))) continue;
    s.permit = {epoch, update, engine, 0, 0, 0, 0, 0, 0};
    s.boundary = state_->boundary.load();
    s.pending = {};
    s.scope = s.dispatched = s.active = s.lists = s.size = 0;
    s.used = s.filtered = s.next_shadow = 0;
    s.first_pending = s.rows = s.received = s.known = 0;
    s.version = 0;
    s.indexed = false;
    s.counts = {};
    return token;
  }
  ++state_->losses;
  return {};
}

void Tracker::Lose(Token token) {
  if (!token) return;
  auto& stamp = state_->At(token).stamp;
  auto current = stamp.load();
  if ((current >> 8) == token.index && stamp.compare_exchange_strong(current, 0)) {
    ++state_->losses;
  }
}

bool Tracker::Release(Token token) {
  if (!token || token.index > (UINT64_MAX >> 8)) return false;
  auto expected = Stamp(token, Stage::Closed);
  return state_->At(token).stamp.compare_exchange_strong(expected, 0);
}

void Tracker::Prepare(Token token, uint32_t lr, uint32_t engine, uint32_t table, uint32_t id,
                      uint32_t offset, uint32_t object, uint32_t echo, uint32_t camera) {
  auto* s = state_->Get(token, Stage::Updating);
  if (!s) return;
  s->pending = {};
  if (lr != 0x8224B178 || !Normal(id) || offset != 4 * id || !camera || object != echo ||
      !table || engine != s->permit.engine || !state_->Domain(engine, table)) return;
  auto& slot = state_->slots[id];
  if (slot.copying.test_and_set()) {
    Lose(token);
    return;
  }
  const auto a = slot.occupant;
  const auto revision = slot.revision.load();
  slot.copying.clear();
  if (a.engine == engine && a.table == table && a.object == object && state_->Live(a)) {
    s->pending = {a, camera, 0, 0};
    s->pending.first = s->used;
    s->pending.revision = revision;
  }
}

void Tracker::PrepareChild(Token token, uint32_t parent, uint32_t object, uint32_t index,
                           uint32_t source) {
  auto* s = state_->Get(token, Stage::Updating);
  if (!s || index >= kChildren || !source) return;
  auto& root = s->pending;
  const auto& a = root.life;
  if (root.list || a.route != Route::Actor || a.object != parent || !state_->Live(a) ||
      !root.revision || root.revision % kVersion) return;
  auto& slot = state_->slots[a.id];
  if (slot.copying.test_and_set()) return;
  const auto link = slot.children[index];
  const bool installed = slot.installed == root.revision && slot.parent_version == a.version;
  slot.copying.clear();
  if (!installed || !link.version) return;
  auto& child = state_->slots[link.id];
  if (child.copying.test_and_set()) return;
  const auto b = child.occupant;
  child.copying.clear();
  if (b.version != link.version || b.object != object || !state_->Live(b) ||
      slot.revision.load() != root.revision) return;
  if (s->used == kEntries || root.children == kChildren) {
    Lose(token);
    return;
  }
  auto& e = s->entries[s->used++];
  e = {b, root.camera, 0, 0};
  e.parent = a.version | a.id;
  e.revision = root.revision;
  e.index = index;
  e.bone = link.bone;
  e.source = source;
  ++root.children;
}

void Tracker::Append(Token token, uint32_t lr, uint32_t list, uint32_t camera, uint32_t id,
                     uint32_t object) {
  auto* s = state_->Get(token, Stage::Updating);
  const bool shadow = lr == 0x8224B218;
  if (!s || (!shadow && lr != 0x8224B1F0)) return;
  // One preparation may append to either or both lists, in that order.
  const auto candidate = s->pending;
  if (shadow || candidate.list) s->pending = {};
  else s->pending.list = list;
  auto* column = s->Find(list);
  if (!list || s->used == kEntries || (!column && s->lists == kLists) ||
      (column && column->shadow != shadow)) {
    Lose(token);
    return;
  }
  if (!column) {
    column = &s->list[s->lists++];
    column->address = list;
    column->shadow = shadow;
    column->count = column->next = 0;
  }
  // Even a rejected entry consumes the ordinal observed by the draw loop.
  ++s->counts.entries;
  const auto index = s->used++;
  const auto ordinal = column->count++;
  column->entries[ordinal] = static_cast<uint16_t>(index);
  auto& entry = s->entries[index];
  entry = candidate;
  entry.ordinal = ordinal;
  entry.list = list;
  if ((!shadow && candidate.list) || candidate.camera != camera || candidate.life.id != id ||
      candidate.life.object != object || !state_->Live(candidate.life)) entry.life = {};
}

bool Tracker::Seal(Token token, Permit p) {
  auto* s = state_->Get(token, Stage::Updating);
  if (!s) return false;
  if (p.epoch != s->permit.epoch || p.update != s->permit.update ||
      p.engine != s->permit.engine || p.bank > 1 || !p.ready || !p.free || !p.stop ||
      !p.thread || s->boundary != state_->boundary.load()) {
    Lose(token);
    return false;
  }
  s->permit = p;
  for (uint32_t i = 0; i < s->used; ++i) {
    auto& e = s->entries[i];
    if (e.parent && (uint64_t(e.life.object) + 16 + 64 * p.bank != e.source ||
                     !state_->Live(e.life) || !state_->Linked(e))) e.life = {};
  }
  s->counts.omitted = s->counts.entries;
  auto expected = Stamp(token, Stage::Updating);
  return s->stamp.compare_exchange_strong(expected, Stamp(token, Stage::Ready));
}

bool Tracker::Take(Token token, Permit p) {
  auto* s = state_->Get(token, Stage::Ready);
  if (!s) return false;
  if (s->permit != p || s->boundary != state_->boundary.load()) {
    Lose(token);
    return false;
  }
  auto expected = Stamp(token, Stage::Ready);
  return s->stamp.compare_exchange_strong(expected, Stamp(token, Stage::Drawing));
}

Pass Tracker::OpenPass(Token token, uint32_t parent_lr, uint32_t lr) {
  Pass pass;
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return {};
  s->dispatched = s->active = 0;
  ++s->scope;
  if (parent_lr == 0x8224B4DC && lr == 0x8224BAD0) {
    pass.token = token;
    pass.scope = s->scope;
  }
  return pass;
}

Pass Tracker::OpenShadow(Token token, uint32_t lr, uint32_t engine, uint32_t filtered) {
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return {};
  s->dispatched = s->active = s->filtered = s->next_shadow = 0;
  ++s->scope;
  Pass pass;
  if (lr == 0x8224BE58 && engine == s->permit.engine && filtered) {
    pass.token = token;
    pass.scope = s->scope;
    pass.filtered = filtered;
  }
  return pass;
}

void Tracker::FilterShadow(Pass& pass, uint32_t list, uint32_t ordinal, uint32_t filtered) {
  auto* s = state_->Get(pass.token, Stage::Drawing);
  if (!s || pass.scope != s->scope || !pass.filtered) return;
  auto* column = s->Find(list);
  if (filtered != pass.filtered || !column || !column->shadow || ordinal < column->next ||
      ordinal >= column->count || s->filtered == kEntries || s->next_shadow) {
    pass = {};
    return;
  }
  column->next = ordinal + 1;
  // AD214 copies the item at the source ordinal to a compact vector. Every
  // successful append occupies a cell, including unknown and non-actor roots.
  s->shadow_roots[s->filtered++] = column->entries[ordinal];
}

Body Tracker::ShadowActor(Pass& pass, uint32_t filtered, uint32_t index, uint32_t count,
                          uint32_t object) {
  auto* s = state_->Get(pass.token, Stage::Drawing);
  if (!s || pass.scope != s->scope || !pass.filtered) return {};
  s->active = 0;
  if (filtered != pass.filtered || count != s->filtered || index < s->next_shadow ||
      index >= count) return {};
  s->next_shadow = index + 1;
  const auto root = s->shadow_roots[index];
  const auto& e = s->entries[root];
  --s->counts.omitted;
  if (e.life.route != Route::Actor || e.life.object != object || !state_->Live(e.life) ||
      uint64_t(e.camera) + 592 + 16 * s->permit.bank != e.list) return {};
  Body body;
  body.token = pass.token;
  body.root = body.entry = s->active = root + 1;
  body.wrapper = body.shadow = true;
  return body;
}

void Tracker::Dispatch(Pass& pass, uint32_t lr, uint32_t engine, uint32_t list,
                       uint32_t ordinal, uint32_t id, uint32_t object, uint32_t echo) {
  auto* s = state_->Get(pass.token, Stage::Drawing);
  if (!s || pass.scope != s->scope) return;
  s->dispatched = s->active = 0;
  if (pass.filtered || lr != 0x8224C104 || engine != s->permit.engine) return;
  auto* column = s->Find(list);
  if (!column || column->shadow || ordinal < column->next || ordinal >= column->count) return;
  column->next = ordinal + 1;
  --s->counts.omitted;
  const auto index = column->entries[ordinal];
  const auto& e = s->entries[index];
  if (object == echo && object == e.life.object && id == e.life.id &&
      uint64_t(e.camera) + 560 + 16 * s->permit.bank == list && state_->Live(e.life)) {
    s->dispatched = index + 1;
  }
}

Body Tracker::Consume(Pass& pass, Route route, uint32_t lr, uint32_t list, uint32_t ordinal,
                      uint32_t object) {
  auto* s = state_->Get(pass.token, Stage::Drawing);
  if (!s || pass.scope != s->scope) return {};
  const auto index = std::exchange(s->dispatched, 0u);
  if (!index || lr != 0x8224C11C) return {};
  const auto& e = s->entries[index - 1];
  if (e.list != list || e.ordinal != ordinal || e.life.object != object ||
      e.life.route != route || !state_->Live(e.life)) return {};
  Body body;
  body.token = pass.token;
  body.root = body.entry = s->active = index;
  body.wrapper = route == Route::Actor;
  return body;
}

bool Tracker::Live(const Body& body) const {
  const auto* s = state_->Get(body.token, Stage::Drawing);
  if (!s || !body || s->active != body.root) return false;
  const auto& e = s->entries[body.entry - 1];
  return state_->Live(e.life) && state_->Linked(e);
}

Body Tracker::ActorBody(Body& wrapper, uint32_t lr, uint32_t object) {
  // Consume the body call once but retain its verified root for the child loop.
  if (!wrapper.wrapper || lr != (wrapper.shadow ? 0x8229F200u : 0x8229F090u) ||
      !Live(wrapper) || state_->At(wrapper.token).entries[wrapper.entry - 1].life.object != object) {
    wrapper = {};
    return {};
  }
  wrapper.wrapper = false;
  return wrapper;
}

void Tracker::Visible(Body& actor, uint32_t lr, uint32_t parent, uint32_t object, uint32_t index,
                      uint32_t table, uint32_t visible, uint32_t shadow_model) {
  actor.child = 0;
  if (!visible || actor.wrapper || !Live(actor) || actor.entry != actor.root ||
      lr != (actor.shadow ? 0x8229F270u : 0x8229F0F4u)) return;
  const auto& s = state_->At(actor.token);
  const auto& root = s.entries[actor.root - 1];
  if (root.life.object != parent || root.life.table != table) return;
  for (uint32_t i = root.first; i < root.first + root.children; ++i) {
    const auto& e = s.entries[i];
    if (e.index != index) continue;
    if (actor.child || e.parent != (root.life.version | root.life.id) ||
        e.life.object != object || (actor.shadow && e.life.model != shadow_model) ||
        !state_->Live(e.life) || !state_->Linked(e)) {
      actor.child = 0;
      return;
    }
    actor.child = i + 1;
  }
}

Body Tracker::ChildBody(Body& actor, uint32_t lr, uint32_t parent, uint32_t object,
                        uint32_t index) {
  const auto entry = std::exchange(actor.child, 0u);
  if (!entry || !Live(actor) || lr != (actor.shadow ? 0x8229F288u : 0x8229F140u)) return {};
  const auto& s = state_->At(actor.token);
  const auto& e = s.entries[entry - 1];
  if (s.entries[actor.root - 1].life.object != parent || e.index != index ||
      e.life.object != object || !state_->Live(e.life) || !state_->Linked(e)) return {};
  Body child = actor;
  child.entry = entry;
  return child;
}

void Tracker::Select(Body& body, uint32_t lr, uint32_t object, uint32_t model, uint32_t lod) {
  if (!Live(body) || body.shadow || body.wrapper || body.selected || lr != 0x8226E3DC) {
    body = {};
    return;
  }
  const auto& a = state_->At(body.token).entries[body.entry - 1].life;
  if (object != a.object || model != a.model) {
    body = {};
    return;
  }
  body.selected = true;
  body.lod = lod;
}

std::optional<uint32_t> Tracker::NextOrder(Token token) const {
  if (auto* s = state_->Get(token, Stage::Drawing); s && s->size < kPieces) return s->size;
  return std::nullopt;
}

bool Tracker::Mesh(Token token, const Body& body, Piece piece, const World& x) {
  return Record(token, body, piece, &x);
}

bool Tracker::Insert(Token token, const Body& body, Piece piece, uint32_t lod,
                     uint32_t descriptor, uint32_t result, Registration registration) {
  if (result != 1) return false;  // No insertion. May still fall through to a mesh.
  if (lod != piece.lod || descriptor != piece.descriptor) piece.lr = 0;
  if (body && body.root != body.entry && body.token.index == token.index) {
    const auto* s = state_->Get(token, Stage::Drawing);
    if (!s || registration.source != s->entries[body.entry - 1].source) piece.lr = 0;
  }
  const bool known = Record(token, body, piece, nullptr);
  if (auto* s = state_->Get(token, Stage::Drawing)) {
    // Unidentified entries still occupy a position in the real guest lists.
    auto& sample = s->samples[s->size - 1];
    sample.registration = registration;
    sample.mesh = piece.mesh;
    sample.descriptor = descriptor;
    sample.lod = lod;
  }
  return known;
}

bool Tracker::BeginUpload(Token token, uint32_t manager, uint64_t version,
                          std::span<const Group> groups, uint32_t records) {
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return false;
  const auto begin = std::exchange(s->first_pending, s->size);
  s->rows = s->received = 0;
  if (!manager || version <= s->version || !records || records > kPieces ||
      groups.empty() || groups.size() > 200) return false;
  s->version = version;
  // The guest looks up (class, mesh, LOD) and appends a pointer. The first
  // descriptor belongs to the group. Later members can have different ones.
  uint32_t offset[201]{}, used[200]{};
  for (size_t j = 0; j < groups.size(); ++j) {
    if (!groups[j].count || groups[j].count > records - offset[j]) return false;
    offset[j + 1] = offset[j] + groups[j].count;
  }
  if (offset[groups.size()] != records) return false;
  size_t seen = 0;
  uint32_t assigned = 0;
  for (uint32_t i = begin; i < s->size; ++i) {
    const auto& sample = s->samples[i];
    if (!sample.instance) continue;
    if (sample.registration.manager != manager || !sample.registration.source || !sample.mesh)
      return false;
    size_t g = 0;
    for (; g < groups.size(); ++g) {
      const auto& group = groups[g];
      if (group.category == sample.registration.category && group.mesh == sample.mesh &&
          group.lod == sample.lod) break;
    }
    if (g == groups.size() || g > seen || used[g] == groups[g].count) return false;
    if (g == seen) {
      if (groups[g].descriptor != sample.descriptor) return false;
      ++seen;
    }
    s->sorted[offset[g] + used[g]++] = static_cast<uint16_t>(i);
    ++assigned;
  }
  if (assigned != records || seen != groups.size()) return false;
  s->rows = records;
  return true;
}

bool Tracker::Upload(Token token, uint64_t version, uint32_t index, uint32_t source,
                     uint32_t physical, const World& bytes) {
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return false;
  if (version != s->version || index != s->received || index >= s->rows ||
      source != s->samples[s->sorted[index]].registration.source ||
      (physical & 3) || physical > 0x20000000u - 64u ||
      (index && physical != s->samples[s->sorted[index - 1]].physical + 64u)) {
    s->rows = 0;
    return false;
  }
  auto& sample = s->samples[s->sorted[index]];
  sample.x = bytes;
  sample.physical = physical;
  if (++s->received == s->rows) {
    for (uint32_t i = 0; i < s->rows; ++i) s->samples[s->sorted[i]].upload = version;
    s->rows = 0;
  }
  return true;
}

bool Tracker::Record(Token token, const Body& body, Piece piece, const World* x) {
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return false;
  if (s->size == kPieces) {
    Lose(token);
    return false;
  }
  auto& sample = s->samples[s->size++];
  sample.instance = !x;
  sample.entry = 0;
  sample.upload = 0;
  sample.registration = {};
  if (x) ++s->counts.meshes;
  else ++s->counts.insertions;
  if (body.token.index != token.index || !Live(body) || !piece.mesh ||
      piece.object != s->entries[body.entry - 1].life.object ||
      piece.offset != uint64_t(piece.index) * 4) return false;
  if (body.shadow) {
    // EC70 has no E3DC. Only child insertions can be confirmed at Close.
    if (x || body.entry == body.root || piece.lr != 0x8226EDB8 || piece.descriptor) return false;
  } else if (!body.selected || piece.lr != (x ? 0x8226E5ECu : 0x8226E4DCu) ||
             !piece.descriptor || piece.lod != body.lod) return false;
  sample.entry = body.entry;
  sample.root = body.root;
  sample.shadow = body.shadow;
  sample.color = 0;
  sample.part = piece.index;
  sample.descriptor = piece.descriptor;
  sample.mesh = piece.mesh;
  sample.lod = piece.lod;
  if (x) sample.x = *x;
  return true;
}

bool Tracker::Close(Token token, uint64_t epoch, uint32_t uploaded) {
  auto* s = state_->Get(token, Stage::Drawing);
  if (!s) return false;
  // Freeze eligibility once per owner, across every list and piece. Reuse
  // the as-yet empty ranking array as a bounded table until the host drain.
  // A concurrent retirement must not turn a duplicate into a unique sample.
  static_assert(kEntries < kPieces && kEntries <= UINT16_MAX);
  std::fill_n(s->sorted, kPieces, uint16_t{});
  for (uint32_t i = 0; i < s->used; ++i) {
    auto& entry = s->entries[i];
    const auto& a = entry.life;
    if (!a.version) continue;
    uint32_t pos = a.id % kPieces;
    while (s->sorted[pos]) {
      const auto& seen = s->entries[s->sorted[pos] - 1];
      if (seen.life.id == a.id && seen.life.version == a.version) {
        entry.live_at_close = seen.live_at_close;
        if (!entry.parent) entry.revision = seen.revision;
        break;
      }
      pos = (pos + 1) % kPieces;
    }
    if (!s->sorted[pos]) {
      entry.live_at_close = state_->Live(a);
      if (!entry.parent) entry.revision = state_->slots[a.id].revision.load();
      s->sorted[pos] = static_cast<uint16_t>(i + 1);
    }
  }
  // Both camera lists reference the same sealed U child. Index principal
  // instances by this observation, never by the order of either draw loop.
  std::fill_n(s->sorted, s->used, uint16_t{});
  for (uint32_t i = 0; i < s->size; ++i) {
    auto& sample = s->samples[i];
    if (!sample.entry) continue;
    const auto& root = s->entries[sample.root - 1];
    const auto& e = s->entries[sample.entry - 1];
    if (!e.live_at_close || !root.live_at_close || (e.parent && e.revision != root.revision)) {
      sample.entry = 0;
    } else if (sample.instance && !sample.shadow && sample.entry != sample.root) {
      sample.color = std::exchange(s->sorted[sample.entry - 1], uint16_t(i + 1));
    }
  }
  for (uint32_t i = 0; i < s->size; ++i) {
    auto& sample = s->samples[i];
    if (sample.entry && sample.shadow) {
      for (auto j = s->sorted[sample.entry - 1]; j; j = s->samples[j - 1].color) {
        const auto& main = s->samples[j - 1];
        if (main.part != sample.part || main.mesh != sample.mesh || main.lod != sample.lod ||
            main.registration.manager != sample.registration.manager ||
            main.registration.category != sample.registration.category ||
            main.registration.source != sample.registration.source) continue;
        if (sample.color || !sample.upload || !main.upload || main.upload == sample.upload ||
            !SameInstancePose(main.x, sample.x)) {
          sample.color = 0;
          break;
        }
        sample.color = j;
      }
      if (!sample.color) sample.entry = 0;
    }
    if (!sample.entry) {
      ++s->counts.unknown;
    } else if (sample.instance) {
      ++s->counts.instance_candidates;
      if (sample.upload) ++s->counts.linked;
    }
  }
  if (s->counts.linked > uploaded) {
    Lose(token);
    return false;
  }
  s->counts.unlinked_uploads = uploaded - s->counts.linked;
  if (s->boundary != state_->boundary.load() || s->permit.epoch != epoch) {
    Lose(token);
    return false;
  }
  auto expected = Stamp(token, Stage::Drawing);
  return s->stamp.compare_exchange_strong(expected, Stamp(token, Stage::Closed));
}

std::optional<Emission> Tracker::EmissionAt(Token token, uint32_t order) const {
  const auto* s = state_->Get(token, Stage::Closed);
  if (!s || order >= s->size) return std::nullopt;
  const auto& sample = s->samples[order];
  Emission result{sample.instance, std::nullopt};
  if (sample.entry) result.ordinal = s->entries[sample.root - 1].ordinal;
  return result;
}

Counts Tracker::Resolve(Token previous, Token current, const Turn& turn, std::span<Motion> output) {
  auto* s = state_->Get(current, Stage::Closed);
  if (!s) return {.lost = true};
  auto* prior = state_->Get(previous, Stage::Closed);
  if (prior && (s->boundary != prior->boundary || !Adjacent(prior->permit, s->permit))) {
    prior = nullptr;
  }
  if (prior) prior->Index();
  s->Index();
  Counts counts = s->counts;
  uint32_t last_id = 0, cursor = 0;
  uint64_t last_version = 0;
  for (uint32_t i = 0; i < s->known; ++i) {
    const auto order = s->sorted[i];
    const auto& sample = s->samples[order];
    const auto& entry = s->entries[sample.entry - 1];
    const auto& a = entry.life;
    if (last_id != a.id || last_version != a.version) {
      ++counts.owners;
      last_id = a.id;
      last_version = a.version;
    }
    if (sample.instance && !sample.upload) continue;
    if (!sample.instance) ++counts.discarded;
    if (!prior || !s->Unique(i)) continue;
    const auto key = s->Key(order);
    while (cursor < prior->known && prior->Key(prior->sorted[cursor]) < key) ++cursor;
    if (cursor == prior->known || prior->Key(prior->sorted[cursor]) != key ||
        !prior->Unique(cursor)) continue;

    const auto& before = prior->samples[prior->sorted[cursor]];
    if (sample.instance) {
      if (!before.upload) continue;
      ++counts.instance_pairs;
    } else if (before.x != sample.x) {
      ++counts.changed;
    }
    if (turn.exact()) continue;
    // The camera here discriminates candidate lists only. Nothing from
    // this private computation enters the set of verified view inputs.
    const Owner owner{s->permit.epoch, a.version | a.id, a.object, a.model, sample.part,
                      (uint64_t(sample.shadow) << 32) | entry.camera, sample.lod};
    Pose from{owner, Decode(before.x)}, to{owner, Decode(sample.x)};
    if (sample.instance) {
      // The twelve spatial components are the numerical candidate. Preserve
      // the four auxiliary words of K verbatim. A consumer must still prove
      // the effective shader uses this record as an affine instance.
      for (size_t j : {3u, 7u, 11u}) from.world[j] = to.world[j] = 0;
      from.world[15] = to.world[15] = 1;
    }
    const auto world = Interpolate(from, to, turn);
    if (!world) continue;
    bool from_start = false, from_end = false;
    for (size_t j = 12; j <= 14; ++j) {
      from_start |= (*world)[j] != from.world[j];
      from_end |= (*world)[j] != to.world[j];
    }
    // Interpolate checks finite affine inputs and representable outputs.
    std::optional<InstanceMotion> instance;
    if (sample.instance) {
      auto variant = sample.x;
      if (!PatchInstance(variant, *world)) continue;
      ++counts.instance_interiors;
      if (from_start && from_end) ++counts.instance_moved;
      if (counts.written < output.size())
        instance = InstanceMotion{sample.upload, sample.physical, sample.x, variant};
    } else {
      --counts.discarded;
      ++counts.intermediate;
      if (from_start && from_end) ++counts.moved;
    }
    if (counts.written < output.size()) {
      output[counts.written++] = {s->entries[sample.root - 1].ordinal, order, *world, instance,
                                  prior->sorted[cursor], owner, to.world};
    }
  }
  return counts;
}

}  // namespace n3::fps60::actors
