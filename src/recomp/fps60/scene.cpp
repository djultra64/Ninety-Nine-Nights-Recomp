// Private per-draw substitutions. The exact command stream is never edited.
#include "fps60/scene.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <vector>

namespace n3::fps60::scene {
namespace {
constexpr size_t kPackets = 2048, kJoints = 32768, kParameters = 8192, kOrders = 4096;

bool Valid(const Matrix& matrix) {
  return std::ranges::all_of(matrix, [](float f) { return std::isfinite(f); });
}

bool Affine(const Matrix& matrix) {
  return matrix[3] == 0 && matrix[7] == 0 && matrix[11] == 0 && matrix[15] == 1 &&
         Valid(matrix);
}

bool Near(const Matrix& a, const Matrix& b, uint32_t columns = 4) {
  for (size_t i = 0; i < 16; ++i) {
    if (i % 4 >= columns) continue;
    if (!std::isfinite(a[i]) || !std::isfinite(b[i]) ||
        std::abs(a[i] - b[i]) > 3e-5f * std::max(1.f, std::abs(b[i]))) return false;
  }
  return true;
}

// Solve G * V = T using the actual linear block of V. Even a sub-ulp scale
// error in a rigid view can be visible after multiplying distant translations.
// A view and its skinning output may round w independently. World roots,
// projective terms and the three columns read by the shader stay strict.
struct Undo {
  const Matrix& v;
  double inverse[3][3]{};
  const bool lens;
  bool valid = false;

  explicit Undo(const Matrix& value, bool is_view = false) : v(value), lens(is_view) {
    if (lens) {
      if (v[3] || v[7] || v[11] || !Valid(v) ||
          std::abs(v[15] - 1) > 12 * std::numeric_limits<float>::epsilon()) return;
    } else if (!Affine(v)) return;
    double scale = 1;
    for (size_t i = 0; i < 3; ++i) {
      const size_t y = (i + 1) % 3, z = (i + 2) % 3;
      double norm = 0;
      for (size_t j = 0; j < 3; ++j) {
        const size_t b = (j + 1) % 3, c = (j + 2) % 3;
        inverse[i][j] = double(v[4*y+b]) * v[4*z+c] - double(v[4*y+c]) * v[4*z+b];
        norm += double(v[4*i+j]) * v[4*i+j];
      }
      if (norm <= 1e-12) return;
      scale *= std::sqrt(norm);
    }
    const double det = v[0]*inverse[0][0] + v[1]*inverse[0][1] + v[2]*inverse[0][2];
    if (!(det > 1e-6 * scale)) return;
    for (auto& row : inverse) for (double& x : row) x /= det;
    valid = true;
  }

