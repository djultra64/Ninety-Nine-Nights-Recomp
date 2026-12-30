#pragma once

#include "fps60/pose.h"

#include <memory>

namespace n3::fps60::actors {

// Values only. Addresses are equality witnesses, never dereferenced.
enum class Route { Actor, Rigid, Camera };
using World = std::array<std::byte, 64>;  // The existing console-order copy of X.

struct Permit {
  uint64_t epoch, update;
  uint32_t engine, ready, free, stop, thread, bank, serial;
  bool operator==(const Permit&) const = default;
};

struct Piece {
  uint32_t lr, object, index, offset, lod, descriptor, mesh;
};

struct Token {
  uint64_t index = 0;  // Serial, never reused even when its storage is recycled.
  explicit operator bool() const { return index != 0; }
};

struct Birth {
 private:
  friend class Tracker;
  Route route{};
  uint64_t boundary = 0, version = 0;
  uint32_t id = 0, table = 0, engine = 0, object = 0, model = 0;
  bool found = false, valid = false, installed = false;
};

struct Pass {
 private:
  friend class Tracker;
  Token token;
  uint32_t scope = 0, filtered = 0;
};

struct Link {
 private:
  friend class Tracker;
  uint64_t parent_version = 0, child_version = 0, revision = 0;
  uint32_t parent = 0, object = 0, child = 0, bone = 0;
};

struct Body {
  explicit operator bool() const { return entry != 0; }

 private:
  friend class Tracker;
  Token token;
  uint32_t entry = 0, root = 0, child = 0, lod = 0;
  bool wrapper = false, selected = false, shadow = false;
};

struct Counts {
  uint32_t entries = 0, omitted = 0, meshes = 0, insertions = 0, instance_candidates = 0;
  uint32_t unlinked_uploads = 0, owners = 0, unknown = 0, discarded = 0;
  uint32_t changed = 0, intermediate = 0, moved = 0, written = 0;
  uint32_t linked = 0, instance_pairs = 0, instance_interiors = 0, instance_moved = 0;
  bool lost = false;
};

struct Registration {
  uint32_t manager = 0, category = 0, source = 0;
};

struct Group {
  uint32_t category, mesh, descriptor, lod, count;
};

struct InstanceMotion {
  uint64_t upload;
  uint32_t address;
  World original, variant;
};

struct Motion {
  uint32_t ordinal, order;  // U list ordinal and D emission order, both zero-based.
  Matrix world;
  std::optional<InstanceMotion> instance;
  // The matching draw in the previous step may have a different ordinal.
  uint32_t prior_order;
  Owner owner;
  Matrix original;
};

struct Emission {
  bool instance;
  std::optional<uint32_t> ordinal;  // Unknown owners still occupy their D position.
};

// One per enabled control. One writer per U block, then one D consumer.
// Independent blocks and lifetime hooks may run concurrently. No guest waits.
class Tracker {
 public:
  explicit Tracker(bool streaming = false);
  ~Tracker();
  void Reset();
  uint64_t Losses() const;

  Birth BeginBirth(Route route) const;
  void Found(Birth* birth, uint32_t lr, uint32_t id, uint32_t limit, uint32_t cell, uint32_t r6);
  void Install(Birth& birth, uint32_t lr, uint32_t engine, uint32_t id, uint32_t object,
               uint32_t model, uint32_t installed, uint32_t table, uint32_t reloaded);
  bool FinishBirth(Birth& birth, uint32_t result);
  bool FinishCamera(Birth& birth, uint32_t engine, uint32_t id, uint32_t object,
                    uint32_t installed, uint32_t table, uint32_t reloaded, uint32_t host);
  uint64_t CameraLife(uint32_t engine, uint32_t table, uint32_t id, uint32_t object,
                      uint32_t host = 0) const;
  // DE10 requests removal. Only 51D38 surrounds an actual destructor.
  void RequestRemoval(uint32_t engine, uint32_t id);
  uint64_t Retire(uint32_t engine, uint32_t id);
  void Destroyed(uint32_t engine, uint32_t id, uint64_t retirement);
  // Command 16 appends at the actual index returned by the installer. A
  // compaction holds an edit open with no child until both arrays have moved.
  Link BeginLink(uint32_t parent, uint32_t object, uint32_t child, uint32_t bone);
  void FinishLink(Link& link, uint32_t index, uint32_t table, uint32_t object);

  Token Begin(uint64_t epoch, uint64_t update, uint32_t engine);
  void Prepare(Token token, uint32_t lr, uint32_t engine, uint32_t table, uint32_t id,
               uint32_t offset, uint32_t object, uint32_t echo, uint32_t camera);
  void PrepareChild(Token token, uint32_t parent, uint32_t object, uint32_t index, uint32_t source);
  void Append(Token token, uint32_t lr, uint32_t list, uint32_t camera, uint32_t id,
              uint32_t object);
  bool Seal(Token token, Permit permit);
  bool Take(Token token, Permit permit);
  // Exclusive owner only. Never cancel a step while its reader is still using it.
  void Lose(Token token);
  // Sole reader after Close, once all needed poses have been copied out.
  bool Release(Token token);

  Pass OpenPass(Token token, uint32_t parent_lr, uint32_t lr);
  Pass OpenShadow(Token token, uint32_t lr, uint32_t engine, uint32_t filtered);
  void FilterShadow(Pass& pass, uint32_t list, uint32_t ordinal, uint32_t filtered);
  Body ShadowActor(Pass& pass, uint32_t filtered, uint32_t index, uint32_t count, uint32_t object);
  void Dispatch(Pass& pass, uint32_t lr, uint32_t engine, uint32_t list, uint32_t ordinal,
                uint32_t id, uint32_t object, uint32_t echo);
  Body Consume(Pass& pass, Route route, uint32_t lr, uint32_t list, uint32_t ordinal,
               uint32_t object);
  Body ActorBody(Body& wrapper, uint32_t lr, uint32_t object);
  void Visible(Body& actor, uint32_t lr, uint32_t parent, uint32_t object, uint32_t index,
               uint32_t table, uint32_t visible, uint32_t shadow_model);
  Body ChildBody(Body& actor, uint32_t lr, uint32_t parent, uint32_t object, uint32_t index);
  void Select(Body& body, uint32_t lr, uint32_t object, uint32_t model, uint32_t lod);
  bool Live(const Body& body) const;
  std::optional<uint32_t> NextOrder(Token token) const;
  bool Mesh(Token token, const Body& body, Piece piece, const World& x);
  bool Insert(Token token, const Body& body, Piece piece, uint32_t lod,
              uint32_t descriptor, uint32_t result, Registration registration = {});
  bool BeginUpload(Token token, uint32_t manager, uint64_t version,
                   std::span<const Group> groups, uint32_t records);
  bool Upload(Token token, uint64_t version, uint32_t index, uint32_t source,
              uint32_t physical, const World& bytes);
  bool Close(Token token, uint64_t epoch, uint32_t uploaded);

  // Closed steps only, on a single reader. Empty previous means a new history.
  // An upload associates a record with a registration. It does not prove
  // a later vertex fetch, a pass, a palette or any visible change.
  std::optional<Emission> EmissionAt(Token token, uint32_t order) const;
  Counts Resolve(Token previous, Token current, const Turn& turn, std::span<Motion> output);

 private:
  struct State;
  std::unique_ptr<State> state_;
  bool Record(Token token, const Body& body, Piece piece, const World* x);
};

}  // namespace n3::fps60::actors
