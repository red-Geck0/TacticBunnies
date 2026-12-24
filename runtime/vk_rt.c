// The scene as triangles for ray queries (TB_RT), used by the lighting passes of vk_ao.c.
//
// The game's vertex shaders place every object themselves (instance tables, skinning), so the triangles are taken where
// they come out: vk_rt_shader_patch makes every vertex shader also write its position through transform feedback, and
// each draw of the passes that only write depth (the prepass: what the camera sees; the sun's shadow cascades: what
// throws shadows, on screen or not) records its triangles into one buffer as it is drawn. No draw is repeated.
// Before the lighting draw, rt_world.comp turns those clip positions back into world space with each pass's own camera
// block and one bottom and one top level structure are built over them, anew every frame: nothing has to be followed
// from frame to frame, and what is animated is as right as what stands still.
// Alpha-tested surfaces (a fragment shader that discards) have their holes in a texture the rays do not read. Those the
// camera sees count as solid for the surroundings' light and are not there for the sun; those in the sun's cascades are
// left to the game's own shadow maps. Everything solid is left out of those maps instead, once the rays answer for it,
// so the two together are the whole shadow and neither blurs the other.
//
// The same triangles give every object its own motion vectors (vk_rt_motion, with or without TB_RT): those of a draw at
// this frame's and at last frame's places in the world, whatever moved them, for the upscalers and frame generation.
//
// vk_rt_shader_patch also gives the lighting shader a way to take the sun's shadow from the rays: it reads its ambient
// occlusion image's second channel, 0 in the game's own image, 0.5 to 1 where the host answers for the sun, and takes
// the darker of that and of its shadow maps.
#include "vk.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "obj_mv_frag_spv.h"
#include "obj_mv_vert_spv.h"
#include "rt_world_spv.h"
#include "vk_dlaa.h"
#include "vk_exec.h"
#include "platform/platform.h"

#define VS 0                    // the vertex stage in VkExec (NVN order)
#define TRIS_FIRST (768u << 10) // the triangle buffer's first size; a frame that needs more gets it the next time
#define TRIS_MAX (8u << 20)
#define CUT(cap) ((cap) / 4)     // and the last triangles of the buffer, kept for alpha-tested surfaces
#define SEGS 256                // runs of draws under one camera and state
#define MOVES 8192              // draws a frame whose motion is followed
#define ALIGN(x, a) (((x) + (a) - 1) / (a) * (a))

typedef struct { VkBuffer b; VmaAllocation m; VkDeviceAddress at; void *map; } Buf;
// vertices taken under one camera and state; world = m * (x, y, w or z, 1)
// flags: 1 culls front faces, 2 back faces, 4 clockwise is front, 8 depth clamp, 16 clip depth is -1..1
typedef struct { uint32_t first, n, flags; float m[16]; } Seg;
typedef struct { uint64_t key, cam; uint32_t first, n; } Move;   // a draw of the camera's: what it draws, its vertices

static struct {
    int mode;                   // -1 not read, 0 off, 1 the sun's shadows, 2 all light
    int tried, ok, logged;
    PFN_vkCmdBindTransformFeedbackBuffersEXT bind;
    PFN_vkCmdBeginTransformFeedbackEXT begin;
    PFN_vkCmdEndTransformFeedbackEXT end;
    PFN_vkCreateAccelerationStructureKHR as_create;
    PFN_vkDestroyAccelerationStructureKHR as_destroy;
    PFN_vkGetAccelerationStructureBuildSizesKHR as_sizes;
    PFN_vkGetAccelerationStructureDeviceAddressKHR as_at;
    PFN_vkCmdBuildAccelerationStructuresKHR as_build;
    PFN_vkCmdPipelineBarrier2 barrier;
    VkPipelineLayout lay;
    VkPipeline world;
    uint32_t cap;               // triangles the buffers hold
    Buf verts[2];               // this frame's triangles and, for the motion vectors, last frame's
    int vi;                     // which is this frame's
    Buf blas_mem, tlas_mem, scratch, inst;
    Move move[2][MOVES];
    int nmove[2], moved;        // moved: the motion vectors were drawn this frame
    int placed;                 // this frame's triangles are in world space
    VkDescriptorSetLayout mv_dsl;
    VkPipelineLayout mv_lay;
    VkPipeline mv_pipe;
    VkAccelerationStructureKHR blas, tlas;
    VkDeviceAddress tlas_at;
    VkDeviceSize scratch_align;
    // this frame
    int closed;                 // built, or given up: no more draws are taken
    uint32_t nv[2];             // vertices taken: solid ones, from the buffer's start; alpha-tested ones, after them
    Seg seg[SEGS];
    int nseg;
    struct { Seg *s; uint64_t cam, pass; } open[2];   // the runs being filled, solid and alpha-tested
    int lit;                    // the last frame's lighting took the sun from the rays
    uint64_t draws, missed;
} R = {.mode = -1};

int vk_rt_mode(void) {
    if (R.mode < 0) {
        const char *q = cfg_value("TB_RT");
        R.mode = !strcmp(q, "full") ? 2 : !strcmp(q, "shadows") ? 1 : 0;
    }
    return R.mode;
}

