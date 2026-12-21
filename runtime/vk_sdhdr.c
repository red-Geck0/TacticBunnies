// The HDR scene of a Snowdrop frame (TB_HDR=1 with an HDR10 swapchain; the present's side is vk_hdr.c).
//
// The game's tonemap is one full-screen draw: the light target (R11G11B10F) mixed with its bloom, through Hable's curve
// into an 8-bit sRGB target, where everything above white is gone. Every later pass (FXAA, outlines, the upscaler, the
// colour LUT) works on 8 bits. So the picture stays the game's and the light above white travels beside it:
//  1. vk_sdhdr_tonemap: before that draw, hdr_gain.comp evaluates the same curve without its ceiling into an RGBA16F
//     image of the scene's size;
//  2. vk_sdhdr_flush: after the last scene pass drew the window texture and before the HUD, hdr_scene.comp multiplies
//     that picture by the gain into an RGBA32F image of the window texture's size, the scene vk_hdr.c presents.
// The draw is recognised by what it samples and by the curve's constants in its c4, not by a hash.
#include "vk.h"

#include <math.h>
#include <string.h>

#include "hdr_gain_spv.h"
#include "hdr_scene_spv.h"
#include "host.h"
#include "nvn_api.h"
#include "vk_exec.h"

#define FS 1            // the fragment stage in VkExec (NVN order)
#define KNEE 0.5f       // the game's curve up to here, its tangent above

enum { P_GAIN, P_SCENE, P_N };

typedef struct { VkImage img; VmaAllocation mem; VkImageView view; uint32_t w, h; } Img;

static struct {
    int tried, ok, logged;
    VkSampler linear;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout lay;
    VkPipeline pipe[P_N];
    Img gain, scene;
    int have;              // this frame's gain is made
    int pending;           // the window texture was drawn by the last scene pass, its HDR scene not made yet
    VkExecTarget win;
} S;

static int init(void) {
    S.tried = 1;
    VkDevice d = vk_ctx()->device;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkDescriptorSetLayoutBinding b[3];
    for (uint32_t i = 0; i < 3; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = i, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                                              .descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 3, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 96};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &S.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (!vk_pipeline_push_fn() || vkCreateSampler(d, &si, NULL, &S.linear) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(d, &dci, NULL, &S.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(d, &li, NULL, &S.lay) != VK_SUCCESS)
        return rt_log("hdr: no highlights: the scene passes' layouts could not be created"), 0;
    const uint32_t *code[P_N] = {hdr_gain_spv, hdr_scene_spv};
    const size_t size[P_N] = {sizeof hdr_gain_spv, sizeof hdr_scene_spv};
    for (int i = 0; i < P_N; i++) {
        VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size[i],
                                       .pCode = code[i]};
        VkShaderModule m = VK_NULL_HANDLE;
        vkCreateShaderModule(d, &mi, NULL, &m);
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                          .layout = S.lay};
        VkResult r = m ? vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &S.pipe[i]) : VK_ERROR_UNKNOWN;
        if (m) vkDestroyShaderModule(d, m, NULL);
        if (r != VK_SUCCESS) return rt_log("hdr: no highlights: the scene passes could not be created"), 0;
    }
    return S.ok = 1;
}

static void barrier(VkCommandBuffer cb, VkImage fresh) {   // everything before it, and fresh into GENERAL
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = mb.dstAccessMask,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = fresh, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = fresh ? 1 : 0, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
}

static int ensure(VkCommandBuffer cb, Img *m, uint32_t w, uint32_t h, VkFormat fmt) {
    if (m->img && m->w == w && m->h == h) return 1;
    VkCtx *c = vk_ctx();
    if (m->img) vk_hdr_image_gone(m->img), vk_defer_view(m->view), vk_defer_image(m->img, m->mem);
    *m = (Img){0};
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    Img n = {.w = w, .h = h};
    if (vmaCreateImage(c->vma, &ii, &ai, &n.img, &n.mem, NULL) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = n.img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &n.view) != VK_SUCCESS) return vmaDestroyImage(c->vma, n.img, n.mem), 0;
    barrier(cb, n.img);
    *m = n;
    return 1;
}

