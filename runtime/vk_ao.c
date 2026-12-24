// Ambient occlusion and indirect light for Snowdrop's deferred frame (TB_AO = off, low, high or gi).
//
// Mario + Rabbids lights its picture in one full-screen draw into the light target (R11G11B10F, the scene depth
// attached): the sun with its shadow cascades, and an ambient light from irradiance volumes that it multiplies by its own
// ambient occlusion, an R8 image of a fixed 960x540 made two passes before. vk_ao_lighting recognises that draw by what
// it samples (the scene's normals, that R8 image) and, before it:
//  1. sd_prep.comp: the view z at half the scene's resolution;
//  2. sd_ao.comp: occlusion, and at gi one bounce of the light last frame's picture had, from the depth buffer;
//  3. sd_temporal.comp, sd_blur.comp: averaged over frames and over the surface;
//  4. sd_up.comp: the visibility at the scene's resolution.
// The lighting draw then samples that image in place of the game's (vk_ao_swap_*, vk_exec_draw.c tex_info), so the
// occlusion takes ambient light only, exactly where the game's own did; its fog, sun and lamps stay as they are. After
// the draw, gi adds the bounced light times the surface's colour (sd_apply.frag), and the lit picture is kept for the
// next frame (sd_keep.comp). Transparent surfaces, fog and post-processing come later, untouched.
// The camera is the lighting draw's own block: its fragment stage's c3, row-vector matrices.
// Live: the setting is read again whenever cfg_version moves. TB_AO_DEBUG=1 shows the visibility, 2 the bounced light.
#include "vk.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "hdr_fullscreen_spv.h"
#include "host.h"
#include "nvn_api.h"
#include "sd_ao_spv.h"
#include "sd_apply_spv.h"
#include "sd_blur_spv.h"
#include "sd_keep_spv.h"
#include "sd_prep_spv.h"
#include "sd_rt_spv.h"
#include "sd_temporal_spv.h"
#include "sd_up_spv.h"
#include "tex.h"
#include "vk_dlaa.h"
#include "vk_exec.h"

#define CAM_BYTES 320u         // c3 rows 0-19: view, projection, their product, inverse view, inverse projection
#define AO_RADIUS 2.0f         // world units
#define AO_POWER 1.8f
#define AO_REACH 5.0f          // the search covers at most 1/AO_REACH of the picture's height
#define GI_MAX 24.0f           // the largest light a bounce carries
#define SUN_SIZE 0.012f        // the tangent of the sun's radius: how fast a traced shadow softens
#define RT_REACH 6.0f          // world units a light ray goes
#define RT_RAYS 2.0f           // light rays of a trace texel and frame
#define RT_ALBEDO 0.35f        // the colour of what the last picture did not show
#define UBO_SLOTS 16u          // frames the GPU may still be reading
#define FS 1                   // the fragment stage in VkExec (NVN order)
#define B_SAMPLED 8            // bindings 1..8
#define B_STORAGE 2            // bindings 9, 10
#define CUT_DIST 5.0           // a camera that moved or turned more than this in a frame starts a new average
#define CUT_COS 0.85

enum { P_PREP, P_AO, P_TEMPORAL, P_BLUR, P_UP, P_KEEP, P_RT, P_N };
enum { IM_Z, IM_NEW, IM_SUN, IM_HIST0, IM_HIST1, IM_AUX0, IM_AUX1, IM_BLUR0, IM_BLUR1, IM_SB0, IM_SB1, IM_KEEP0,
       IM_KEEP1, IM_VIS, IM_N };

typedef struct {   // sd_common.glsl Frame
    float view[16], inv_view[16], prev[16], prev_view[16];
    float zc[4], proj[4], size[4], ao[4], gi[4], misc[4], sun[4], sun_color[4], rt[4];
    uint64_t rta[3];
    float jitter[2];
} FrameBlock;

VkImage vk_ao_swap_img;
VkImageView vk_ao_swap_view;

