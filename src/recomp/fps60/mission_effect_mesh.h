#pragma once

// Observes the RC3 rigid FXMeshFlat world draw on D. Authored by djultra64.
#include "mission_emitter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <tuple>

namespace n3::mission::effect_mesh {

enum class Fault : std::uint8_t {
    none, camera, target, duplicate_list, bank, identity, technique, geometry,
    world, branch, submit, program, declaration, binding, texture, raster,
    sampler, depth, color, duplicate, capacity, list_missing,
    geometry_requested_lod, geometry_live_lod, geometry_model_lod_count,
    geometry_alternate, geometry_special, geometry_piece_type,
    geometry_piece_lod_count, geometry_pointer, geometry_topology,
    geometry_palette, geometry_catalog_vertices, geometry_live_vertices,
    geometry_triangle_count, geometry_index_count,
    world_repeat, world_read, world_affine, binding_stream_count,
    binding_stream_table, binding_indices, binding_stream_mapping, binding_stream_layout,
    program_effect_device, program_selector, program_payload, program_vertex,
    program_pixel, declaration_active, declaration_layout, texture_name,
    texture_binding, sampler_address, sampler_format, sampler_filter,
    sampler_lod, raster_mode, raster_polygon, raster_color,
    raster_alpha, target_transform, depth_projection, depth_compare
};

static_assert(static_cast<unsigned>(Fault::depth_compare) < 64);

inline void Record(MeshEmissions& out, Fault fault) {
    if (fault != Fault::none) out.reasons |= std::uint64_t{1} << static_cast<unsigned>(fault);
}

struct Frame {
    EmitterBatch& batch;
    const ParticleCatalog& catalog;
    bool saw_opaque{}, saw_list{};
    bool invalid{};
};

// Return addresses of one world list: 8226E330 draws a part of the first one
// and 8226E808 a part of the second.
struct Sites {
    std::uint32_t open, prepare, draw, bind, submit;
};
inline constexpr Sites kOpaqueSites{0x8226E500, 0x8226E5EC, 0x8226E628, 0x822CF62C, 0x822CF648};
inline constexpr Sites kBlendedSites{0x8226EA18, 0x8226EA7C, 0x8226EB64, 0x822CF900, 0x822CF91C};

struct List {
    Frame& frame;
    bool opaque{};  // The first list, which 8224C048 draws before every blended part.
    std::uint32_t camera{}, context{}, device{}, color{}, depth{}, width{}, height{};
    detail::Objects objects{};
    std::uint32_t ordinal{};

