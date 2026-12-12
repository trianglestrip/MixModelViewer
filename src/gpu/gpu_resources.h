// GPU buffer layout and resource upload for the GPU-driven pipeline.
//
// Zero-copy contract: the model is memory mapped, so the instance array and
// the geometry arrays already live in the page cache. We hand those pointers
// straight to glBufferData instead of copying them into intermediate
// std::vectors.
//
// Vertex data stays compressed on the GPU: int16 positions + int8 normals
// (8 B/vertex) instead of float32 positions + normals (24 B/vertex). The
// vertex shader dequantizes, using the per-geometry AABB from the geometry
// record buffer.
#pragma once

#include "fvm_format.h"
#include "gl_core.h"

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace gpu {

// std430, 48 bytes. Byte-identical to fvm::Instance so the mapped instance
// array can be uploaded without conversion.
using InstanceRecord = fvm::Instance;
static_assert(sizeof(InstanceRecord) == 48);
static_assert(offsetof(InstanceRecord, geometryId) == 32);

// Gather record: the 48-byte instance record with its `visible` field
// repurposed as the logical instance index (the draw never needs the cull
// visibility flag). Keeping the 48-byte stride avoids std430 padding and
// matches the instance attribute layout.
// Per-instance gather record: 40 bytes (was the full 48-byte InstanceRecord
// including propertyId/tileId, which the draw path never reads - property
// lookups use the instance index on the CPU). Exact copy of q/t/scale, so
// the rendered image is bit-identical.
constexpr size_t kGatherStride = 40;

// std430, 20 bytes. DrawElementsIndirectCommand.
struct alignas(4) DrawElementsIndirectCommand
{
    uint32_t count;
    uint32_t instanceCount;
    uint32_t firstIndex;
    uint32_t baseVertex;
    uint32_t baseInstance;
};
static_assert(sizeof(DrawElementsIndirectCommand) == 20);

// std430, 48 bytes: uint x4 then vec3 min (16-aligned) then vec3 extent.
// The vec3 members must be padded to 16 bytes to match the shader layout.
struct alignas(16) GeometryRecord
{
    uint32_t firstIndex;
    uint32_t count;
    uint32_t baseVertex;
    uint32_t padding;
    float min[4];
    float extent[4];
};
static_assert(sizeof(GeometryRecord) == 48);

struct UploadedBuffers
{
    unsigned int vao = 0;
    unsigned int positionVbo = 0;
    unsigned int normalVbo = 0;
    unsigned int ebo = 0;
    unsigned int instanceSsbo = 0;
    unsigned int compactSsbo = 0;
    // Per-instance attribute gather (post-cull): one 52-byte record per
    // compact-list slot, consumed by the draw as instanced attributes with
    // divisor 1. This removes the per-vertex compact-list/page-table/instance
    // fetch from the vertex stage (one fetch per instance instead of 108).
    unsigned int gatherSsbo = 0;
    // Post-cull visible instance count per tile (coverage feedback).
    unsigned int tileDrawnSsbo = 0;
    // Per-geometry cap applied to the compact-list slot space (0 = no cap).
    // Set before upload(); each geometry gets min(instanceCount, cap) slots.
    uint32_t gatherSlotCap = 0;
    unsigned int slotToGeomSsbo = 0;
    unsigned int gatherVao = 0;
    unsigned int gatherEdgeVao = 0;
    // Per-instance RGBA8 colors, straight from the optional color section.
    // Always allocated (1 dummy entry when the file has no colors) so the
    // draw program never reads an unbound SSBO block - the shader gates
    // reads on the uHasColors uniform, but keeping a buffer bound mirrors
    // the tile-table convention above.
    unsigned int colorSsbo = 0;
    // Optional per-face colors (binding 8 ranges / 9 colors). Always bound
    // (dummy entries when absent) like the color buffer; reads are gated on
    // uHasTriColors. NOTE: this path was declared in the shaders but never
    // uploaded/set before - per-face color and alpha were dead until wired.
    unsigned int triColorRangeSsbo = 0;
    unsigned int triColorSsbo = 0;
    bool hasTriColors = false;
    // Optional material table (texture pipeline, first step). Always bound:
    // one default entry when the file carries no material section.
    unsigned int materialSsbo = 0;
    size_t materialCount = 0;
    // Optional per-vertex UV buffer (location 9) and the texture array built
    // from the embedded texture section. Texture layer = textureId - 1.
    unsigned int uvVbo = 0;
    // Texture pools: GL forbids mixing internal formats in one texture
    // object, so there are two arrays - pool 0 for uncompressed RGBA8 and
    // pool 1 for compressed layers (BC1 or BC7; a file mixing both keeps only
    // one compressed family resident). Each pool has a page table mapping a
    // texture-table entry to its resident layer (0xFFFFFFFF = evicted) so a
    // VRAM budget can keep fewer layers than entries (per-layer LRU).
    struct TexturePool
    {
        unsigned int array = 0;
        unsigned int pageSsbo = 0;
        size_t layers = 0;      // allocated layers (resident capacity)
        size_t entryCount = 0;  // texture-table entries assigned to this pool
        uint32_t format = 0;    // 0 = RGBA8, 2 = BC1, 3 = BC7
        std::vector<int32_t> slotOfEntry;
        std::vector<int32_t> entryOfSlot;
        std::vector<uint64_t> lastUse;
    };
    TexturePool texturePools[2];
    // Pool a material's texture lives in (also written to MaterialRecord.flags
    // bit 0 so the shader can select the sampler).
    static uint32_t texturePoolForFormat(uint32_t format)
    {
        return (format == 2 || format == 3) ? 1u : 0u;
    }
    size_t textureCount = 0; // entries in the texture table
    uint32_t textureMaxW = 0;
    uint32_t textureMaxH = 0;
    uint64_t textureTick = 0;
    // Approximate device bytes of both arrays (base level; the mip chain adds
    // ~33%). Counted in glBufferBytes so the VRAM budget sees it.
    size_t textureBytes = 0;
    bool hasColors = false;

    // Transparency classification (two-pass draw): a geometry is transparent
    // when its material alpha < 1, any of its per-face colors has alpha < 255,
    // or any instance referencing it carries an instance-color alpha < 255.
    // Computed once at upload from the mapped model; the draw pass renders
    // opaque geometries first (depth writes on), then transparent geometries
    // far-to-near by geometryCenters with depth writes off. opaqueRuns are
    // the maximal consecutive non-transparent ranges in geometry order, so
    // the opaque MDI stays a handful of calls. geometryCenters[g] is the
    // mean instance translation of g (geometry AABB center when unused).
    std::vector<uint32_t> transparentGeometries;
    std::vector<std::pair<uint32_t, uint32_t>> opaqueRuns;
    std::vector<std::array<float, 3>> geometryCenters;
    bool hasTransparency() const { return !transparentGeometries.empty(); }

    // Per-frame cull outputs, in a ring of independent buffers.
    //
    // The cull shader writes the visible counts and the indirect draw
    // commands; the draw pass consumes the commands immediately. Keeping
    // several generations alive lets the CPU read back the counts of an
    // older frame while the GPU is still busy with a newer one, so the HUD
    // never has to wait for the pipeline to drain.
    static constexpr int kFrameRingSlots = 8;
    unsigned int countSsbo[kFrameRingSlots] = {};
    unsigned int commandSsbo[kFrameRingSlots] = {};
    size_t countSlotBytes = 0;

    // Separate targets for the pick pass, so a click never disturbs the
    // command buffer that the main draw is about to consume.
    unsigned int pickCountSsbo = 0;
    unsigned int pickCommandSsbo = 0;

    // Transparent-pass command permutation. The cull pass writes commands in
    // geometry order; the transparent pass must draw them far-to-near, so a
    // small compute pass copies commands[order[j]] into transparentCmdSsbo and
    // the whole transparent set goes out as one multi-draw. The order buffer
    // is re-uploaded only when the distance sort is rebuilt.
    unsigned int transparentOrderSsbo = 0;
    unsigned int transparentCmdSsbo = 0;
    // Per-instance far-to-near gather records for the transparent pass. The
    // sort compute pass writes each transparent geometry's visible range into
    // this buffer at transparentOffset[g]; the draw binds transparentGatherVao
    // and the command's baseInstance points at that block. Sized to the sum of
    // the transparent geometries' instance capacities (usually tiny), not the
    // whole scene.
    unsigned int transparentGatherSsbo = 0;
    // Scratch for the > kMaxSort transparent sort (one pow2 block per
    // transparent geometry) and the per-geometry offset table it indexes.
    unsigned int transparentScratchSsbo = 0;
    unsigned int transparentSortKeySsbo = 0;
    unsigned int transparentScratchOffsetSsbo = 0;
    size_t transparentScratchCapacity = 0;
    unsigned int transparentGatherVao = 0;
    unsigned int transparentOffsetSsbo = 0;
    size_t transparentInstanceCapacity = 0;

    unsigned int geometrySsbo = 0;
    unsigned int geomOffsetSsbo = 0;
    size_t geometryCount = 0;
    size_t instanceCount = 0;

    // Spatial tile table (static, straight from the mapped file) and the
    // per-frame tile visibility flags the tile-cull pass writes. Both are
    // absent for files written before the tile section existed; the cull
    // shader then falls back to thread-per-instance behaviour.
    unsigned int tileSsbo = 0;
    unsigned int tileVisibleSsbo = 0;
    // Tile activation flags, one uint per tile, uploaded every frame. An
    // SSBO instead of a uniform array avoids NVIDIA's 1024 constant-register
    // limit (C6020) that fails the compute program on GeForce GPUs.
    unsigned int tileActivationSsbo = 0;
    // Per-tile occlusion proxies (kProxiesPerTile AABBs per tile). Static,
    // straight from the mapped file; absent for files without the section.
    unsigned int proxySsbo = 0;
    size_t proxyCount = 0;
    // Per-geometry counters of instances the cull classified as LOD
    // candidates (screen size below the threshold). Reset every frame by the
    // reset pass; read back at benchmark end. This is the classification
    // half of the LOD path - the proxy draw reuses the same decision.
    unsigned int lodCountSsbo = 0;
    size_t tileCount = 0;
    // Instances per tile (from the first tile record; the last tile may be
    // smaller). Drives the sub-chunked dispatch of the instance pass.
    size_t tileSize = 0;

    // Per-geometry instance capacity. The cull shader may never report more
    // visible instances for a geometry than it has slots in the compact list,
    // so this is the reference for the count validation pass.
    std::vector<uint32_t> geometryCapacity;

    // --- Virtualized instance residency (scheme 1: page table + resident pool) ---
    // instanceSsbo is the RESIDENT POOL (slots * chunkSize instances).
    // pageTableSsbo maps chunk -> slot index (-1 if not resident).
    unsigned int pageTableSsbo = 0;
    uint32_t chunkSize = 0;
    uint32_t chunkCount = 0;
    uint32_t residentSlots = 0; // pool slots

    // --- Interaction LOD proxy (PARITY_ROADMAP 8.2 P0) --------------------
    // 24-vertex unit cube in its own VAO/VBO/EBO; the file-backed buffers
    // above are never touched. Corners are encoded exactly like model
    // vertices (q = round(n * 16383) - 16384, n in {0,1}), so a corner
    // decodes against ANY geometry's AABB frame to that geometry's AABB
    // corner: one static cube serves as the proxy box of every instance's
    // geometry, no per-geometry proxy mesh needed.
    unsigned int cubeVao = 0;
    unsigned int cubePositionVbo = 0;
    unsigned int cubeNormalVbo = 0;
    unsigned int cubeEbo = 0;
    // Shared proxy instance list (binding 10): element 0 = count, elements
    // 1.. = instance indices, capacity = instanceCount (each instance is
    // appended at most once per frame). Filled by the cull pass when the
    // proxy path is active, consumed by the draw pass in the same frame,
    // zeroed by the reset pass like every other cull output.
    unsigned int proxyListSsbo = 0;

    // --- Feature edges (roadmap P0 "shaded with edges") --------------------
    // Separate index buffer + VAO over the SAME position/normal VBOs. The
    // edge index section stores local vertex pairs per geometry; the edge
    // commands below carry the global vertex offset in baseVertex, so the
    // blob uploads verbatim. Absent for files without the section.
    unsigned int edgeEbo = 0;
    unsigned int edgeVao = 0;
    bool hasEdges = false;

    // Per-instance selection mask (1 uint per instance; 0 = not selected).
    // Written from the CPU only when the selection changes and read by the
    // cull pass (isolate) and the draw fragment shader (highlight tint), so
    // multi-select needs no per-frame upload. Always allocated with at least
    // one entry so the SSBO bindings are never empty.
    unsigned int selectionSsbo = 0;

    // Indirect command layout in commandSsbo:
    //   [0 .. G)    triangles, one command per geometry
    //   [G .. 2G)   edges, one command per geometry
    //   [2G]        proxy cube (interaction LOD degrade)
    // The proxy slot moved from G to 2G when edges landed; every consumer
    // goes through these helpers so the layout lives in one place.
    size_t proxyCommandIndex() const { return 2 * geometryCount; }
    // Rescue segment (GPU two-pass occlusion rescue, opt-in): pass 2 writes
    // here so the pass-1 commands stay intact for the first draw. Triangles
    // only; edges and the proxy have no rescue segment.
    size_t rescueTriangleCommandIndex() const { return 2 * geometryCount + 1; }
    // Full command array: G triangles + G edges + 1 proxy + G rescue
    // triangles = 3G+1 entries (the last rescue entry is index 3G).
    size_t commandCount() const { return 3 * geometryCount + 1; }
    // Count buffer: [0..G) pass-1 visible counts, [G..2G) rescue counts
    // (initialised from the pass-1 counts before the rescue cull so both use
    // the same compact-list slots without overwriting).
    size_t rescueCountIndex() const { return geometryCount; }
    size_t countEntryCount() const { return 2 * geometryCount; }

    // Exact byte count of every GL buffer this pipeline owns: the VBO/EBO
    // attribute backing, all SSBOs (instances, compact lists, cull-output
    // rings, pick targets, geometry records, tile tables) and the indirect
    // command buffers. On GPUs without dedicated-VRAM reporting (iGPU) this
    // is the authoritative "device memory footprint" metric.
    uint64_t glBufferBytes = 0;

    void destroy(osg::GLExtensions* g);
};

// Uploads the mapped model. glBufferData copies the data immediately, so the
// caller may unmap right after this call returns.
// deferGeometry=true: allocate geometry/instance buffers but defer data upload;
// Pipeline::ensureResidency() uploads on demand (LRU eviction supported).
bool uploadGeometryBuffers(osg::GLExtensions* g, const fvm::Model& model, UploadedBuffers* out);

// Creates a GL buffer and uploads `data` (nullptr = allocate only). Shared by
// the resource and upload translation units.
unsigned int makeBuffer(osg::GLExtensions* g, GLenum target,
                        size_t bytes, const void* data, GLenum usage);

// Transparency classification for the two-pass draw (see UploadedBuffers):
// fills transparentGeometries / opaqueRuns from the mapped model.
// Idempotent - the deferred-geometry re-upload path repeats it.
void classifyTransparency(const fvm::Model& model, UploadedBuffers* out);
// Shared VAO attribute layouts (position/normal/UV, plus gather locations
// 2-8). Used by upload(), uploadGeometryBuffers(), rebuildGatherBuffers()
// and the geometry-slab init so the layouts cannot drift apart. The caller
// owns VAO creation/binding and the element buffer binding.
void setupModelVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out);
void setupGatherVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out);
void setupTransparentGatherVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out);
// (Re)create the gather SSBOs + VAOs if they were destroyed (geometry
// eviction / slab init delete them via destroyGeometryBuffers but only the
// plain VAOs were rebuilt, leaving gatherDraw=false with main commands
// whose baseInstance is a gather offset - the fallback vertex path then
// read it as a geometry id). No-op when upload() already built them.
bool rebuildGatherBuffers(osg::GLExtensions* g, UploadedBuffers* out);
// (Re)build the per-instance transparent sort target: the offset table (one
// uint per geometry) and the gather buffer/VAO sized to the transparent
// geometries' capacities. No-op when the model has no transparent geometry.
bool buildTransparentGatherBuffers(osg::GLExtensions* g, UploadedBuffers* out);
// Upload texture-table entry `entry` into array layer `layer` (raw or zlib
// RGBA8). Shared by the initial pool fill and the per-layer LRU reload.
// arrayFormat: 0 = RGBA8, 2 = BC1/S3TC, 3 = BC7/BPTC storage.
bool uploadTextureLayer(osg::GLExtensions* g, const fvm::Model& model,
                        unsigned int textureArray, uint32_t entry, uint32_t layer,
                        uint32_t arrayFormat);
void destroyGeometryBuffers(osg::GLExtensions* g, UploadedBuffers* out);
bool upload(osg::GLExtensions* g, const fvm::Model& model,
            UploadedBuffers* out, std::string* error,
            bool deferGeometry = false);

} // namespace gpu