static struct {
    int level, debug;          // 0 off, 1 low, 2 high, 3 gi
    unsigned cfg_seen;
    int cfg_read;
    int tried, ok, logged;
    VkSampler nearest, linear;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout lay;
    VkPipeline comp[P_N];
    struct { VkFormat fmt; int debug; VkPipeline p; } apply[4];
    int napply;
    VkBuffer ubo;
    VmaAllocation ubo_mem;
    uint8_t *ubo_map;
    uint32_t ubo_stride, ubo_slot;
    struct { VkImage img; VmaAllocation mem; VkImageView view; } im[IM_N];
    uint32_t w, h, hw, hh;     // the scene's size and the trace's
    // between frames
    uint32_t frame;
    int cur, hist_ok;          // which of each pair this frame writes; last frame's is valid
    double vp_prev[16], view_prev[16];
    // this frame
    VkImage game_ao;           // the game's own occlusion image, once drawn
    int state;                 // 0 waiting for the lighting draw, 1 before it is recorded, 2 recorded, 3 done
    VkExecTarget light, depth;
    VkImageView albedo, props;
    VkDescriptorBufferInfo block;
    uint32_t missed;
} A;

static void read_settings(void) {
    unsigned v = cfg_version();
    if (A.cfg_read && v == A.cfg_seen) return;
    A.cfg_read = 1, A.cfg_seen = v;
    const char *q = cfg_value("TB_AO"), *e = cfg_get("TB_AO_DEBUG");
    int level = !strcmp(q, "gi") ? 3 : !strcmp(q, "high") ? 2 : !strcmp(q, "low") ? 1 : 0;
    A.debug = e ? atoi(e) : 0;
    int rt = vk_rt_mode();   // its passes run here: at the least with the quick occlusion, or with the light traced too
    if (rt && level < (rt == 2 ? 3 : 1)) level = rt == 2 ? 3 : 1;
    if (level != A.level) {
        rt_log("vk: ambient occlusion %s", level == 3 ? "gi" : level == 2 ? "high" : level ? "low" : "off");
        A.hist_ok = 0;
    }
    A.level = level;
}

// ---------------------------------------------------------------- pipelines
static VkShaderModule module(const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    return vkCreateShaderModule(vk_ctx()->device, &mi, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

static VkPipeline comp_pipeline(const uint32_t *code, size_t size) {
    VkDevice d = vk_ctx()->device;
    VkShaderModule m = module(code, size);
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = A.lay};
    VkPipeline p = VK_NULL_HANDLE;
    if (m && vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    if (m) vkDestroyShaderModule(d, m, NULL);
    return p;
}

static int init(void) {
    A.tried = 1;
    VkCtx *c = vk_ctx();
    VkDevice d = c->device;
    if (!vk_pipeline_push_fn()) return rt_log("vk: ambient occlusion off: no push descriptors"), 0;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE}, sl = si;
    sl.magFilter = sl.minFilter = VK_FILTER_LINEAR;
    VkDescriptorSetLayoutBinding b[1 + B_SAMPLED + B_STORAGE];
    for (uint32_t i = 0; i < 1 + B_SAMPLED + B_STORAGE; i++)
        b[i] = (VkDescriptorSetLayoutBinding){
            .binding = i, .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | (i <= B_SAMPLED ? VK_SHADER_STAGE_FRAGMENT_BIT : 0),
            .descriptorType = !i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                              : i <= B_SAMPLED ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 1 + B_SAMPLED + B_STORAGE, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &A.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkDeviceSize al = c->props.limits.minUniformBufferOffsetAlignment;
    A.ubo_stride = (uint32_t)((sizeof(FrameBlock) + al - 1) / al * al);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)UBO_SLOTS * A.ubo_stride,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vkCreateSampler(d, &si, NULL, &A.nearest) != VK_SUCCESS || vkCreateSampler(d, &sl, NULL, &A.linear) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(d, &dci, NULL, &A.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(d, &li, NULL, &A.lay) != VK_SUCCESS ||
        vmaCreateBuffer(c->vma, &bi, &ai, &A.ubo, &A.ubo_mem, &info) != VK_SUCCESS)
        return rt_log("vk: ambient occlusion off: its layouts could not be created"), 0;
    A.ubo_map = info.pMappedData;
    A.comp[P_PREP] = comp_pipeline(sd_prep_spv, sizeof sd_prep_spv);
    A.comp[P_AO] = comp_pipeline(sd_ao_spv, sizeof sd_ao_spv);
    A.comp[P_TEMPORAL] = comp_pipeline(sd_temporal_spv, sizeof sd_temporal_spv);
    A.comp[P_BLUR] = comp_pipeline(sd_blur_spv, sizeof sd_blur_spv);
    A.comp[P_UP] = comp_pipeline(sd_up_spv, sizeof sd_up_spv);
    A.comp[P_KEEP] = comp_pipeline(sd_keep_spv, sizeof sd_keep_spv);
    if (vk_rt_mode()) A.comp[P_RT] = comp_pipeline(sd_rt_spv, sizeof sd_rt_spv);
    for (int i = 0; i < P_N; i++)
        if (!A.comp[i] && (i != P_RT || vk_rt_mode())) return rt_log("vk: ambient occlusion off: its pipelines could not be created"), 0;
    return A.ok = 1;
}

// The full-screen draw that adds the bounced light to a target of format fmt (debug: replaces it).
static VkPipeline apply_pipeline(VkFormat fmt, int debug) {
    for (int i = 0; i < A.napply; i++)
        if (A.apply[i].fmt == fmt && A.apply[i].debug == debug) return A.apply[i].p;
    if (A.napply == 4) return VK_NULL_HANDLE;
    VkDevice d = vk_ctx()->device;
    VkShaderModule vs = module(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv), fs = module(sd_apply_spv, sizeof sd_apply_spv);
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs,
         .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs,
         .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                            .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = debug ? VK_FALSE : VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .colorWriteMask = 7};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                       .stageCount = 2, .pStages = st, .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds,
                                       .layout = A.lay};
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && fs && vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gi, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    if (vs) vkDestroyShaderModule(d, vs, NULL);
    if (fs) vkDestroyShaderModule(d, fs, NULL);
    if (!p) return rt_log("vk: ambient occlusion: no apply pipeline for format %d", (int)fmt), VK_NULL_HANDLE;
    A.apply[A.napply].fmt = fmt, A.apply[A.napply].debug = debug, A.apply[A.napply++].p = p;
    return p;
}