    const Sites& sites() const { return opaque ? kOpaqueSites : kBlendedSites; }
};

struct Part {
    std::uint32_t descriptor{}, effect{}, piece{}, geometry{}, declaration{}, model{};
    std::array<std::uint32_t, 2> streams{};
    std::uint32_t index_buffer{};
    bool preparing{}, prepared{}, bound{}, submitted{};
    Fault fault{};
    EffectInstance result{};
};

struct Graphic {
    List& list;
    std::uint32_t object{}, id{};
    Part part{};
};

inline void Reject(Part& part, Fault fault) {
    if (part.fault == Fault::none) part.fault = fault;
}

inline void ClosePart(Graphic& graphic) {
    auto& part = graphic.part;
    if (!part.effect) return;
    auto& out = graphic.list.frame.batch.meshes;
    if (part.fault != Fault::none) {
        ++out.rejected;
        Record(out, part.fault);
    } else if (!part.submitted) {
        ++out.skipped;
        Record(out, Fault::branch);
    } else if (out.count == out.list.size()) {
        ++out.skipped;
        Record(out, Fault::capacity);
    } else {
        out.list[out.count++] = part.result;
    }
    part = {};
}

template<class Memory>
bool OpenList(const Memory& read, List& list) {
    auto& frame = list.frame;
    const auto& tag = frame.batch.tag;
    const std::uint64_t engine = tag.bank.engine;
    auto& out = frame.batch.meshes;
    std::uint32_t active, owner, id, type, mode, target;
    auto& seen = list.opaque ? frame.saw_opaque : frame.saw_list;
    // Other cameras traverse the same function. They do not claim the main list.
    if (!read.Word(engine + 20424, active) || !active ||
        !read.Word(detail::kPlayerCamera, owner) || !owner || owner != (tag.camera >> 32) ||
        !read.Word(std::uint64_t{owner} + 16, id) || id != std::uint32_t(tag.camera) ||
        !read.Word(engine + 66268, list.objects.count) || list.objects.count > detail::kVectorWords ||
        !read.Word(engine + 66272, list.objects.table) || !list.objects.table ||
        !detail::Resolve(read, list.objects, id, list.camera)) {
        if (!seen) Record(out, Fault::camera);
        return false;
    }
    if (active != list.camera) return false;
    // The opaque list comes first. Consumers rely on that order.
    if (frame.invalid || seen || (list.opaque && frame.saw_list)) {
        Record(out, Fault::duplicate_list);
        frame.invalid = true;
        out.count = 0;
        return false;
    }
    seen = true;
    const std::uint64_t camera = list.camera;
    if (!read.Word(camera + 12, type) || type != detail::kCameraObject ||
        !read.Word(camera + 216, mode) || mode ||
        !read.Word(camera + 224, target) || !(target & 0x80000000u) ||
        !read.Word(camera + 256, list.width) || !list.width ||
        !read.Word(camera + 260, list.height) || !list.height ||
        list.width > 0x3FFF || list.height > 0x3FFF) {
        Record(out, Fault::camera);
        return false;
    }
    if (!read.Word(engine + 22156, list.context) || !list.context ||
        !read.Word(std::uint64_t{list.context} + 16, list.device) || !list.device ||
        !read.Word(std::uint64_t{list.device} + 12536, list.color) || !list.color ||
        !read.Word(std::uint64_t{list.device} + 12552, list.depth) || !list.depth) {
        Record(out, Fault::target);
        return false;
    }
    return true;
}

template<class Memory>
bool InList(const Memory& read, Graphic& graphic, std::uint32_t index, std::uint32_t context) {
    auto& list = graphic.list;
    const std::uint64_t engine = list.frame.batch.tag.bank.engine;
    std::uint32_t entry, type, resolved, id;
    // The first list also reaches the children of its objects, in no vector.
    if (!graphic.object || context != list.context || list.frame.invalid ||
        (!list.opaque && (!emitter::ReadVectorSlot(read, engine + 66340, index, entry) ||
                          entry != graphic.object)) ||
        !read.Word(std::uint64_t{graphic.object} + 12, type) || type) return false;
    if (read.Word(std::uint64_t{graphic.object} + 8, id) &&
        detail::Resolve(read, list.objects, id, resolved) && resolved == graphic.object)
        graphic.id = id;
    return true;
}

template<class Memory>
void OpenPart(const Memory& read, Graphic& graphic, std::uint32_t descriptor,
              std::uint32_t context, std::uint32_t ordinal, std::uint32_t lod,
              std::uint32_t technique) {
    ClosePart(graphic);
    auto& list = graphic.list;
    auto& part = graphic.part;
    std::uint32_t effect;
    if (list.frame.invalid || !descriptor || !read.Word(std::uint64_t{descriptor} + 12, effect) ||
        !effect || !detail::Named(read, std::uint64_t{effect} + 4, "FXMESHFLAT.FX")) return;

    part.effect = effect;
    part.descriptor = descriptor;
    ++list.frame.batch.meshes.candidates;

    const std::uint64_t engine = list.frame.batch.tag.bank.engine;
    const std::uint64_t object = graphic.object;
    std::uint32_t model, skin_id, skin, skin_path, model_path, parts, count, table;
    Name skin_name{}, model_name{};
    if (context != list.context || !read.Word(object + 148, parts) || !parts ||
        !read.Word(object + 144, model) || !model ||
        !read.Word(std::uint64_t{model} + 20, count) || count > 192 || ordinal >= count ||
        descriptor != std::uint64_t{parts} + 84 * ordinal ||
        !read.Word(std::uint64_t{model} + 24, table) || !table ||
        !read.Word(std::uint64_t{table} + 4 * ordinal, part.piece) || !part.piece ||
        !read.Word(object + 4, skin_id) || skin_id >= 3000 ||
        !read.Word(engine + 51768 + 4 * skin_id, skin) || !skin ||
        !read.Word(skin, skin_path) || !read.Word(std::uint64_t{model} + 16, model_path) ||
        !detail::ReadAssetName(read, skin_path, skin_name) || !detail::ReadAssetName(read, model_path, model_name) ||
        !name_of(skin_name).ends_with(".SKIN") || !name_of(model_name).ends_with(".BM"))
        return Reject(part, Fault::identity);

    const auto& catalog = list.frame.catalog;
    const auto key = std::tie(skin_name, model_name, ordinal);
    const auto binding = std::lower_bound(catalog.meshes.begin(), catalog.meshes.end(), key,
        [](const EffectModel& entry, const auto& name) {
            return std::tie(entry.skin, entry.model, entry.part) < name;
        });
    const auto same = [&](const EffectModel& entry) {
        return std::tie(entry.skin, entry.model, entry.part) == key;
    };
    if (binding == catalog.meshes.end() || !same(*binding) ||
        (binding + 1 != catalog.meshes.end() && same(*(binding + 1))) ||
        binding->texture >= catalog.mesh_textures.size()) return Reject(part, Fault::identity);

    part.model = static_cast<std::uint32_t>(binding - catalog.meshes.begin());
    if (technique) return Reject(part, Fault::technique);

    // The packed catalogue contains LOD zero. RC3 keeps separate model and part counts.
    std::uint32_t live_lod, model_lods;
    if (lod) return Reject(part, Fault::geometry_requested_lod);
    if (!read.Word(0x82B47FF0, live_lod) || live_lod != lod)
        return Reject(part, Fault::geometry_live_lod);
    if (!read.Word(std::uint64_t{model} + 28, model_lods) || !model_lods || model_lods > 256)
        return Reject(part, Fault::geometry_model_lod_count);

    const std::uint64_t material = descriptor;
    std::uint8_t alternate, special;
    // They select another draw in 8226E808. 8226E330 reads neither.
    if (!list.opaque && (!read.Byte(material + 28, alternate) || alternate))
        return Reject(part, Fault::geometry_alternate);
    if (!list.opaque && (!read.Byte(material + 33, special) || special))
        return Reject(part, Fault::geometry_special);

    // 82266118 creates the 80-byte rigid part with this vtable.
    // The split flag at +96 belongs to the skinned part constructed by 822CD850.
    constexpr std::uint32_t kRigidPartVtable = 0x820527E8;
    const std::uint64_t piece = part.piece;
    std::uint32_t vtable, piece_lods;
    if (!read.Word(piece, vtable) || vtable != kRigidPartVtable)
        return Reject(part, Fault::geometry_piece_type);
    if (!read.Word(piece + 56, piece_lods) || !piece_lods || piece_lods > 7)
        return Reject(part, Fault::geometry_piece_lod_count);
    if (!read.Word(piece + 28, part.geometry) || !part.geometry)
        return Reject(part, Fault::geometry_pointer);

    // 822C7F80 maps BM topology 3 to Xenos primitive 4 (triangle list).
    const std::uint64_t geometry = part.geometry;
    std::uint32_t topology, vertices, triangles, palette;
    if (!read.Word(geometry + 8, topology) || topology != 4)
        return Reject(part, Fault::geometry_topology);
    if (!read.Word(geometry + 64, palette) || palette)
        return Reject(part, Fault::geometry_palette);
    if (!binding->vertices || binding->vertices > 8192)
        return Reject(part, Fault::geometry_catalog_vertices);
    if (!read.Word(geometry + 12, vertices) || vertices != binding->vertices)
        return Reject(part, Fault::geometry_live_vertices);
    if (!read.Word(geometry + 16, triangles) || !triangles || triangles > 65535 / 3)
        return Reject(part, Fault::geometry_triangle_count);
    if (binding->indices != 3 * triangles)
        return Reject(part, Fault::geometry_index_count);
}

template<class Memory>
void ObserveWorld(const Memory& read, Part& part) {
    auto& world = part.result.world;
    if (part.prepared) return Reject(part, Fault::world_repeat);
    if (!emitter::ReadFloats(read, 0x825DAF50, world)) return Reject(part, Fault::world_read);
    if (!emitter::Near(world[3], 0.f) || !emitter::Near(world[7], 0.f) ||
        !emitter::Near(world[11], 0.f) || !emitter::Near(world[15], 1.f))
        return Reject(part, Fault::world_affine);
    world[3] = world[7] = world[11] = 0.f;
    world[15] = 1.f;
    part.prepared = true;
}

template<class Memory>
void GeometryBinding(const Memory& read, Part& part, std::uint32_t stream_count, std::uint32_t streams) {
    const std::uint64_t geometry = part.geometry;
    std::uint32_t begin, end;
    if (part.bound) return Reject(part, Fault::binding);
    if (stream_count != 2 || !streams) return Reject(part, Fault::binding_stream_count);
    if (!read.Word(geometry + 28, begin) || !begin ||
        !read.Word(geometry + 32, end) || end < begin || (end - begin) % 20 ||
        (end - begin) / 20 > 64) return Reject(part, Fault::binding_stream_table);
    if (!read.Word(geometry + 40, part.index_buffer) || !part.index_buffer)
        return Reject(part, Fault::binding_indices);

    for (std::uint32_t i = 0; i < part.streams.size(); ++i) {
        std::uint32_t index, stride;
        if (!read.Word(std::uint64_t{streams} + 4 * i, index) || index >= (end - begin) / 20)
            return Reject(part, Fault::binding_stream_mapping);
        const auto stream = std::uint64_t{begin} + 20 * index;
        if (!read.Word(stream + 12, stride) || stride != (i ? 4u : 12u) ||
            !read.Word(stream + 16, part.streams[i]) || !part.streams[i])
            return Reject(part, Fault::binding_stream_layout);
    }
    part.bound = true;
}

template<class Memory>
Fault ReadProgram(const Memory& read, std::uint64_t device, std::uint64_t effect) {
    std::uint32_t q, dev, table, technique, selected, selector, list, payload;
    if (!read.Word(effect + 260, q) || !q || !read.Word(std::uint64_t{q} + 700, dev) || dev != device)
        return Fault::program_effect_device;
    if (!read.Word(std::uint64_t{q} + 520, selector) || selector != 0x0003FFFC ||
        !read.Word(std::uint64_t{q} + 512, table) || !table ||
        !read.Word(table, technique) || !technique ||
        !read.Word(std::uint64_t{q} + 516, selected) || selected != technique)
        return Fault::program_selector;
    if (!read.Word(std::uint64_t{technique} + 12, list) || !list ||
        !read.Word(std::uint64_t{list} + 8, payload) || !payload) return Fault::program_payload;

    for (const bool vertex : {true, false}) {
        std::uint32_t reference, object, active, size;
        if (!read.Word(std::uint64_t{payload} + (vertex ? 72 : 76), reference) || !reference ||
            !read.Word(reference, object) || !object ||
            !read.Word(device + (vertex ? 12948 : 12944), active) || active != object ||
            !read.Word(std::uint64_t{object} + (vertex ? 600 : 60), size) ||
            size != (vertex ? 132u : 48u)) return vertex ? Fault::program_vertex : Fault::program_pixel;
    }
    return Fault::none;
}

template<class Memory>
bool ReadDeclaration(const Memory& read, std::uint64_t declaration) {
    std::uint32_t count;
    if (!declaration || !read.Word(declaration + 8, count) || !count || count > 16) return false;
    bool position = false, uv = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto element = declaration + 36 + 12 * i;
        std::uint8_t usage, semantic;
        if (!read.Byte(element + 9, usage) || !read.Byte(element + 10, semantic)) return false;
        if (semantic || (usage != 0 && usage != 5)) continue;  // POSITION0, TEXCOORD0.
        auto& seen = usage ? uv : position;
        std::uint32_t stream_offset, format;
        // The linker at 823AC920 copies the low six bits into the VFETCH format field.
        if (seen || !read.Word(element, stream_offset) || stream_offset != (usage ? 0x10000u : 0u) ||
            !read.Word(element + 4, format) || (format & 63u) != (usage ? 31u : 57u)) return false;
        seen = true;
    }
    return position && uv;
}