// Whether the draws' triangles are followed for motion vectors.
static int motion_on(void) {
    static int knob = -1;
    if (knob < 0) knob = rt_knob("DLAA_OBJMV", "1");
    return knob && vk_ctx()->has_transform_feedback && vk_ctx()->has_buffer_device_address && vk_dlaa_available();
}

// vk_device.c: the device has every extension and feature of k_rt_exts, or rays are off for this run.
void vk_rt_unavailable(void) {
    if (vk_rt_mode()) rt_log("rt: this GPU or driver has no ray queries: ray tracing off");
    R.mode = 0;
}

// ---------------------------------------------------------------- shaders
enum { OP_NAME = 5, OP_ENTRY = 15, OP_EXEC = 16, OP_CAP = 17, OP_TYPE_FLOAT = 22, OP_TYPE_VEC = 23, OP_CONST = 43,
       OP_FUNCTION = 54, OP_LOAD = 61, OP_STORE = 62, OP_DECO = 71, OP_MDECO = 72, OP_EXTRACT = 81, OP_SAMPLE_LOD = 88,
       OP_DREF_IMPL = 89, OP_DREF_EXPL = 90, OP_FADD = 129, OP_FMUL = 133, OP_SELECT = 169, OP_FGT = 186, OP_EXTINST = 12,
       OP_TYPE_BOOL = 20, OP_KILL = 252, OP_TERMINATE = 4416, OP_DEMOTE = 5380 };
#define MARK 0x3efae148u         // 0.49f: patch_light's own constant, by which lights() knows its shaders
#define WORD(op, n) ((uint32_t)(op) | (uint32_t)(n) << 16)

typedef struct { uint32_t *w; uint64_t n, cap; } Out;
static void out(Out *o, const uint32_t *w, uint64_t n) {
    if (o->n + n > o->cap) {
        o->cap = (o->n + n) * 2;
        if (!(o->w = realloc(o->w, o->cap * 4))) rt_fatal("rt: out of memory");
    }
    memcpy(o->w + o->n, w, n * 4), o->n += n;
}
#define EMIT(o, ...) out(o, (const uint32_t[]){__VA_ARGS__}, sizeof((uint32_t[]){__VA_ARGS__}) / 4)

// Position written to transform feedback buffer 0 as a vec4.
static int patch_vertex(const uint32_t *w, uint64_t n, Out *o) {
    uint32_t block = 0, entry = 0;
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == OP_MDECO && (w[i] >> 16) == 5 && w[i + 2] == 0 && w[i + 3] == 11 && w[i + 4] == 0) block = w[i + 1];
        if (op == OP_ENTRY) entry = w[i + 2];
        if (op == OP_FUNCTION) break;
    }
    if (!block || !entry) return 0;
    out(o, w, 5);
    int cap = 0, ex = 0, deco = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!cap) EMIT(o, WORD(OP_CAP, 2), 53), cap = 1;                                  // TransformFeedback
        if (op == OP_DECO || op == OP_MDECO) {
            if (!deco) {
                EMIT(o, WORD(OP_MDECO, 5), block, 0, 35, 0);                              // Offset 0
                EMIT(o, WORD(OP_MDECO, 5), block, 0, 36, 0);                              // XfbBuffer 0
                EMIT(o, WORD(OP_MDECO, 5), block, 0, 37, 16);                             // XfbStride 16
                deco = 1;
            }
        }
        out(o, w + i, len);
        i += len;
        if (op == OP_ENTRY && !ex && (w[i] & 0xffff) != OP_ENTRY) EMIT(o, WORD(OP_EXEC, 3), entry, 11), ex = 1;   // Xfb
    }
    return deco && ex;
}