// ---------------------------------------------------------------- images
static void free_images(void) {   // submissions in flight may still use them
    for (int i = 0; i < IM_N; i++) {
        if (A.im[i].view) vk_defer_view(A.im[i].view);
        if (A.im[i].img) vk_defer_image(A.im[i].img, A.im[i].mem);
    }
    memset(A.im, 0, sizeof A.im);
    A.w = A.h = 0, A.hist_ok = 0;
}

static int ensure_images(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    if (A.w == w && A.h == h) return 1;
    VkCtx *c = vk_ctx();
    free_images();
    uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2;
    VkImageMemoryBarrier2 ib[IM_N];
    for (int i = 0; i < IM_N; i++) {
        VkFormat f = i == IM_Z ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {i == IM_VIS ? w : hw, i == IM_VIS ? h : hh, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = f, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vmaCreateImage(c->vma, &ii, &ai, &A.im[i].img, &A.im[i].mem, NULL) != VK_SUCCESS) {
            A.im[i].img = VK_NULL_HANDLE;
            return free_images(), 0;
        }
        vi.image = A.im[i].img;
        if (vkCreateImageView(c->device, &vi, NULL, &A.im[i].view) != VK_SUCCESS) {
            A.im[i].view = VK_NULL_HANDLE;
            return free_images(), 0;
        }
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = A.im[i].img,
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    }
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = IM_N,
                           .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    A.w = w, A.h = h, A.hw = hw, A.hh = hh;
    return 1;
}

// ---------------------------------------------------------------- recording
static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

// The frame block, ns sampled views from binding 1 (the linear sampler for index lin) and nd storage views from 9.
static void push(VkCommandBuffer cb, VkPipelineBindPoint bp, const VkImageView *s, int ns, int lin, const VkImageView *d,
                 int nd) {
    VkDescriptorImageInfo ii[B_SAMPLED + B_STORAGE];
    VkWriteDescriptorSet w[1 + B_SAMPLED + B_STORAGE];
    w[0] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &A.block};
    for (int i = 0; i < ns + nd; i++) {
        int st = i >= ns;
        ii[i] = (VkDescriptorImageInfo){st ? VK_NULL_HANDLE : i == lin ? A.linear : A.nearest, st ? d[i - ns] : s[i],
                                        VK_IMAGE_LAYOUT_GENERAL};
        w[1 + i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = (uint32_t)(st ? 1 + B_SAMPLED + i - ns : 1 + i),
            .descriptorCount = 1, .pImageInfo = &ii[i],
            .descriptorType = st ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    }
    rec_push(vk_pipeline_push_fn(), cb, bp, A.lay, 0, (uint32_t)(1 + ns + nd), w);
}