inline void InspectSampler(const EmitterRaster& raster, const ParticleTexture& texture,
                           const auto& note) {
    const auto& f = raster.texture_fetch;
    if (texture.volume || !texture.width || !texture.height ||
        (texture.format != 18 && texture.format != 20)) {
        note(Fault::sampler_format);
        return;
    }
    const auto dims = (std::uint32_t{texture.width} - 1) | ((std::uint32_t{texture.height} - 1) << 13);
    if ((f[0] & 0x3FFu) != 2 || (f[1] & 0x4FFu) != (texture.format | 0x40u) ||
        f[2] != dims || ((f[5] >> 9) & 3u) != 1 ||
        (f[3] & 0x7FFFFu) != (0x688u << 1) || (f[5] & 0x4u)) note(Fault::sampler_format);
    // Bits 3 to 8 of the last word only tune the trilinear and anisotropic cost.
    const auto sampling = mesh_sampling::Classify(f);
    if (sampling & mesh_sampling::bad_address) note(Fault::sampler_address);
    if (sampling & mesh_sampling::bad_filter) note(Fault::sampler_filter);

    // A base-only image needs explicit level zero even if Vulkan built
    // extra mips for the uploaded texture.
    const auto max_mip = static_cast<std::uint32_t>(std::bit_width(
        std::uint32_t{std::max(texture.width, texture.height)}) - 1);
    const auto limit = (f[4] >> 6) & 15u;
    if ((f[4] & 0xFFFFFC3Cu) || (limit && limit != max_mip)) note(Fault::sampler_lod);
}