// The lighting shader: the sum of its shadow map samples, kept in a variable, replaced once the ambient occlusion image
// has been read by as many times the host's sun visibility. 0: not that shader.
static int patch_light(const uint32_t *w, uint64_t n, Out *o) {
    uint32_t bound = w[3], f32 = 0, boolean = 0, var = 0, taps = 0;
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        taps += op == OP_DREF_IMPL || op == OP_DREF_EXPL;
        if (op == OP_TYPE_FLOAT && w[i + 2] == 32) f32 = w[i + 1];
        if (op == OP_TYPE_BOOL) boolean = w[i + 1];
    }
    if (taps < 4 || taps > 16 || !f32 || !boolean) return 0;
    uint8_t *sum = calloc(bound, 1);   // ids made of shadow samples only
    uint8_t *tex = calloc(bound, 1);   // texture samples
    uint32_t *from = calloc(bound, 4); // an extract's first component: the sample it is of
    if (!sum || !from || !tex) rt_fatal("rt: out of memory");
    uint64_t stored = 0, loaded = 0, at = 0;
    uint32_t sample = 0, glsl = 0;
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *a = w + i + 1;
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OP_DREF_IMPL || op == OP_DREF_EXPL) sum[a[1]] = 1;
        else if (op == OP_FADD && sum[a[2]] && sum[a[3]]) sum[a[1]] = sum[a[2]] + sum[a[3]];
        else if (op == OP_STORE && sum[a[1]] == taps) var = stored ? 0 : a[0], stored = i;
        else if (op == OP_LOAD && var && a[2] == var && !loaded) loaded = i;
        else if (op == OP_SAMPLE_LOD) tex[a[1]] = 1;
        else if (op == OP_EXTRACT && len == 5 && a[3] == 0 && tex[a[2]]) from[a[1]] = a[2];
        else if (op == OP_EXTINST && len == 7 && (a[3] == 37 || a[3] == 79) && (from[a[5]] || from[a[4]]) && stored && !loaded)
            sample = from[a[5]] ? from[a[5]] : from[a[4]], at = i + len, glsl = a[2];   // min(material, occlusion.x): NMin since gfx_shader.c nan_safe
    }
    free(sum), free(from), free(tex);
    if (!var || !stored || !loaded || !at || at > loaded) return 0;
    uint32_t id = bound, k05 = id++, k2 = id++, k1n = id++, v = id++, t2 = id++, t = id++, old = id++, c = id++,
             lo = id++, r = id++;
    float fl[3] = {0, 2.0f * (float)taps, -(float)taps};
    uint32_t fw[3];
    memcpy(fw, fl, sizeof fw), fw[0] = MARK;
    out(o, w, 5), o->w[3] = id;
    int consts = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OP_FUNCTION && !consts) {
            EMIT(o, WORD(OP_CONST, 4), f32, k05, fw[0], WORD(OP_CONST, 4), f32, k2, fw[1], WORD(OP_CONST, 4), f32, k1n, fw[2]);
            consts = 1;
        }
        out(o, w + i, len);
        i += len;
        if (i == at)   // y above 0.49: no more than (2 y - 1) times the number of samples
            EMIT(o, WORD(OP_EXTRACT, 5), f32, v, sample, 1, WORD(OP_FMUL, 5), f32, t2, v, k2, WORD(OP_FADD, 5), f32, t, t2, k1n,
                 WORD(OP_LOAD, 4), f32, old, var, WORD(OP_FGT, 5), boolean, c, v, k05,
                 WORD(OP_EXTINST, 7), f32, lo, glsl, 37, t, old, WORD(OP_SELECT, 6), f32, r, c, lo, old, WORD(OP_STORE, 3), var, r);
    }
    return 1;
}

void vk_rt_shader_patch(int vertex, uint32_t **spirv, uint64_t *words) {
    // shortcut: an upscaler picked in a game started without one gets no object motion, until the next start
    static int up = -1;
    if (up < 0) up = strcmp(cfg_value("TB_UPSCALING"), "off") && vk_ctx() && vk_ctx()->has_transform_feedback;
    if (!(vk_rt_mode() || (vertex && up)) || !*spirv || *words < 5) return;
    for (uint64_t i = 5; i < *words; i += (*spirv)[i] >> 16)
        if (!((*spirv)[i] >> 16) || i + ((*spirv)[i] >> 16) > *words) return;
    Out o = {0};
    if (!(vertex ? patch_vertex(*spirv, *words, &o) : patch_light(*spirv, *words, &o))) {
        free(o.w);
        return;
    }
    static volatile int32_t lit;
    if (!vertex && plat_inc32(&lit) <= 4) rt_log("rt: a lighting shader takes the sun's shadow from the rays");
    free(*spirv);
    *spirv = o.w, *words = o.n;
}

// What the rays need to know of a bound shader.
enum { CAPTURES = 1, DISCARDS = 2, LIGHTS = 4 };   // patch_vertex took it; it leaves out fragments; patch_light took it
static int traits(const GfxShader *sh) {
    static struct { const GfxShader *s; int t; } memo[1024];
    if (!sh) return 0;
    uint32_t k = (uint32_t)((uintptr_t)sh * 0x9E3779B97F4A7C15ull >> 54);
    if (memo[k].s != sh) {
        uint64_t n = 0;
        const uint32_t *w = gfx_shader_spirv(sh, &n);
        int t = n > 7 && w[5] == WORD(OP_CAP, 2) && w[6] == 53 ? CAPTURES : 0;
        for (uint64_t i = 5; i < n && w[i] >> 16; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff;
            if (op == OP_KILL || op == OP_TERMINATE || op == OP_DEMOTE) t |= DISCARDS;
            if (op == OP_CONST && w[i + 3] == MARK) t |= LIGHTS;
        }
        memo[k].s = sh, memo[k].t = t;
    }
    return memo[k].t;
}

// ---------------------------------------------------------------- buffers
static int buf_make(Buf *b, VkDeviceSize size, VkBufferUsageFlags use, int host) {
    VkCtx *c = vk_ctx();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = use | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VmaAllocationCreateInfo ai = {.usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = host ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                                  VMA_ALLOCATION_CREATE_MAPPED_BIT : 0};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &b->b, &b->m, &info) != VK_SUCCESS) return *b = (Buf){0}, 0;
    VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b->b};
    b->at = vkGetBufferDeviceAddress(c->device, &di), b->map = info.pMappedData;
    return 1;
}