#define VIEWS(...) (const VkImageView[]){__VA_ARGS__}, (int)(sizeof((VkImageView[]){__VA_ARGS__}) / sizeof(VkImageView))
#define IM(i) A.im[i].view

static void bind_comp(VkExec *ex, int pipe) { vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.comp[pipe]); }

static void run(VkExec *ex, int pipe, uint32_t w, uint32_t h) {
    vkCmdDispatch(ex->cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(ex->cb);
    if (vk_gpuprof_on()) vk_gpuprof_mark(ex, 6, (uint64_t)pipe + 1);
}

static VkImageView color_view(const VkTexImage *t, VkFormat f) {
    return vk_exec_target_view(t, f, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
}

static VkImageView depth_view(void) {
    const VkExecTarget *z = &A.depth;
    return vk_exec_target_view(z->img, z->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, z->level, z->base_layer, 1, 0);
}

// out = a x b of matrices for row vectors: the product applies a first.
static void mul(const double a[16], const double b[16], double out[16]) {
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            double v = 0;
            for (int j = 0; j < 4; j++) v += a[r * 4 + j] * b[j * 4 + k];
            out[r * 4 + k] = v;
        }
}

// The frame block from the lighting draw's camera. 0: not a camera these passes know.
static int frame_block(const float *cam, const float *sun, const uint64_t rta[3], uint32_t w, uint32_t h) {
    for (int i = 0; i < (int)(CAM_BYTES / 4); i++)
        if (!isfinite(cam[i])) return 0;
    const float *p = cam + 16, *ip = cam + 64;   // the projection and its inverse
    if (fabsf(p[0]) < 1e-6f || fabsf(p[5]) < 1e-6f || fabsf(p[11]) < 1e-6f || fabsf(p[15]) > 1e-6f) return 0;
    FrameBlock b;
    memset(&b, 0, sizeof b);
    memcpy(b.view, cam, 64), memcpy(b.inv_view, cam + 48, 64);
    double iv[16], vp[16], v[16], m[16];
    for (int i = 0; i < 16; i++) iv[i] = cam[48 + i], vp[i] = cam[32 + i], v[i] = cam[i];
    if (A.hist_ok) {   // a cut starts over
        double dist = 0, turn = 0;
        for (int k = 0; k < 3; k++) {
            double was = 0;   // last frame's camera position
            for (int j = 0; j < 3; j++) was -= A.view_prev[12 + j] * A.view_prev[k * 4 + j];
            dist += (was - iv[12 + k]) * (was - iv[12 + k]);
            turn += A.view_prev[k * 4 + 2] * v[k * 4 + 2];
        }
        if (dist > CUT_DIST * CUT_DIST || turn < CUT_COS) A.hist_ok = 0;
    }
    mul(iv, A.hist_ok ? A.vp_prev : vp, m);
    for (int i = 0; i < 16; i++) b.prev[i] = (float)m[i];
    mul(iv, A.hist_ok ? A.view_prev : v, m);
    for (int i = 0; i < 16; i++) b.prev_view[i] = (float)m[i];
    memcpy(A.vp_prev, vp, sizeof vp), memcpy(A.view_prev, v, sizeof v);
    b.zc[0] = ip[10], b.zc[1] = ip[14], b.zc[2] = ip[11], b.zc[3] = ip[15];
    b.proj[0] = p[11] / p[0], b.proj[1] = -p[8] / p[0], b.proj[2] = p[11] / p[5], b.proj[3] = -p[9] / p[5];
    b.size[0] = (float)w, b.size[1] = (float)h, b.size[2] = (float)((w + 1) / 2), b.size[3] = (float)((h + 1) / 2);
    b.ao[0] = AO_RADIUS, b.ao[1] = AO_POWER, b.ao[2] = 1.0f, b.ao[3] = b.size[3] / AO_REACH;
    b.gi[0] = A.level == 3 ? 1.0f : 0.0f, b.gi[1] = GI_MAX;
    b.gi[2] = A.level >= 2 ? 2.0f : 1.0f, b.gi[3] = A.level >= 2 ? 8.0f : 6.0f;
    b.misc[0] = (float)(A.frame % 1024), b.misc[1] = A.hist_ok ? 1.0f : 0.0f;
    b.misc[2] = nvn_depth_minus_w() ? 1.0f : 0.0f, b.misc[3] = fabsf(p[5] / p[11]);
    b.rt[3] = (float)A.debug;
    if (rta) {
        float len = sqrtf(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
        for (int i = 0; i < 3; i++) b.sun[i] = len > 0 ? sun[i] / len : 0, b.sun_color[i] = sun[4 + i];
        b.sun[3] = SUN_SIZE, b.sun_color[3] = len > 0.5f && len < 2.0f ? 1.0f : 0.0f;
        b.rt[0] = RT_REACH, b.rt[1] = vk_rt_mode() == 2 ? RT_RAYS : 0.0f, b.rt[2] = RT_ALBEDO;
        vk_dlaa_jitter(b.jitter);
        b.rta[0] = rta[0], b.rta[1] = rta[1], b.rta[2] = rta[2];
    }
    uint32_t s = A.ubo_slot++ % UBO_SLOTS;
    memcpy(A.ubo_map + (size_t)s * A.ubo_stride, &b, sizeof b);
    vmaFlushAllocation(vk_ctx()->vma, A.ubo_mem, (VkDeviceSize)s * A.ubo_stride, sizeof b);
    A.block = (VkDescriptorBufferInfo){A.ubo, (VkDeviceSize)s * A.ubo_stride, sizeof b};
    return 1;
}

// ---------------------------------------------------------------- the frame
static int scene_color(VkFormat f) {
    return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT;
}

static int scene_depth(const VkExecTarget *z) {
    return z->image && z->width >= 640 && (z->format == VK_FORMAT_D32_SFLOAT_S8_UINT || z->format == VK_FORMAT_D32_SFLOAT);
}

// After the lighting draw: the bounced light, and the lit picture kept.
static void after(VkExec *ex) {
    const VkPipelineBindPoint C = VK_PIPELINE_BIND_POINT_COMPUTE, G = VK_PIPELINE_BIND_POINT_GRAPHICS;
    A.state = 3;
    vk_ao_swap_img = VK_NULL_HANDLE;
    vk_exec_barrier(ex, VK_BAR_HOST);
    VkCommandBuffer cb = ex->cb;
    const VkExecTarget *t = &A.light;
    VkImageView cv = vk_exec_target_view(t->img, t->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, t->level,
                                         t->base_layer, 1, 0);
    VkPipeline ap = A.level == 3 || A.debug ? apply_pipeline(t->format, A.debug != 0) : VK_NULL_HANDLE;
    // a debug view replaces the picture: the light is kept before it
    if (cv && A.level == 3 && A.debug) {
        bind_comp(ex, P_KEEP);
        push(cb, C, VIEWS(cv), -1, VIEWS(IM(IM_KEEP0 + A.cur)));
        run(ex, P_KEEP, A.hw, A.hh);
    }
    if (cv && ap) {
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = cv,
                                        .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {A.w, A.h}}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        VkViewport v = {0, 0, (float)A.w, (float)A.h, 0, 1};
        VkRect2D s = {{0, 0}, {A.w, A.h}};
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, G, ap);
        vkCmdSetViewport(cb, 0, 1, &v);
        vkCmdSetScissor(cb, 0, 1, &s);
        push(cb, G, VIEWS(depth_view(), IM(IM_Z), IM(IM_BLUR1), A.albedo, A.props, IM(IM_VIS)), -1, NULL, 0);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        full_barrier(cb);
        vk_texture_gpu_written(t->tex);
        if (vk_gpuprof_on()) vk_gpuprof_mark(ex, 6, 8);
    }
    if (cv && A.level == 3 && !A.debug) {
        bind_comp(ex, P_KEEP);
        push(cb, C, VIEWS(cv), -1, VIEWS(IM(IM_KEEP0 + A.cur)));
        run(ex, P_KEEP, A.hw, A.hh);
    }
    A.cur ^= 1, A.hist_ok = 1, A.frame++;
    ex->recorded += 10;
    vk_exec_draw_new_cb();   // the game's pipelines, sets and dynamic state were replaced: the next draw binds them again
    ex->dirty = VK_EXEC_DIRTY_ALL;
}

