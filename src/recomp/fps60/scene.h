#pragma once

#include "fps60/actors.h"

namespace n3::fps60::scene {

constexpr uint32_t kNoOrder = UINT32_MAX;
constexpr uint32_t kMain = 0x8224B4D4, kShadow = 0x8224BE2C;
constexpr size_t kPalette = 50, kMaterials = 8;

struct Identity {
  uint64_t epoch{}, update{}, draw{}, swap{};
  uint32_t serial{};
  bool operator==(const Identity&) const = default;
};

struct Binding {
  uint32_t mesh{}, effect{}, technique{}, object{}, part{}, lod{};
  uint32_t piece{}, piece_index{}, source{};  // Matrix map, submesh ordinal and setter site.
  uint32_t occurrence{};
  bool operator==(const Binding&) const = default;
};

struct Joint {
  uint32_t index{}, bone{};  // Both remaps. UINT32_MAX in bone denotes the rigid entry.
  Matrix view_space;
};

enum class Form : uint32_t { World, WorldView, WorldClip, View, Projection, ViewClip };

struct Parameter {
  Form form;
  uint32_t base, columns;
  Matrix value;  // Actual 4x4 argument of this use's setter, not recomputed from K.
};

struct Packet {
  uint32_t address{}, header{}, order = kNoOrder;
  Binding binding;
  CameraFrame lens{};
  Matrix world{};
  uint32_t palette_base{};
  uint32_t instance_start{}, instance_size{};
};

struct Changes {
  uint32_t columns{}, bones{}, moved{}, parameters{}, different{};
  bool known{}, unsupported{}, inconsistent{}, root_moved{};
  uint32_t instance_start{}, instance_size{};
};

struct Summary {
  uint32_t draws{}, palettes{}, interpolated{}, translations{}, materials{}, rejected{};
  uint32_t remapped{}, instances{};
  bool valid{};
  uint32_t failure{}, packets{}, joints{};
  CameraIssue camera{};
  uint32_t ordered{}, associated{}, paired{}, partial{}, roots{}, root_moved{};
  uint32_t unview{}, prior_view{}, invalid_field{}, unresolved{}, color_pairs{};
};

// One writer until Seal. After that, read-only until the CP releases the slot.
// Each occurrence is addressed by its actual PM4 header, including repeated tiles.
class Frame {
 public:
  Frame();
  ~Frame();
  void Begin(Identity key);
  bool Camera(CameraFrame main);
  bool Add(const Packet& packet, std::span<const Joint> joints,
           std::span<const Parameter> parameters);
  Summary Seal(const Frame* previous, std::span<const actors::Motion> motion,
               uint64_t swap, Batch schedule);
  // 'registers' is a private, dense copy of the effective VS register file.
  // Changes are applied only after checking the entire use against the writer.
  Changes Patch(uint32_t address, uint32_t header, bool dynamic,
                std::span<const uint64_t, 4> used, std::span<uint32_t, 1024> registers) const;
  Identity Key() const;
  Batch Schedule() const;
  std::span<const actors::InstanceMotion> Instances() const;
  void Reject();
 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

}  // namespace n3::fps60::scene