static void free_all(void) {   // the device is idle
    VkCtx *c = vk_ctx();
    if (R.blas) R.as_destroy(c->device, R.blas, NULL);
    if (R.tlas) R.as_destroy(c->device, R.tlas, NULL);
    R.blas = R.tlas = VK_NULL_HANDLE;
    Buf *b[] = {&R.verts[0], &R.verts[1], &R.blas_mem, &R.tlas_mem, &R.scratch, &R.inst};
    for (int i = 0; i < 6; i++) {
        if (b[i]->b) vmaDestroyBuffer(c->vma, b[i]->b, b[i]->m);
        *b[i] = (Buf){0};
    }
    R.cap = 0, R.vi = 0, R.nmove[0] = R.nmove[1] = 0;
}

static VkAccelerationStructureGeometryKHR geo_tris(int cut, VkDeviceAddress verts) {
    return (VkAccelerationStructureGeometryKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = cut ? 0 : VK_GEOMETRY_OPAQUE_BIT_KHR,   // the sun's rays pass over what is not opaque
        .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                               .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 16, .maxVertex = R.cap * 3 - 1,
                               .vertexData.deviceAddress = verts, .indexType = VK_INDEX_TYPE_NONE_KHR}};
}

static VkAccelerationStructureGeometryKHR geo_inst(void) {
    return (VkAccelerationStructureGeometryKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                               .data.deviceAddress = R.inst.at}};
}

static VkAccelerationStructureBuildGeometryInfoKHR build_info(int top, const VkAccelerationStructureGeometryKHR *g) {
    return (VkAccelerationStructureBuildGeometryInfoKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = top ? 1 : 2, .pGeometries = g};
}

static int as_make(int top, uint32_t prims, Buf *mem, VkAccelerationStructureKHR *as, VkDeviceSize *scratch) {
    VkDevice d = vk_ctx()->device;
    VkAccelerationStructureGeometryKHR g[2] = {top ? geo_inst() : geo_tris(0, R.verts[0].at), geo_tris(1, R.verts[0].at)};
    VkAccelerationStructureBuildGeometryInfoKHR bi = build_info(top, g);
    uint32_t most[2] = {top ? 1 : prims - CUT(prims), CUT(prims)};
    VkAccelerationStructureBuildSizesInfoKHR sz = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    R.as_sizes(d, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, most, &sz);
    if (!buf_make(mem, sz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, 0)) return 0;
    VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                                               .buffer = mem->b, .size = sz.accelerationStructureSize, .type = bi.type};
    if (R.as_create(d, &ci, NULL, as) != VK_SUCCESS) return *as = VK_NULL_HANDLE, 0;
    if (sz.buildScratchSize > *scratch) *scratch = sz.buildScratchSize;
    return 1;
}

static VkDeviceAddress as_address(VkAccelerationStructureKHR as) {
    VkAccelerationStructureDeviceAddressInfoKHR ai = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                      .accelerationStructure = as};
    return R.as_at(vk_ctx()->device, &ai);
}

static int verts_make(int i) {
    return buf_make(&R.verts[i], (VkDeviceSize)R.cap * 48,
                    VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        (vk_rt_mode() ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0), 0);
}

static int make_all(uint32_t tris) {
    R.cap = tris;
    VkDeviceSize scratch = 0;
    if (!verts_make(0)) {
        free_all();
        R.ok = 0;
        return rt_log("rt: no memory for %u triangles", tris), 0;
    }
    if (!vk_rt_mode()) return 1;
    if (!buf_make(&R.inst, sizeof(VkAccelerationStructureInstanceKHR),
                  VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, 1) ||
        !as_make(0, tris, &R.blas_mem, &R.blas, &scratch) || !as_make(1, 1, &R.tlas_mem, &R.tlas, &scratch) ||
        !buf_make(&R.scratch, scratch + R.scratch_align, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0)) {
        free_all();
        R.ok = 0;
        return rt_log("rt: no memory for %u triangles: ray tracing off", tris), 0;
    }
    VkAccelerationStructureInstanceKHR in = {.transform.matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}, .mask = 0xff,
                                             .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
                                             .accelerationStructureReference = as_address(R.blas)};
    memcpy(R.inst.map, &in, sizeof in);
    vmaFlushAllocation(vk_ctx()->vma, R.inst.m, 0, VK_WHOLE_SIZE);
    R.tlas_at = as_address(R.tlas);
    rt_log("rt: room for %u triangles, %.0f MB", tris, (tris * 48.0 + (double)scratch) / 1048576.0);
    return 1;
}