  bool Apply(const Matrix& t, Matrix& g) const {
    if (!valid || t[3] || t[7] || t[11] || !Valid(t)) return false;
    if (t[15] != v[15] && (!lens ||
        std::abs(t[15] - v[15]) > 12 * std::numeric_limits<float>::epsilon())) return false;
    for (size_t row = 0; row < 16; row += 4) {
      for (size_t col = 0; col < 3; ++col) {
        double sum = 0;
        for (size_t j = 0; j < 3; ++j) {
          sum += (double(t[row+j]) - (row == 12 ? v[12+j] : 0.f)) * inverse[col][j];
        }
        if (std::abs(sum) > std::numeric_limits<float>::max()) return false;
        g[row+col] = float(sum);
      }
      g[row+3] = row == 12 ? 1.f : 0.f;
      for (size_t col = 0; col < 3; ++col) {
        double sum = 0, magnitude = 0;
        for (size_t j = 0; j < 4; ++j) {
          const double term = double(g[row+j]) * v[4*j+col];
          sum += term;
          magnitude += std::abs(term);
        }
        const double bound = 3e-5 * std::max(1., std::abs(double(t[row+col]))) +
                             4 * std::numeric_limits<float>::epsilon() * magnitude;
        if (std::abs(sum - t[row+col]) > bound) return false;
      }
    }
    return true;
  }
};

struct Row {
  Packet packet;
  uint32_t joints, count, parameters, fields;
  uint32_t color_order = kNoOrder;
  uint32_t subject = kNoOrder, moving = 0;
  bool apply = false, root_moved = false;
};
struct Bone {
  Joint joint;
  Matrix replacement;
  bool moved = false;
};
struct Field {
  Parameter parameter;
  Matrix replacement;
  bool apply = false;
};
bool SameLens(const CameraFrame& a, const CameraFrame& b) {
  return a.generation == b.generation && a.pass == b.pass && a.view == b.view &&
         a.projection == b.projection && a.combined == b.combined;
}
Matrix Value(Form form, const Matrix& world, const CameraFrame& camera) {
  switch (form) {
    case Form::World: return world;
    case Form::WorldView: return Multiply(world, camera.view);
    case Form::WorldClip: return Multiply(world, camera.combined);
    case Form::View: return camera.view;
    case Form::Projection: return camera.projection;
    case Form::ViewClip: return camera.combined;
  }
  return {};
}
}  // namespace

struct Frame::Data {
  Identity id{};
  CameraFrame main{};
  Batch schedule{};
  bool sealed = false, rejected = false, ready = false;
  std::vector<Row> rows;
  std::vector<Bone> bones;
  std::vector<Field> fields;
  std::vector<actors::InstanceMotion> instances;
  Data() {
    rows.reserve(kPackets);
    bones.reserve(kJoints);
    fields.reserve(kParameters);
    instances.reserve(kOrders);
  }
};

Frame::Frame() : data_(std::make_unique<Data>()) {}
Frame::~Frame() = default;

void Frame::Begin(Identity key) {
  auto& d = *data_;
  d.id = key;
  d.main = {};
  d.schedule = {};
  d.rows.clear();
  d.bones.clear();
  d.fields.clear();
  d.instances.clear();
  d.sealed = d.ready = false;
  d.rejected = !key.epoch || !key.draw || !key.update || key.swap != 0;
}

void Frame::Reject() { data_->rejected = true; }

bool Frame::Camera(CameraFrame main) {
  auto& d = *data_;
  if (d.sealed || d.main.generation || main.epoch != d.id.epoch || main.step != d.id.serial ||
      !main.generation || main.pass != kMain) {
    Reject();
    return false;
  }
  d.main = main;
  return true;
}

bool Frame::Add(const Packet& packet, std::span<const Joint> joints,
                std::span<const Parameter> parameters) {
  auto& d = *data_;
  if (d.sealed || d.rejected || !packet.address || (packet.address & 3) ||
      (packet.header != 0xc0032201 && packet.header != 0xc0012201) ||
      (packet.order >= kOrders && packet.order != kNoOrder) ||
      packet.lens.epoch != d.id.epoch || packet.lens.step != d.id.serial ||
      joints.size() > kPalette || parameters.size() > kMaterials ||
      uint64_t(packet.palette_base) + 3 * joints.size() > 256 ||
      d.rows.size() >= kPackets || d.bones.size() + joints.size() > kJoints ||
      d.fields.size() + parameters.size() > kParameters) {
    Reject();
    return false;
  }
  for (auto& field : parameters) {
    if (!field.columns || field.columns > 4 || field.base > 256 - field.columns) {
      Reject();
      return false;
    }
  }
  d.rows.push_back({packet, uint32_t(d.bones.size()), uint32_t(joints.size()),
                    uint32_t(d.fields.size()), uint32_t(parameters.size())});
  for (const auto& bone : joints) d.bones.push_back({bone, bone.view_space});
  for (const auto& field : parameters) d.fields.push_back({field, field.value});
  return true;
}

Identity Frame::Key() const { return data_->id; }
Batch Frame::Schedule() const { return data_->schedule; }
std::span<const actors::InstanceMotion> Frame::Instances() const { return data_->instances; }
Summary Frame::Seal(const Frame* previous, std::span<const actors::Motion> motion,
                    uint64_t swap, Batch schedule) {
  auto& d = *data_;
  Summary out{};
  out.packets = uint32_t(d.rows.size());
  out.joints = uint32_t(d.bones.size());
  out.failure = !d.main.generation ? 1 : 2;
  if (d.sealed || !swap || !d.main.generation) d.rejected = true;
  d.sealed = true;
  d.id.swap = swap;
  d.schedule = schedule;
  if (d.rejected) return out;
  std::ranges::sort(d.rows, {}, [](const Row& r) { return r.packet.address; });
  for (size_t i = 1; i < d.rows.size(); ++i) {
    if (d.rows[i - 1].packet.address == d.rows[i].packet.address) {
      Reject();  // Two claims on one address cannot be distinguished across tile replays.
      out.failure = 3;
      return out;
    }
  }
  // Resolve shadow occurrences through the same live object, part, mesh, LOD
  // and root matrix. Color and shadow can arrive in either order.
  for (auto& r : d.rows) {
    const auto& p = r.packet;
    if (p.lens.pass == kMain) {
      if (SameLens(p.lens, d.main)) r.color_order = p.order;
      continue;
    }
    if (p.lens.pass != kShadow || !p.binding.object || !p.binding.mesh) continue;
    for (const auto& color : d.rows) {
      const auto& q = color.packet;
      if (q.lens.pass != kMain || q.order == kNoOrder ||
          p.binding.object != q.binding.object || p.binding.mesh != q.binding.mesh ||
          p.binding.part != q.binding.part || p.binding.lod != q.binding.lod ||
          p.world != q.world || !SameLens(q.lens, d.main)) continue;
      if (r.color_order != kNoOrder && r.color_order != q.order) {
        r.color_order = kNoOrder;
        break;
      }
      r.color_order = q.order;
    }
  }
  out.failure = 4;
  if (!previous || previous == this || !schedule.valid || schedule.restart ||
      !schedule.count || schedule.count > 2 || schedule.turns[0].exact() ||
      (schedule.count == 2 && !schedule.turns[1].exact())) return out;
  const auto& old = *previous->data_;
  out.failure = 5;
  if (!old.sealed || old.rejected || old.id.epoch != d.id.epoch ||
      old.id.update >= d.id.update || uint64_t(old.id.serial) + 1 != d.id.serial) return out;
  const auto& phase = schedule.turns[0];
  std::array<float, 257> depths;
  size_t n = 0;
  const auto& v = d.main.view;
  for (const auto& m : motion) {
    if (m.instance || m.owner.epoch != d.id.epoch || !m.owner.generation) continue;
    const auto& t = m.original;
    const float z = (t[12]*v[2] + t[13]*v[6] + t[14]*v[10] + v[14]) * d.main.projection[11];
    if (z > 0 && std::isfinite(z)) depths[n++] = z;
    if (n == depths.size()) break;
  }
  out.failure = 6;
  if (!n) return out;
  std::nth_element(depths.begin(), depths.begin() + n/2, depths.begin() + n);
  const auto camera = InterpolateCamera(old.main, d.main, phase, depths[n/2], &out.camera);
  out.failure = 7;
  if (!camera) return out;
  out.failure = 8;
  // Index only for this call. The motion spans are owned by D.
  std::array<const actors::Motion*, kOrders> orders{};
  for (const auto& m : motion) {
    if (m.order >= kOrders || m.prior_order >= kOrders || orders[m.order] ||
        m.owner.epoch != d.id.epoch || !m.owner.generation) return out;
    orders[m.order] = &m;
    if (m.instance) d.instances.push_back(*m.instance);
  }
  out.instances = uint32_t(d.instances.size());
  // A single skeleton can span several submeshes, materials and passes.
  // Choose one fallback for all its authenticated occurrences. The lifetime
  // and the two transforms must agree, even for two parts of the same actor.
  std::array<bool, kOrders> root_only{};
  uint32_t matched_color = 0;
  for (auto& r : d.rows) {
    const auto& p = r.packet;
    const auto& b = p.binding;
    const bool color = p.lens.pass == kMain && SameLens(p.lens, d.main);
    if (!p.lens.generation || (!color && p.lens.pass != kShadow)) continue;
    const auto& lens = color ? *camera : p.lens;
    auto* m = r.color_order != kNoOrder ? orders[r.color_order] : nullptr;
    out.ordered += r.count && m;
    if (m && (m->instance || m->owner.object != b.object || m->owner.part != b.part ||
              m->owner.lod != b.lod || m->original != p.world)) m = nullptr;
    const Row* before = nullptr;
    if (m && r.count) {
      ++out.associated;
      for (const auto& a : old.rows) {
        const auto& src = a.packet;
        if (a.color_order != m->prior_order || src.lens.pass != p.lens.pass ||
            src.lens.generation != p.lens.generation || src.binding != b ||
            a.count != r.count || src.palette_base != p.palette_base) continue;
        if (before) { before = nullptr; break; }
        before = &a;
      }
      if (before) {
        for (uint32_t i = 0; i < r.count; ++i) {
          const auto& a = old.bones[before->joints + i].joint;
          const auto& q = d.bones[r.joints + i].joint;
          if (a.index != q.index || a.bone != q.bone) { before = nullptr; break; }
        }
      }
    }

    if (r.count && !before) m = nullptr;
    out.paired += before != nullptr;
    out.color_pairs += color && before;
    const Undo view(p.lens.view, true);
    const Undo prev(before ? before->packet.lens.view : p.lens.view, true);
    bool ok = true;
    uint32_t moving = 0, interpolated = 0, fields = 0;
    for (uint32_t i = 0; i < r.count; ++i) {
      auto& bone = d.bones[r.joints + i];
      const auto& t = bone.joint.view_space;
      Matrix world;
      if (!view.Apply(t, world)) { ++out.unview; ok = false; break; }
      if (before) {
        const auto& prior = old.bones[before->joints + i].joint;
        Matrix from;
        if (prev.Apply(prior.view_space, from)) {
          if (const auto middle = InterpolateJoint({m->owner, from}, {m->owner, world}, phase)) {
            ++interpolated;
            double da = 0, db = 0;
            for (size_t j = 12; j < 15; ++j) {
              da += std::abs((*middle)[j] - from[j]);
              db += std::abs((*middle)[j] - world[j]);
            }
            bone.moved = std::min(da, db) > 1e-4;
            moving += bone.moved;
            world = *middle;
          }
        } else ++out.prior_view;
      }
      bone.replacement = Multiply(world, lens.view);
      if (!Valid(bone.replacement)) { ok = false; break; }
    }
    if (ok && before) {
      r.moving = moving;
      r.subject = m->order;
      for (const auto& part : motion) {
        if (&part == m) break;
        if (!part.instance && part.owner.generation == m->owner.generation &&
            part.owner.object == m->owner.object && part.owner.model == m->owner.model &&
            part.original == m->original && part.world == m->world) {
          r.subject = part.order;
          break;
        }
      }
      double da = 0, db = 0;
      for (size_t j = 12; j < 15; ++j) {
        da += std::abs(m->world[j] - before->packet.world[j]);
        db += std::abs(m->world[j] - p.world[j]);
      }
      r.root_moved = std::min(da, db) > 1e-4;
      if (interpolated != r.count) {
        ++out.unresolved;
        out.partial += interpolated;
        root_only[r.subject] = true;
      }
    }
    for (uint32_t i = 0; i < r.fields && ok; ++i) {
      auto& field = d.fields[r.parameters + i];
      const auto& param = field.parameter;
      if (!Near(Value(param.form, p.world, p.lens), param.value, param.columns)) {
        ++out.invalid_field;
        ok = false;
        break;
      }
      field.replacement = Value(param.form, m ? m->world : p.world, lens);
      if (!Valid(field.replacement)) { ok = false; break; }
      field.apply = true;
      ++fields;
    }
    if (!ok) { ++out.rejected; continue; }
    if (!r.count && !fields && !p.instance_size) continue;
    r.apply = true;
    ++out.draws;
    out.palettes += r.count != 0;
    out.materials += fields;
    out.remapped += before && before->packet.order != p.order;
  }
  for (auto& r : d.rows) {
    if (!r.apply || r.subject == kNoOrder) continue;
    const auto& p = r.packet;
    const bool color = p.lens.pass == kMain;
    if (!root_only[r.subject]) {
      r.root_moved = false;
      out.interpolated += r.count;
      out.translations += r.moving;
      matched_color += color;
      continue;
    }
    // Rebuild every joint from K, even if it was individually invertible.
    // A shared joint must receive the same pose in each part of the mesh.
    const auto& root_world = orders[r.color_order]->world;
    const Undo view(p.lens.view, true), root(p.world);
    out.failure = 12;  // 10 and 11 identify handoff failures before Frame::Seal.
    if (!root.valid || !Affine(root_world)) return out;
    const Matrix& target = color ? camera->view : p.lens.view;
    for (uint32_t i = 0; i < r.count; ++i) {
      auto& bone = d.bones[r.joints+i];
      Matrix world, local;
      if (!view.Apply(bone.joint.view_space, world) || !root.Apply(world, local)) return out;
      bone.replacement = Multiply(Multiply(local, root_world), target);
      bone.moved = false;
      if (!Valid(bone.replacement)) return out;
    }
    ++out.roots;
    out.root_moved += r.root_moved;
    matched_color += color && r.root_moved;
  }
  out.valid = d.ready = matched_color != 0;
  out.failure = out.valid ? 0 : 9;
  return out;
}

Changes Frame::Patch(uint32_t address, uint32_t header, bool dynamic,
                     std::span<const uint64_t, 4> used, std::span<uint32_t, 1024> regs) const {
  const auto& d = *data_;
  if (!d.ready || d.rejected) return {};
  const auto it = std::ranges::lower_bound(d.rows, address, {},
                                           [](const Row& r) { return r.packet.address; });
  if (it == d.rows.end() || it->packet.address != address) return {};
  const auto& r = *it;
  if (r.packet.header != header) return {.known = true, .inconsistent = true};
  if (!r.apply || (r.count && !dynamic)) return {.known = true, .unsupported = true};
  Changes changes{.known = true, .instance_start = r.packet.instance_start,
                  .instance_size = r.packet.instance_size};
  std::array<uint64_t, 4> claimed{};
  auto vectors = [&](uint32_t base, uint32_t count, const Matrix& k, const Matrix& variant,
                     bool commit) {
    for (uint32_t i = 0; i < count; ++i) {
      const auto c = base + i;
      const auto mask = uint64_t{1} << (c & 63);
      if (!(used[c / 64] & mask)) continue;
      if (!commit) {
        if (claimed[c / 64] & mask) return false;
        claimed[c / 64] |= mask;
      }
      for (uint32_t j = 0; j < 4; ++j) {
        auto& word = regs[4 * c + j];
        if (commit) {
          const float next = variant[4*j + i];
          if (next != k[4*j + i]) {
            ++changes.different;
            word = std::bit_cast<uint32_t>(next);
          }
        } else if (word != std::bit_cast<uint32_t>(k[4*j + i])) return false;
      }
      if (commit) ++changes.columns;
    }
    return true;
  };
  // Validate all consumed columns first. No partial use on a mismatch or alias.
  for (const bool commit : {false, true}) {
    for (uint32_t i = 0; i < r.count; ++i) {
      const auto& b = d.bones[r.joints + i];
      const auto prev = changes.columns;
      const auto words = changes.different;
      if (!vectors(r.packet.palette_base + 3 * i, 3, b.joint.view_space, b.replacement, commit))
        return {.known = true, .inconsistent = true};
      if (changes.columns == prev + 3) {
        ++changes.bones;
        changes.moved += b.moved && changes.different != words;
        changes.root_moved |= r.root_moved && changes.different != words;
      }
    }
    for (uint32_t i = 0; i < r.fields; ++i) {
      const auto& f = d.fields[r.parameters + i];
      const auto& p = f.parameter;
      const auto prev = changes.columns;
      const auto words = changes.different;
      if (!vectors(p.base, p.columns, p.value, f.replacement, commit))
        return {.known = true, .inconsistent = true};
      changes.parameters += changes.columns != prev;
      changes.root_moved |= r.root_moved && changes.bones && p.form == Form::World &&
                            changes.different != words;
    }
  }
  return changes;
}

}  // namespace n3::fps60::scene