void vk_ao_pass(VkExec *ex) {
    if (!A.level) return;
    if (A.state == 2) after(ex);
    const VkExecTarget *c = &ex->color[0];
    if (!A.state && ex->pass_ncolor == 1 && c->image && c->format == VK_FORMAT_R8_UNORM && !ex->depth.image && c->width >= 320)
        A.game_ao = c->image;
}

void vk_ao_flush(VkExec *ex) {
    if (A.state == 2) after(ex);
}

int vk_ao_lighting(VkExec *ex, const GfxShader *fs) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (!A.level || A.state || !A.game_ao || !fs || ex->pass_ncolor != 1 || !c->image || !scene_color(c->format) ||
        !scene_depth(z) || c->width != z->width || c->height != z->height || c->samples > 1 || c->is3d || c->level || z->level)
        return 0;
    const GfxShaderRes *r;
    const VkTexImage *ao = NULL, *normal = NULL, *albedo = NULL, *props = NULL;
    const VkFormat fn = VK_FORMAT_A2B10G10R10_UNORM_PACK32, fa = VK_FORMAT_R8G8B8A8_SRGB, fp = VK_FORMAT_R8G8B8A8_UNORM;
    for (int i = 0, n = gfx_shader_resources(fs, GFX_RES_TEX, &r); i < n; i++) {
        uint64_t h = r[i].slot >= 0 && r[i].slot < 128 ? ex->tex[FS][r[i].slot] : 0;
        view_t v;
        int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (!t || t->type != VK_IMAGE_TYPE_2D || t->samples > 1) continue;
        // as the shader reads it: the game takes its targets from a pool, one level's properties are in an sRGB texture
        TexVkFormat tf;
        VkFormat f = hv && v.set_format && !t->format_list && tex_vk_format(v.format, &tf) ? tf.vk : t->format;
        int full = t->width == c->width && t->height == c->height;
        if (t->image == A.game_ao) ao = t;
        else if (full && f == fn) normal = t;
        else if (full && f == fa) albedo = t;
        else if (full && f == fp) props = t;
    }
    const p_bind_buf *b = &ex->ubo[FS][0];   // c3
    if (!ao || !normal || !albedo || !props || b->size < CAM_BYTES || !b->addr) return 0;
    if (!A.tried && !init()) return 0;
    if (!A.ok) return 0;
    float cam[CAM_BYTES / 4];
    if (!vk_usnap_copy(b->addr, CAM_BYTES, cam)) memcpy(cam, (const void *)(uintptr_t)b->addr, CAM_BYTES);
    A.light = *c, A.depth = *z;
    uint32_t w = c->width, h = c->height;
    vk_exec_barrier(ex, VK_BAR_HOST);   // ends the open pass
    float sun[8] = {0};
    const p_bind_buf *b4 = &ex->ubo[FS][1];   // c4: the direction to the sun, its light
    if (b4->addr && b4->size >= sizeof sun && !vk_usnap_copy(b4->addr, sizeof sun, sun))
        memcpy(sun, (const void *)(uintptr_t)b4->addr, sizeof sun);
    uint64_t rta[3];
    int rt = vk_rt_build(ex, &rta[0], &rta[1]);
    if (!ensure_images(ex->cb, w, h) || !frame_block(cam, sun, rt ? rta : NULL, w, h)) {
        A.state = 3;
        if (A.missed++ < 4) rt_log("vk: ambient occlusion: skipped a frame (no images or no perspective camera)");
        vk_exec_pass_begin(ex);
        return 1;
    }
    float l2 = sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2];
    if (rt && l2 > 0.25f && l2 < 4.0f) vk_rt_lit(fs);
    const VkPipelineBindPoint C = VK_PIPELINE_BIND_POINT_COMPUTE;
    VkCommandBuffer cb = ex->cb;
    VkImageView nv = color_view(normal, fn), zv = depth_view();
    A.albedo = color_view(albedo, fa), A.props = color_view(props, fp);
    int cur = A.cur, old = cur ^ 1;
    bind_comp(ex, P_PREP);
    push(cb, C, VIEWS(zv), -1, VIEWS(IM(IM_Z)));
    run(ex, P_PREP, A.hw, A.hh);
    if (!rt || vk_rt_mode() == 1) {
        bind_comp(ex, P_AO);
        push(cb, C, VIEWS(IM(IM_Z), nv, IM(IM_KEEP0 + old)), 2, VIEWS(IM(IM_NEW)));
        run(ex, P_AO, A.hw, A.hh);
    }
    if (rt) {
        bind_comp(ex, P_RT);
        push(cb, C, VIEWS(IM(IM_Z), nv, IM(IM_KEEP0 + old), IM(IM_AUX0 + old)), 2, VIEWS(IM(IM_NEW), IM(IM_SUN)));
        run(ex, P_RT, A.hw, A.hh);
    }
    bind_comp(ex, P_TEMPORAL);
    push(cb, C, VIEWS(IM(IM_Z), IM(IM_NEW), IM(IM_SUN), IM(IM_HIST0 + old), IM(IM_AUX0 + old)), -1,
         VIEWS(IM(IM_HIST0 + cur), IM(IM_AUX0 + cur)));
    run(ex, P_TEMPORAL, A.hw, A.hh);
    for (int i = 0; i < 2; i++) {
        int stride = i + 1;
        bind_comp(ex, P_BLUR);
        vkCmdPushConstants(cb, A.lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof stride, &stride);
        push(cb, C, VIEWS(IM(IM_Z), nv, IM(i ? IM_BLUR0 : IM_HIST0 + cur), IM(i ? IM_SB0 : IM_AUX0 + cur)), -1,
             VIEWS(IM(IM_BLUR0 + i), IM(IM_SB0 + i)));
        run(ex, P_BLUR, A.hw, A.hh);
    }
    bind_comp(ex, P_UP);
    push(cb, C, VIEWS(zv, IM(IM_Z), IM(IM_BLUR1), IM(IM_SB1), nv), -1, VIEWS(IM(IM_VIS)));
    run(ex, P_UP, w, h);
    ex->recorded += 20;
    if (!A.logged) A.logged = 1, rt_log("vk: ambient occlusion on a %ux%u scene, its trace %ux%u", w, h, A.hw, A.hh);
    vk_ao_swap_img = ao->image, vk_ao_swap_view = IM(IM_VIS);
    vk_exec_draw_new_cb();
    ex->dirty = VK_EXEC_DIRTY_ALL;
    vk_exec_pass_begin(ex);
    A.state = 1;
    return 1;
}