static int init(void) {
    R.tried = 1;
    VkCtx *c = vk_ctx();
    VkDevice d = c->device;
#define GET(f, name) if (!(R.f = (PFN_##name)vkGetDeviceProcAddr(d, #name))) return rt_log("rt: " #name " is missing: off"), 0
    GET(bind, vkCmdBindTransformFeedbackBuffersEXT);
    GET(begin, vkCmdBeginTransformFeedbackEXT);
    GET(end, vkCmdEndTransformFeedbackEXT);
    if (vk_rt_mode()) {
    GET(as_create, vkCreateAccelerationStructureKHR);
    GET(as_destroy, vkDestroyAccelerationStructureKHR);
    GET(as_sizes, vkGetAccelerationStructureBuildSizesKHR);
    GET(as_at, vkGetAccelerationStructureDeviceAddressKHR);
    GET(as_build, vkCmdBuildAccelerationStructuresKHR);
    }
    if (!(R.barrier = (PFN_vkCmdPipelineBarrier2)vkGetDeviceProcAddr(d, "vkCmdPipelineBarrier2"))) return 0;
#undef GET
    VkPhysicalDeviceAccelerationStructurePropertiesKHR ap = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &ap};
    if (vk_rt_mode()) vkGetPhysicalDeviceProperties2(c->phys, &p2);
    R.scratch_align = ap.minAccelerationStructureScratchOffsetAlignment ? ap.minAccelerationStructureScratchOffsetAlignment : 256;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &pr};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof rt_world_spv,
                                   .pCode = rt_world_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(d, &mi, NULL, &m);
    VkResult r = vkCreatePipelineLayout(d, &li, NULL, &R.lay);
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = R.lay};
    if (m && r == VK_SUCCESS) r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &R.world);
    if (m) vkDestroyShaderModule(d, m, NULL);
    if (!m || r != VK_SUCCESS) return rt_log("rt: its pipeline could not be created: ray tracing off"), 0;
    return (R.ok = 1) && make_all(TRIS_FIRST);
}

// ---------------------------------------------------------------- the frame
// world = m * (x, y, w, 1) for a perspective camera, m * (x, y, z, 1) for the sun's, from vp (row vectors).
static int clip_to_world(const float vp[16], float m[16]) {
    int k = fabsf(vp[3]) + fabsf(vp[7]) + fabsf(vp[11]) > 1e-6f ? 3 : 2;
    double a[3][3], t[3], inv[3][3];   // clip[c] = sum a[c][r] world[r] + t[c]
    for (int c = 0; c < 3; c++) {
        int s = c < 2 ? c : k;
        for (int r = 0; r < 3; r++) a[c][r] = vp[r * 4 + s];
        t[c] = vp[12 + s];
    }
    double det = 0;
    for (int i = 0; i < 3; i++) {
        int b = (i + 1) % 3, e = (i + 2) % 3;
        det += a[0][i] * (a[1][b] * a[2][e] - a[1][e] * a[2][b]);
        for (int j = 0; j < 3; j++) {
            int p = (j + 1) % 3, q = (j + 2) % 3;
            inv[i][j] = a[p][b] * a[q][e] - a[p][e] * a[q][b];
        }
    }
    if (!isfinite(det) || fabs(det) < 1e-18) return 0;
    for (int i = 0; i < 3; i++) {
        double w = 0;
        for (int j = 0; j < 3; j++) inv[i][j] /= det, m[j * 4 + i] = (float)inv[i][j], w -= inv[i][j] * t[j];
        m[12 + i] = (float)w;
    }
    m[3] = m[7] = m[11] = k == 3 ? 1.0f : 0.0f, m[15] = 1;   // [3]: which of w and z the shader takes
    return 1;
}

// The draw's camera block: view, projection and their product, for row vectors. Most vertex shaders have it in c3; those
// that bend what they draw keep the object's values there and the camera in c4. Its address, or 0; c is work space.
static int camera_read(uint64_t at, float c[48]) {
    if (!vk_usnap_copy(at, 192, c)) memcpy(c, (const void *)(uintptr_t)at, 192);
    return 1;
}
static uint64_t camera(VkExec *ex, const GfxShader *vs, float c[48]) {
    static struct { const GfxShader *s; int slot; } memo[256];   // slot + 1
    uint32_t k = (uint32_t)((uintptr_t)vs * 0x9E3779B97F4A7C15ull >> 56);
    int known = memo[k].s == vs ? memo[k].slot : 0;
    for (int i = known ? known - 1 : 0; i < 2; i++) {
        const p_bind_buf *b = &ex->ubo[VS][i];
        if (!b->addr || b->size < 192) continue;
        if (known) return b->addr;
        camera_read(b->addr, c);
        int ok = 1;
        for (int r = 0; r < 4 && ok; r++)
            for (int q = 0; q < 4 && ok; q++) {
                double v = 0, m = 1e-6;
                for (int j = 0; j < 4; j++) v += (double)c[r * 4 + j] * c[16 + j * 4 + q], m += fabs((double)c[r * 4 + j] * c[16 + j * 4 + q]);
                ok = fabs(v - c[32 + r * 4 + q]) <= 1e-3 * m;   // also false for what is not a number
            }
        if (ok) return memo[k].s = vs, memo[k].slot = i + 1, b->addr;
    }
    return 0;
}

typedef struct { VkBuffer b; VkDeviceSize o, n; int on; } CapArg;
static void cap_cmd(VkCommandBuffer cb, const void *p) {
    const CapArg *a = p;
    if (a->on) R.bind(cb, 0, 1, &a->b, &a->o, &a->n), R.begin(cb, 0, 0, NULL, NULL);
    else R.end(cb, 0, 0, NULL, NULL);
}