template<class Memory>
Fault InspectDraw(const Memory& read, Graphic& graphic, std::uint32_t device,
                  std::uint32_t primitive, std::uint32_t base, std::uint32_t first, std::uint32_t count) {
    auto& list = graphic.list;
    auto& part = graphic.part;
    auto& result = part.result;
    const auto& catalog = list.frame.catalog;
    if (part.model >= catalog.meshes.size()) return Fault::identity;
    const auto& binding = catalog.meshes[part.model];
    if (binding.texture >= catalog.mesh_textures.size()) return Fault::identity;
    const std::uint64_t engine = list.frame.batch.tag.bank.engine;
    const std::uint64_t d = device;
    std::uint32_t value;
    if (!part.prepared || !part.bound || device != list.device || primitive != 4 || base || first ||
        count != binding.indices || !read.Word(0x82B47FF0, value) || value) return Fault::submit;

    if (!read.Word(engine + 20424, value) || value != list.camera ||
        !read.Word(d + 12536, value) || value != list.color ||
        !read.Word(d + 12552, value) || value != list.depth ||
        !read.Word(d + 12808, value) || value ||
        !read.Word(d + 12812, value) || value ||
        !read.Word(d + 12816, value) || value != list.width ||
        !read.Word(d + 12820, value) || value != list.height) return Fault::target;
    std::uint32_t tl, br;
    if (!read.Word(d + 11524, tl) || (tl & 0x7FFF7FFFu) ||
        !read.Word(d + 11528, br) || (br & 0x7FFF7FFFu) != (list.width | (list.height << 16)))
        return Fault::target;

    if (const auto program = ReadProgram(read, d, part.effect); program != Fault::none)
        return program;
    if (!read.Word(d + 11408, value) || !value || value != part.declaration)
        return Fault::declaration_active;
    if (!ReadDeclaration(read, value)) return Fault::declaration_layout;
    if (!read.Word(d + 12532, value) || value != part.index_buffer) return Fault::binding_indices;
    for (std::uint32_t i = 0; i < part.streams.size(); ++i) {
        std::uint8_t stride;
        if (!read.Word(d + 12556 + 8 * i, value) || value ||
            !read.Word(d + 12560 + 8 * i, value) || value != part.streams[i] ||
            !read.Byte(d + 12688 + i, stride) || stride != (i ? 1 : 3)) return Fault::binding_stream_layout;
    }

    std::uint32_t textures, id, image, resource, name;
    Name live_name{};
    if (!read.Word(std::uint64_t{part.descriptor} + 24, textures) || !textures ||
        !read.Word(textures, id) || id >= 1000 ||
        !read.Word(engine + 4 * (8942 + id), image) || !image ||
        !read.Word(std::uint64_t{image} + 12, resource) || !resource) return Fault::texture;
    if (!read.Word(d + 12704, value) || value != resource) return Fault::texture_binding;
    if (!read.Word(std::uint64_t{image} + 8, name) || !detail::ReadAssetName(read, name, live_name))
        return Fault::texture_name;
    const auto extension = name_of(live_name);
    if (extension.ends_with(".DDS") || extension.ends_with(".36T"))
        std::fill(live_name.begin() + (extension.size() - 4), live_name.end(), '\0');
    const auto& texture = catalog.mesh_textures[binding.texture];
    // The current wire record identifies the texture through its mesh index.
    if (live_name != texture.name) return Fault::texture_name;

    auto& r = result.raster;
    if (!emitter::ReadRaster(read, d, r)) return Fault::raster;

    // These checks share the same draw snapshot. Report independent failures
    // even when one of them already disqualifies the draw.
    Fault fault{};
    const auto note = [&](Fault reason) {
        Record(list.frame.batch.meshes, reason);
        if (fault == Fault::none) fault = reason;
    };
    if ((r.mode & 7u) != 4 || r.query) note(Fault::raster_mode);
    const bool depth = MeshDepth(r.depth, list.opaque);
    if (!depth) note(Fault::depth);
    const auto cull = r.polygon & 3u;
    const auto polygon_mode = (r.polygon >> 3) & 3u;
    // The validated indexed triangle list never uses MULTI_PRIM_IB_ENA (bit 21).
    // PA_SC_WINDOW_OFFSET follows the enable bit only for a nonzero XY
    // displacement. Neither padding bit participates in the signed offsets.
    std::uint32_t window_offset;
    const bool shifted = (r.polygon & (1u << 16)) &&
        (!read.Word(d + 11520, window_offset) || (window_offset & 0x7FFF7FFFu));
    if ((r.polygon & 0x00103800u) || shifted || polygon_mode == 1u || polygon_mode == 3u || cull == 3u)
        note(Fault::raster_polygon);
    const bool check_cull = cull == 1u || cull == 2u;
    auto& diagnostics = list.frame.batch.meshes;
    if (!diagnostics.raster_seen) diagnostics.first_polygon = r.polygon;
    diagnostics.raster_seen |= 1u << (r.polygon & 7u);
    if ((r.color_mask & 0xFFFFu) != 15 ||
        (list.opaque ? r.blend != kBlendDisabled : ClassifyMeshBlend(r.blend) == EmitterBlend::unsupported))
        note(Fault::raster_color);
    // 8226E330 inherits the reference, 127 between two parts, and sets 255 for some.
    const auto reference = std::bit_cast<float>(r.alpha_ref);
    if ((r.color_control & 16u) ||
        ((r.color_control & 8u) && ((r.color_control & 15u) != 14u ||
          (list.opaque ? !(reference >= 0.f && reference <= 1.f)
                       : !(std::abs(reference - 1.f / 255.f) <= 1e-6f)))))
        note(Fault::raster_alpha);
    InspectSampler(r, texture, note);

    // PA_CL_VTE_CNTL must consume clip XY/Z and W, with the viewport mapping XY.
    std::uint32_t viewport_transform;
    if (!read.Word(d + 11660, viewport_transform) || (viewport_transform & 0x70Fu) != 0x40Fu) {
        note(Fault::target_transform);
    } else if (check_cull || (r.depth & 2u)) {
        std::array<float, 16> projection;
        const bool perspective_w =
            emitter::ReadFloats(read, std::uint64_t{list.camera} + 372, projection) &&
            projection[3] == 0.f && projection[7] == 0.f &&
            projection[11] > 0.f && projection[15] == 0.f;
        if (check_cull) {
            float x_scale, y_scale;
            // The guest viewport flips Y. Native perspective makes the same flip
            // before a positive-height viewport, so bit 2 keeps its Xenos meaning.
            if (!perspective_w || projection[0] <= 0.f || projection[5] <= 0.f ||
                projection[1] != 0.f || projection[4] != 0.f ||
                projection[12] != 0.f || projection[13] != 0.f ||
                !detail::ReadFloat(read, d + 11592, x_scale) || x_scale <= 0.f ||
                !detail::ReadFloat(read, d + 11600, y_scale) || y_scale >= 0.f)
                note(Fault::raster_polygon);
        }
        if (r.depth & 2u) {
            float scale = 1.f;
            if (!perspective_w || projection[2] != 0.f || projection[6] != 0.f ||
                ((viewport_transform & 0x10u) && !detail::ReadFloat(read, d + 11608, scale))) {
                note(Fault::depth_projection);
            } else {
                // The derivative of window Z with respect to view Z has this sign.
                const double slope = scale * (double(projection[10]) * projection[15] -
                                              double(projection[11]) * projection[14]);
                const auto z = r.depth & 0x70u;
                if (!((z == 0x30u && slope > 0) || (z == 0x60u && slope < 0))) note(Fault::depth_compare);
            }
        }
    }
    if (!emitter::ReadFloats(read, d + emitter::kVertexConstants + 4 * 16, result.color))
        note(Fault::color);
    const bool rejected = fault != Fault::none;
    if (!diagnostics.state_seen || (rejected && !diagnostics.state_rejected)) {
        const auto& f = r.texture_fetch;
        diagnostics.state = {r.blend, f[0], f[3], f[4], f[5]};
        diagnostics.state_seen = true;
        diagnostics.state_rejected = rejected;
    }
    if (rejected) return fault;

    result.model = part.model;
    result.graphic = graphic.id;
    result.ordinal = list.ordinal;
    result.opaque = list.opaque;
    return Fault::none;
}

}  // namespace n3::mission::effect_mesh