void vk_ao_draw(VkExec *ex) {
    (void)ex;
    if (A.state == 1) A.state = 2;
}

void vk_ao_frame(void) {
    read_settings();
    if (A.state != 3) A.hist_ok = 0;   // a frame without the lighting draw: a menu, a movie
    vk_ao_swap_img = VK_NULL_HANDLE;
    A.state = 0, A.game_ao = VK_NULL_HANDLE;
}

void vk_ao_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    VkDevice d = c->device;
    for (int i = 0; i < IM_N; i++) {
        if (A.im[i].view) vkDestroyImageView(d, A.im[i].view, NULL);
        if (A.im[i].img) vmaDestroyImage(c->vma, A.im[i].img, A.im[i].mem);
    }
    for (int i = 0; i < A.napply; i++) vkDestroyPipeline(d, A.apply[i].p, NULL);
    for (int i = 0; i < P_N; i++)
        if (A.comp[i]) vkDestroyPipeline(d, A.comp[i], NULL);
    if (A.ubo) vmaDestroyBuffer(c->vma, A.ubo, A.ubo_mem);
    if (A.lay) vkDestroyPipelineLayout(d, A.lay, NULL);
    if (A.dsl) vkDestroyDescriptorSetLayout(d, A.dsl, NULL);
    if (A.nearest) vkDestroySampler(d, A.nearest, NULL);
    if (A.linear) vkDestroySampler(d, A.linear, NULL);
    memset(&A, 0, sizeof A);
}