// Around a draw of n vertices (with its instances): not 0 when its triangles are taken, and vk_rt_draw_end follows it
// with the value.
// id: which of its shader's draws it is.
int vk_rt_draw_begin(VkExec *ex, const GfxShader *vs, const GfxShader *fs, int prim, uint64_t n, uint64_t id) {
    if (!vk_rt_mode() && !motion_on()) return 0;
    if (R.closed || ex->pass_ncolor || !ex->depth.image || prim != NVN_DRAW_PRIMITIVE_TRIANGLES || !vs || n < 3) return 0;
    if (!R.tried) init();
    if (!R.ok || !(traits(vs) & CAPTURES)) return 0;
    n -= n % 3;   // ponytail: an instance whose count is no multiple of 3 would shift the ones after it; none seen
    float c[48];
    uint64_t pass = (uint64_t)(uintptr_t)ex->depth.image * 31 + (uint64_t)ex->depth.base_layer, cam = camera(ex, vs, c);
    if (!cam) return 0;
    int cut = (traits(fs) & DISCARDS) != 0;
    const VkPipeState *st = &ex->pipe;
    uint32_t flags = (uint32_t)(st->poly.cull & 3) | (st->poly.front == NVN_FRONT_FACE_CW ? 4u : 0u) |
                     (st->depth_clamp ? 8u : 0u) | (nvn_depth_minus_w() ? 16u : 0u);
    Seg *g = R.open[cut].s;
    if (!g || R.open[cut].cam != cam || R.open[cut].pass != pass || g->flags != flags) {
        if (R.nseg == SEGS) return 0;
        g = &R.seg[R.nseg];
        if (!camera_read(cam, c) || !clip_to_world(c + 32, g->m)) return 0;
        g->flags = flags, g->first = (cut ? (R.cap - CUT(R.cap)) * 3 : 0) + R.nv[cut], g->n = 0;
        R.nseg++, R.open[cut].s = g, R.open[cut].cam = cam, R.open[cut].pass = pass;
    }
    int sun = g->m[3] == 0;
    if (sun && (cut || !vk_rt_mode())) return 0;   // the game's shadow map has it
    if (R.nv[cut] + n > (uint64_t)(cut ? CUT(R.cap) : R.cap - CUT(R.cap)) * 3) {
        R.missed += cut ? n / 3 * 4 : n / 3;   // in the buffer's whole size
        return 0;
    }
    CapArg a = {R.verts[R.vi].b, (VkDeviceSize)(g->first + g->n) * 16, n * 16, 1};
    rec_call(cap_cmd, ex->cb, &a, sizeof a);
    if (!sun && R.nmove[R.vi] < MOVES)
        R.move[R.vi][R.nmove[R.vi]++] = (Move){((id ^ (uintptr_t)vs) * 0x100000001b3ull ^ ex->vbuf[0].address) * 0x9E3779B97F4A7C15ull,
                                               cam, g->first + g->n, (uint32_t)n};
    R.nv[cut] += (uint32_t)n, g->n += (uint32_t)n, R.draws++;
    if (!sun || !R.lit) return 1;
    VkRect2D none = {{0, 0}, {0, 0}};
    vkCmdSetScissorWithCount(ex->cb, 1, &none);   // its triangles are taken, its shadow is the rays'
    return 2;
}

void vk_rt_draw_end(VkExec *ex, int taken) {
    CapArg a = {0};
    rec_call(cap_cmd, ex->cb, &a, sizeof a);
    if (taken < 2) return;
    VkRect2D r = vk_exec_scissor(ex);
    vkCmdSetScissorWithCount(ex->cb, 1, &r);
}

typedef struct { uint32_t tris[2]; VkDeviceAddress verts; } BuildArg;   // verts: the recorder may run this when R.vi is the next frame's
static void barrier_cmd(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    R.barrier(cb, &di);   // the recorder makes this call: not through vk_rec.h
}
static void barrier_rec(VkCommandBuffer cb, const void *p) { (void)p, barrier_cmd(cb); }
static void build_cmd(VkCommandBuffer cb, const void *p) {
    const BuildArg *a = p;
    barrier_cmd(cb);
    for (int top = 0; top < 2; top++) {
        VkAccelerationStructureGeometryKHR g[2] = {top ? geo_inst() : geo_tris(0, a->verts), geo_tris(1, a->verts)};
        VkAccelerationStructureBuildGeometryInfoKHR bi = build_info(top, g);
        bi.dstAccelerationStructure = top ? R.tlas : R.blas;
        bi.scratchData.deviceAddress = ALIGN(R.scratch.at, R.scratch_align);
        VkAccelerationStructureBuildRangeInfoKHR rg[2] = {
            {.primitiveCount = top ? 1 : a->tris[0]}, {.primitiveCount = a->tris[1], .primitiveOffset = (R.cap - CUT(R.cap)) * 48}};
        const VkAccelerationStructureBuildRangeInfoKHR *pr = rg;
        R.as_build(cb, 1, &bi, &pr);
        barrier_cmd(cb);
    }
}

// This frame's triangles from their clip spaces to the world.
static void place(VkExec *ex) {
    VkCommandBuffer cb = ex->cb;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, R.world);
    for (int i = 0; i < R.nseg; i++)
        for (uint32_t at = 0; at < R.seg[i].n / 3; at += 65535u * 64u) {
            uint32_t n = R.seg[i].n / 3 - at;
            if (n > 65535u * 64u) n = 65535u * 64u;
            struct { float m[16]; uint64_t at; uint32_t n, flags; } pc = {
                .at = R.verts[R.vi].at + (R.seg[i].first + 3ull * at) * 16, .n = n, .flags = R.seg[i].flags};
            memcpy(pc.m, R.seg[i].m, 64);
            vkCmdPushConstants(cb, R.lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            vkCmdDispatch(cb, (n + 63) / 64, 1, 1);
        }
    R.placed = 1;
}