static void run(VkExec *ex, int pipe, VkImageView a, VkImageView b, const Img *out, const float *pc, uint32_t npc) {
    VkDescriptorImageInfo ii[3] = {{S.linear, a, VK_IMAGE_LAYOUT_GENERAL}, {S.linear, b, VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, out->view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[3];
    for (uint32_t i = 0; i < 3; i++)
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                      .pImageInfo = &ii[i],
                                      .descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.pipe[pipe]);
    rec_push(vk_pipeline_push_fn(), ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.lay, 0, 3, w);
    vkCmdPushConstants(ex->cb, S.lay, VK_SHADER_STAGE_COMPUTE_BIT, 0, npc * 4, pc);
    vkCmdDispatch(ex->cb, (out->w + 7) / 8, (out->h + 7) / 8, 1);
    barrier(ex->cb, VK_NULL_HANDLE);
    ex->recorded += 4;
    vk_exec_draw_new_cb();   // the game's pipelines, sets and dynamic state were replaced: the next draw binds them again
    ex->dirty = VK_EXEC_DIRTY_ALL;
}

// Hable's curve with the game's constants (c4[1].yzw, c4[2]), over its value at the white W.
static double hable(const float *a, const float *b, double x) {
    return (x * (x * a[1] + a[3] * a[2]) + b[0] * b[1]) / (x * (x * a[1] + a[2]) + b[0] * b[2]) - b[1] / b[2];
}

static void ubo_copy(const p_bind_buf *b, uint32_t bytes, void *out) {
    if (!vk_usnap_copy(b->addr, bytes, out)) memcpy(out, (const void *)(uintptr_t)b->addr, bytes);
}

void vk_sdhdr_tonemap(VkExec *ex, const GfxShader *fs) {
    const VkExecTarget *c = &ex->color[0];
    if (S.have || !fs || ex->pass_ncolor != 1 || !c->image || c->format != VK_FORMAT_R8G8B8A8_SRGB || c->width < 640 ||
        !vk_hdr_active())
        return;
    const GfxShaderRes *r;
    const VkTexImage *scene = NULL, *bloom = NULL;
    int n = gfx_shader_resources(fs, GFX_RES_TEX, &r);
    if (n != 2) return;
    for (int i = 0; i < n; i++) {
        uint64_t h = r[i].slot >= 0 && r[i].slot < 128 ? ex->tex[FS][r[i].slot] : 0;
        const VkTexImage *t = h ? vk_texture_by_id(NVN_HANDLE_TEX(h), NULL, NULL) : NULL;
        if (!t || t->type != VK_IMAGE_TYPE_2D || t->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) return;
        if (t->width == c->width && t->height == c->height) scene = t;
        else bloom = t;
    }
    const p_bind_buf *b3 = &ex->ubo[FS][0], *b4 = &ex->ubo[FS][1];
    if (!scene || !bloom || !b3->addr || !b4->addr || b3->size < 68 || b4->size < 48) return;
    float c3[17], c4[12];
    ubo_copy(b3, sizeof c3, c3), ubo_copy(b4, sizeof c4, c4);
    const float *a = c4 + 4, *b = c4 + 8;
    double white = hable(a, b, b[3]), lo = 0, hi = b[3];
    if (!(a[1] > 0) || !(b[2] > 0) || !(b[3] > 0.5f) || !(white > 1e-4) || !isfinite(white) || !(c4[0] > 0)) return;
    if (!S.tried) init();
    if (!S.ok) return;
    for (int i = 0; i < 30; i++) {   // the input whose output is the knee
        double m = 0.5 * (lo + hi);
        if (hable(a, b, m) / white < KNEE) lo = m;
        else hi = m;
    }
    float hue, pc[24];
    memcpy(pc, c3, 32), memcpy(pc + 8, c4, 48);
    pc[20] = c3[16], pc[21] = vk_hdr_ratio(&hue), pc[22] = (float)lo;
    pc[23] = (float)((hable(a, b, lo * 1.01) - hable(a, b, lo * 0.99)) / (0.02 * lo) / white);
    if (!S.logged) {
        S.logged = 1;
        rt_log("hdr: the game's tonemap: exposure %.3g, A %.3g B %.3g C %.3g D %.3g E %.3g F %.3g W %.3g, contrast %.3g %.3g %.3g; "
               "its picture keeps its highlights from input %.3g, slope %.3g, up to %.3g times white",
               c4[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], c4[2], c4[3], a[0], pc[22], pc[23], pc[21]);
    }
    vk_exec_barrier(ex, VK_BAR_HOST);   // ends the open pass
    if (ensure(ex->cb, &S.gain, c->width, c->height, VK_FORMAT_R16G16B16A16_SFLOAT)) {
        VkImageView v[2];
        const VkTexImage *t[2] = {scene, bloom};
        for (int i = 0; i < 2; i++)
            v[i] = vk_exec_target_view(t[i], t[i]->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
        run(ex, P_GAIN, v[0], v[1], &S.gain, pc, 24);
        S.have = 1;
    }
    vk_exec_pass_begin(ex);
}

int vk_sdhdr_size(uint32_t w, uint32_t h) { return S.have && S.gain.w == w && S.gain.h == h; }

void vk_sdhdr_window(const VkExecTarget *t) {
    if (S.have) S.win = *t, S.pending = 1;
}

void vk_sdhdr_flush(VkExec *ex) {
    if (!S.pending) return;
    S.pending = S.have = 0;
    const VkExecTarget *t = &S.win;
    vk_exec_barrier(ex, VK_BAR_HOST);
    if (!ensure(ex->cb, &S.scene, t->width, t->height, VK_FORMAT_R32G32B32A32_SFLOAT)) return;
    float pc[4] = {0};
    vk_hdr_ratio(&pc[0]);
    run(ex, P_SCENE, vk_exec_target_view(t->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                                         t->level, t->base_layer, 1, 0), S.gain.view, &S.scene, pc, 4);
    vk_hdr_scene(t->image, S.scene.img, VK_FORMAT_R32G32B32A32_SFLOAT, t->width, t->height);
}

void vk_sdhdr_frame(void) { S.have = S.pending = 0; }

void vk_sdhdr_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    Img *m[2] = {&S.gain, &S.scene};
    for (int i = 0; i < 2; i++)
        if (m[i]->img) vkDestroyImageView(c->device, m[i]->view, NULL), vmaDestroyImage(c->vma, m[i]->img, m[i]->mem);
    for (int i = 0; i < P_N; i++)
        if (S.pipe[i]) vkDestroyPipeline(c->device, S.pipe[i], NULL);
    if (S.lay) vkDestroyPipelineLayout(c->device, S.lay, NULL);
    if (S.dsl) vkDestroyDescriptorSetLayout(c->device, S.dsl, NULL);
    if (S.linear) vkDestroySampler(c->device, S.linear, NULL);
    memset(&S, 0, sizeof S);
}