// Outside a pass, behind a full barrier: this frame's structure, its address and its solid and its alpha-tested
// triangles' (3 vec4 each, world space). 0 when there is none.
int vk_rt_build(VkExec *ex, uint64_t *tlas, uint64_t verts[2]) {
    if (!vk_rt_mode() || R.closed || !R.ok) return 0;
    R.closed = 1;
    if (!R.nv[0]) return 0;
    VkCommandBuffer cb = ex->cb;
    place(ex);
    BuildArg a = {{R.nv[0] / 3, R.nv[1] / 3}, R.verts[R.vi].at};
    rec_call(build_cmd, cb, &a, sizeof a);
    if (vk_gpuprof_on()) vk_gpuprof_mark(ex, 6, 9);
    ex->recorded += 4;
    if (!R.logged) R.logged = 1, rt_log("rt: %u triangles of %d runs of draws in the first frame", a.tris[0] + a.tris[1], R.nseg);
    *tlas = R.tlas_at, verts[0] = R.verts[R.vi].at, verts[1] = R.verts[R.vi].at + (R.cap - CUT(R.cap)) * 48ull;
    return 1;
}

// ---------------------------------------------------------------- motion vectors
static int mv_init(void) {
    static int tried;
    if (tried) return R.mv_pipe != VK_NULL_HANDLE;
    tried = 1;
    VkDevice d = vk_ctx()->device;
    if (!vk_pipeline_push_fn()) return 0;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 1, .pBindings = &b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &R.mv_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkShaderModuleCreateInfo mi[2] = {{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof obj_mv_vert_spv,
                                       .pCode = obj_mv_vert_spv},
                                      {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof obj_mv_frag_spv,
                                       .pCode = obj_mv_frag_spv}};
    VkShaderModule m[2] = {0};
    if (vkCreateDescriptorSetLayout(d, &dci, NULL, &R.mv_dsl) == VK_SUCCESS &&
        vkCreatePipelineLayout(d, &li, NULL, &R.mv_lay) == VK_SUCCESS &&
        vkCreateShaderModule(d, &mi[0], NULL, &m[0]) == VK_SUCCESS && vkCreateShaderModule(d, &mi[1], NULL, &m[1]) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo st[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = m[0], .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = m[1], .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 3};
        VkPipelineColorBlendStateCreateInfo bl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = 1, .pAttachments = &ba};
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = 2, .pDynamicStates = dyn};
        VkFormat fmt = VK_FORMAT_R16G16_SFLOAT;
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                            .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
        VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                           .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pColorBlendState = &bl, .pDynamicState = &ds, .layout = R.mv_lay};
        if (vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gi, NULL, &R.mv_pipe) != VK_SUCCESS) R.mv_pipe = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; i++)
        if (m[i]) vkDestroyShaderModule(d, m[i], NULL);
    if (!R.mv_pipe) rt_log("rt: no pipeline for the objects' own motion: they keep the camera's");
    return R.mv_pipe != VK_NULL_HANDLE;
}

static int by_key(const void *a, const void *b) {   // and in the order they were drawn
    const Move *x = a, *y = b;
    return x->key != y->key ? (x->key < y->key ? -1 : 1) : x->first < y->first ? -1 : x->first > y->first;
}
static int by_first(const void *a, const void *b) {
    const uint32_t *x = a, *y = b;
    return x[0] < y[0] ? -1 : x[0] > y[0];
}

// What moved on its own, drawn into the motion image (render size w x h, GENERAL) over the camera's motion, outside a
// pass. cam: the scene camera's block; now, was: this frame's and last frame's world to clip (column vectors, row by
// row); proj: this frame's projection; jit: this frame's jitter in pixels; zv: the scene depth. 1: something was drawn.
int vk_rt_motion(VkExec *ex, uint64_t cam, const double now[16], const double was[16], const float proj[16],
                 const float jit[2], VkImageView zv, VkImageView mv, uint32_t w, uint32_t h) {
    if (!motion_on() || !R.ok || !mv_init()) return 0;
    R.closed = R.moved = 1;
    if (!R.placed && R.nseg) place(ex);
    Move *a = R.move[R.vi], *b = R.move[R.vi ^ 1];
    int na = R.nmove[R.vi], nb = R.nmove[R.vi ^ 1], n = 0;
    static uint32_t run[MOVES][3];   // first vertex now and last frame, how many
    qsort(a, (size_t)na, sizeof *a, by_key);
    for (int i = 0, j = 0; i < na; i++) {   // last frame's are sorted already
        while (j < nb && b[j].key < a[i].key) j++;
        if (j == nb) break;
        if (b[j].key != a[i].key || b[j].n != a[i].n) continue;
        if (a[i].cam == cam) run[n][0] = a[i].first, run[n][1] = b[j].first, run[n++][2] = a[i].n;
        j++;
    }
    static uint64_t frames, drawn, seen, runs;
    seen += (uint64_t)na, drawn += (uint64_t)n;
    if (!n) return 0;
    qsort(run, (size_t)n, sizeof *run, by_first);
    int k = 0;
    for (int i = 1; i < n; i++)   // what follows the same draws as last frame goes with them
        if (run[k][0] + run[k][2] == run[i][0] && run[k][1] + run[k][2] == run[i][1]) run[k][2] += run[i][2];
        else memmove(run[++k], run[i], sizeof *run);
    n = k + 1, runs += (uint64_t)n;
    if (++frames % 600 == 0) {
        rt_log("rt: objects' motion: %.0f draws a frame, %.0f known from the last one, in %.0f runs", seen / 600.0, drawn / 600.0, runs / 600.0);
        seen = drawn = runs = 0;
    }
    struct { float now[3][4], was[3][4]; uint64_t at, at_was; float depth[2]; uint32_t size, pad; } pc = {.size = w | h << 16};
    for (int i = 0; i < 4; i++)
        for (int q = 0; q < 2; q++) {
            const double *m = q ? was : now;
            float (*o)[4] = q ? pc.was : pc.now;
            o[0][i] = (float)((m[i] * 0.5 + m[12 + i] * 0.5) * w + m[12 + i] * jit[0]);   // the same jitter in both
            o[1][i] = (float)((m[12 + i] * 0.5 - m[4 + i] * 0.5) * h + m[12 + i] * jit[1]);
            o[2][i] = (float)m[12 + i];
        }
    pc.depth[0] = proj[10] / proj[14], pc.depth[1] = proj[11] - pc.depth[0] * proj[15];
    if (nvn_depth_minus_w()) pc.depth[0] = pc.depth[0] * 0.5f + 0.5f, pc.depth[1] *= 0.5f;
    VkCommandBuffer cb = ex->cb;
    rec_call(barrier_rec, cb, NULL, 0);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = mv,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    VkDescriptorImageInfo zi = {VK_NULL_HANDLE, zv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &zi};
    VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, R.mv_pipe);
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_GRAPHICS, R.mv_lay, 0, 1, &wr);
    for (int i = 0; i < n; i++) {
        pc.at = R.verts[R.vi].at + run[i][0] * 16ull, pc.at_was = R.verts[R.vi ^ 1].at + run[i][1] * 16ull;
        vkCmdPushConstants(cb, R.mv_lay, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(cb, run[i][2], 1, 0, 0);
    }
    vkCmdEndRendering(cb);
    vk_exec_draw_new_cb();   // its pipeline and sets are bound: the game's next draw sets its own
    ex->dirty = VK_EXEC_DIRTY_ALL;
    ex->recorded += n;
    return 1;
}

// The lighting draw that follows has the sun from the rays, if its shader (fs) asks for it.
void vk_rt_lit(const GfxShader *fs) {
    R.lit = (traits(fs) & LIGHTS) ? 2 : 0;
}

void vk_rt_frame(void) {
    static uint64_t frames;
    if (!R.tried) return;
    if (R.missed) {   // more triangles than there is room for: larger buffers, once the GPU is done with these
        uint32_t want = R.cap + (uint32_t)R.missed;
        want = want + want / 4;
        if (want > TRIS_MAX) want = TRIS_MAX;
        if (R.ok && want > R.cap) {
            rec_drain();
            vk_queue_lock();
            vkDeviceWaitIdle(vk_ctx()->device);
            vk_queue_unlock();
            free_all();
            make_all(want);
        }
    }
    if (++frames % 600 == 0) rt_log("rt: %u triangles in %d runs of draws, %llu draws a frame", (R.nv[0] + R.nv[1]) / 3, R.nseg, (unsigned long long)R.draws);
    if (R.lit) R.lit--;   // a frame without lighting by rays: the maps get everything again
    // last frame's triangles are kept only behind a frame with motion vectors, and with the same camera as theirs
    if (!(R.ok && R.moved && motion_on() && (R.verts[R.vi ^ 1].b || verts_make(R.vi ^ 1)))) R.nmove[R.vi ^ 1] = 0;
    else R.vi ^= 1;
    R.nmove[R.vi] = 0, R.moved = R.placed = 0;
    R.closed = 0, R.nv[0] = R.nv[1] = 0, R.open[0].s = R.open[1].s = NULL, R.nseg = 0, R.draws = 0, R.missed = 0;
}

void vk_rt_release(void) {
    VkCtx *c = vk_ctx();
    if (!c || !R.tried) return;
    free_all();
    if (R.world) vkDestroyPipeline(c->device, R.world, NULL);
    if (R.lay) vkDestroyPipelineLayout(c->device, R.lay, NULL);
    if (R.mv_pipe) vkDestroyPipeline(c->device, R.mv_pipe, NULL);
    if (R.mv_lay) vkDestroyPipelineLayout(c->device, R.mv_lay, NULL);
    if (R.mv_dsl) vkDestroyDescriptorSetLayout(c->device, R.mv_dsl, NULL);
    R.mv_pipe = VK_NULL_HANDLE, R.mv_lay = VK_NULL_HANDLE, R.mv_dsl = VK_NULL_HANDLE;
    R.world = VK_NULL_HANDLE, R.lay = VK_NULL_HANDLE, R.ok = 0, R.closed = 1;
}
