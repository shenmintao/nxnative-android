// ---------------- copies and clears ----------------
static VkImageSubresourceLayers sub_of(vkimg_t *im, const view_t *v, int has_v, int z) {
    uint32_t lv = has_v && v->set_levels ? v->base_level : 0, ly = has_v && v->set_layers ? v->min_layer : 0;
    int layered = im->layers > 1;
    return (VkImageSubresourceLayers){im->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT), lv, ly + (layered ? (uint32_t)z : 0), 1};
}
static int copy_span_bytes(uint64_t row_bytes, uint64_t pitch, uint64_t slice, uint64_t rows, uint64_t slices, uint64_t *span) {
    if (!row_bytes || !pitch || !rows || !slices || pitch < row_bytes || rows - 1 > (UINT64_MAX - row_bytes) / pitch) return 0;
    uint64_t image = (rows - 1) * pitch + row_bytes, prior = slices - 1;
    if (prior && (!slice || slice < image || prior > (UINT64_MAX - image) / slice)) return 0;
    *span = prior * slice + image; return 1;
}
static int copy_buffer_span(const VkBufferImageCopy *r, const vkfmt_t *f, uint32_t slices, uint64_t *span) {
    uint64_t bw = f->bw ? f->bw : 1, bh = f->bh ? f->bh : 1, bpb = f->bpb;
    uint64_t w = r->imageExtent.width, h = r->imageExtent.height;
    uint64_t cols = (w + bw - 1) / bw, rows = (h + bh - 1) / bh;
    uint64_t row_blocks = (r->bufferRowLength ? r->bufferRowLength : w) + bw - 1;
    uint64_t image_rows = (r->bufferImageHeight ? r->bufferImageHeight : h) + bh - 1;
    row_blocks /= bw; image_rows /= bh;
    if (!bpb || !cols || !rows || row_blocks < cols || image_rows < rows || cols > UINT64_MAX / bpb || row_blocks > UINT64_MAX / bpb) return 0;
    uint64_t tight = cols * bpb, pitch = row_blocks * bpb;
    if (image_rows > UINT64_MAX / pitch) return 0;
    return copy_span_bytes(tight, pitch, pitch * image_rows, rows, slices, span);
}
static void copy_b2t(const p_copy_b2t *c, int to_texture) {
    vk_end_pass_land();
    vkimg_t *im = vk_tex_lossless(c->tex); const vkfmt_t *f = vk_fmt(c->tex->d.format);
    if (!im || !f) return;
    if (c->r.width <= 0 || c->r.height < 0 || c->r.depth < 0) { VKRED_ONCE(72, "buffer ↔ texture copy with an invalid extent: skipped"); return; }
    unsigned bw = f->bw ? f->bw : 1, bh = f->bh ? f->bh : 1;
    uint32_t w = (uint32_t)c->r.width, h = (uint32_t)(c->r.height ? c->r.height : 1), depth = (uint32_t)(c->r.depth ? c->r.depth : 1);
    uint64_t rowlen64 = 0, imgh64 = 0;
    if (S.row_stride > 0 && f->bpb) { uint64_t blocks = (uint64_t)S.row_stride / f->bpb; if (blocks > UINT64_MAX / bw) { VKRED_ONCE(73, "buffer ↔ texture copy stride exceeds Vulkan's range: skipped"); return; } rowlen64 = blocks * bw; }
    if (S.image_stride > 0 && S.row_stride > 0) { uint64_t images = (uint64_t)S.image_stride / (uint64_t)S.row_stride; if (images > UINT64_MAX / bh) { VKRED_ONCE(73, "buffer ↔ texture copy stride exceeds Vulkan's range: skipped"); return; } imgh64 = images * bh; }
    if (rowlen64 > UINT32_MAX || imgh64 > UINT32_MAX) { VKRED_ONCE(73, "buffer ↔ texture copy stride exceeds Vulkan's range: skipped"); return; }
    uint32_t rowlen = (uint32_t)rowlen64, imgh = (uint32_t)imgh64;
    int layered = im->layers > 1;
    VkBufferImageCopy r = {0, rowlen, imgh, sub_of(im, &c->view, c->has_view, c->r.zoffset), {c->r.xoffset, c->r.yoffset, layered ? 0 : c->r.zoffset},
                           {w, h, layered ? 1 : depth}};
    if (layered) r.imageSubresource.layerCount = depth;
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, im); vk_img_barrier_all(cb);
    uint64_t span;
    if (!copy_buffer_span(&r, f, depth, &span) || span > UINT64_MAX - c->src) { VKRED_ONCE(74, "buffer ↔ texture copy extent overflows: skipped"); return; }
    int decode = f->dec && to_texture;
    if (f->dec && !to_texture) { VKRED_ONCE(71, "copy of a BC texture decoded on the CPU into a buffer: skipped"); return; }
    VkBuffer b = VK_NULL_HANDLE; VkDeviceSize o = 0;
    if (decode) {   // BC formats the device lacks: stage through sparse-aware CPU reads before decoding
        uint64_t cols = ((uint64_t)w + bw - 1) / bw, rows = ((uint64_t)h + bh - 1) / bh;
        if (!f->bpb || cols > UINT64_MAX / f->bpb) { VKRED_ONCE(74, "BC buffer ↔ texture copy extent overflows: skipped"); return; }
        uint64_t tight = cols * f->bpb, pitch = S.row_stride > 0 ? (uint64_t)S.row_stride : tight, slice;
        if (S.image_stride > 0) slice = (uint64_t)S.image_stride;
        else { if (rows > UINT64_MAX / pitch) { VKRED_ONCE(74, "BC buffer ↔ texture copy extent overflows: skipped"); return; } slice = pitch * rows; }
        if (!copy_span_bytes(tight, pitch, slice, rows, depth, &span) || span > UINT64_MAX - c->src) { VKRED_ONCE(74, "BC buffer ↔ texture copy extent overflows: skipped"); return; }
    }
    // The lookup extent: a sparse source must map contiguously, so it is checked (and translated) over its whole span; a regular pool keeps main's
    // 1-byte lookup, so a copy whose span runs past the pool is logged by the block below and still made, as main decides
    uint64_t lookup = nvn_sparse_address_pool(c->src, 1) ? span : 1;
    if (!vk_buf_at(c->src, lookup, &b, &o)) { VKRED_ONCE(70, "buffer of a buffer ↔ texture copy outside the memory pools"); return; }
    {   // a transfer past the image's level or past the buffer is not covered by any robustness feature: Adreno loses the device (checked before the copy and logged; the copy is still made)
        uint32_t lv = r.imageSubresource.mipLevel, lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1, ld = im->d > 1 ? (im->d >> lv ? im->d >> lv : 1) : 1;
        lw = (lw + bw - 1) / bw * bw; lh = (lh + bh - 1) / bh * bh;
        int bad_img = lv >= im->levels || r.imageOffset.x < 0 || r.imageOffset.y < 0 || r.imageOffset.z < 0 || (uint32_t)r.imageOffset.x + r.imageExtent.width > lw ||
                      (uint32_t)r.imageOffset.y + r.imageExtent.height > lh || (uint32_t)r.imageOffset.z + r.imageExtent.depth > ld ||
                      r.imageSubresource.baseArrayLayer + r.imageSubresource.layerCount > (im->layers ? im->layers : 1);
        uint64_t need = 0; int bad_buf = 0;
        if (!f->dec && f->bpb) {
            uint64_t bx = (r.imageExtent.width + bw - 1) / bw, by = (r.imageExtent.height + bh - 1) / bh, row = (uint64_t)((rowlen ? rowlen : r.imageExtent.width) + bw - 1) / bw * f->bpb;
            uint64_t slice = (uint64_t)(((imgh ? imgh : r.imageExtent.height) + bh - 1) / bh) * row, nz = layered ? r.imageSubresource.layerCount : r.imageExtent.depth;
            need = (nz ? nz - 1 : 0) * slice + (by ? by - 1 : 0) * row + bx * f->bpb;
            VkBuffer b2; VkDeviceSize o2; bad_buf = need && !vk_buf_at(c->src, need, &b2, &o2);
        }
        if (bad_img || bad_buf) {
            static unsigned nbad; if (nbad++ < 16) VKLOG("[RED] buffer %s texture copy runs %s (logged, still made: no game seen doing it yet); region %d,%d,%d %ux%ux%u level %u layers %u+%u, image %ux%ux%u layers %u levels %u (nvn format %#x), buffer %#llx +%llu bytes",
                to_texture ? "→" : "←", bad_img ? "past the image" : "past the memory pool", r.imageOffset.x, r.imageOffset.y, r.imageOffset.z, r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth, lv,
                r.imageSubresource.baseArrayLayer, r.imageSubresource.layerCount, im->w, im->h, im->d, im->layers, im->levels, (unsigned)c->tex->d.format, (unsigned long long)c->src, (unsigned long long)need);
        }
    }
    if (decode) {
        uint64_t pixels = (uint64_t)w * h;
        uint64_t out64 = pixels * f->dbpp;
        if (!f->dbpp || out64 > SIZE_MAX || depth > SIZE_MAX / out64 || span > SIZE_MAX) { VKRED_ONCE(74, "BC buffer ↔ texture copy is too large to decode: skipped"); return; }
        size_t out = (size_t)out64, pitch = S.row_stride > 0 ? (size_t)S.row_stride : (size_t)(((uint64_t)w + bw - 1) / bw) * f->bpb;
        size_t slice = S.image_stride > 0 ? (size_t)S.image_stride : pitch * (((size_t)h + bh - 1) / bh);
        uint8_t *raw = malloc((size_t)span); if (!raw) { VKRED_ONCE(75, "BC buffer ↔ texture copy could not allocate a CPU snapshot: skipped"); return; }
        vk_ubd_read(c->src, span, raw);
        VkBuffer sb; VkDeviceSize so; uint8_t *p = vk_scratch(out * depth, 16, &sb, &so);
        for (uint32_t z = 0; z < depth; z++) vk_bc_decode(f, raw + (size_t)z * slice, pitch, w, h, 1, p + (size_t)z * out);
        free(raw); b = sb; r.bufferOffset = so; r.bufferRowLength = 0; r.bufferImageHeight = 0;
    } else r.bufferOffset = o;
    if (g_watch_off >= 0) { char w[96]; snprintf(w, sizeof w, "buffer copy %s (buffer %#llx, %dx%d)", to_texture ? "destination" : "source", (unsigned long long)c->src, c->r.width, c->r.height); vk_watch(im, w); }
    if (to_texture) { vkCmdCopyBufferToImage(cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r); im->gpu_w = 1; }
    else { vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r);
        void vk_gpu_wrote(uint64_t a, uint64_t n); vk_gpu_wrote(c->src, span); vk_readback_unknown(); }
    vk_img_barrier_all(cb);
}
// Scaled copies of depth and stencil: Adreno blits no depth-stencil format (Pokémon Legends: Arceus copies its 1920x1080 D24S8 depth to a 480x270 one, which stayed unwritten), so each
// aspect goes image → buffer, through dm/android/shaders/depthscale.comp (the nearest texel), buffer → image. Two device buffers kept from copy to copy, grown when a region needs more
#include "depthscale_comp.spv.h"
static struct { VkPipeline p; VkPipelineLayout pl; VkDescriptorSetLayout dl; VkDescriptorPool dp; VkBuffer b[2]; VkDeviceMemory m[2]; VkDeviceSize n[2]; VkDescriptorSet set; int bad; } g_dsc;
static int dsc_init(void) {
    if (g_dsc.p || g_dsc.bad) return !g_dsc.bad;
    VkDescriptorSetLayoutBinding lb[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, lb};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 20};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 64, 1, &ps};
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof depthscale_comp_spv, depthscale_comp_spv}; VkShaderModule sm = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dsc.dl) || vkCreateDescriptorPool(V.dev, &pi, NULL, &g_dsc.dp) || vkCreateShaderModule(V.dev, &mi, NULL, &sm)) { g_dsc.bad = 1; return 0; }
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_dsc.dl, 1, &pr};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL}};
    if (vkCreatePipelineLayout(V.dev, &pli, NULL, &g_dsc.pl) || (ci.layout = g_dsc.pl, vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_dsc.p))) g_dsc.bad = 1;
    vkDestroyShaderModule(V.dev, sm, NULL);
    if (g_dsc.bad) VKLOG("[RED] the scaled depth copy's compute pipeline could not be made");
    return !g_dsc.bad;
}
static int dsc_buf(int i, VkDeviceSize n) {   // buffer i holds at least n bytes
    if (g_dsc.n[i] >= n) return 1;
    if (g_dsc.b[i]) vk_defer_free_buffer(g_dsc.b[i], g_dsc.m[i]);
    g_dsc.b[i] = VK_NULL_HANDLE; g_dsc.n[i] = 0; g_dsc.set = VK_NULL_HANDLE; n = n < (1u << 20) ? 1u << 20 : n + n / 2;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &g_dsc.b[i])) return 0;
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, g_dsc.b[i], &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &g_dsc.m[i])) { vkDestroyBuffer(V.dev, g_dsc.b[i], NULL); g_dsc.b[i] = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(V.dev, g_dsc.b[i], g_dsc.m[i], 0); g_dsc.n[i] = n;
    return 1;
}
static int depth_scale(VkCommandBuffer cb, vkimg_t *s, vkimg_t *d, VkImageSubresourceLayers ss, VkImageSubresourceLayers ds, const p_copy_t2t *k) {   // 1: copied
    if (s->fmt != d->fmt || !(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) || s->aspect != d->aspect || !dsc_init()) return 0;
    uint32_t sw = (uint32_t)k->sr.width, sh = (uint32_t)k->sr.height, dw = (uint32_t)k->dr.width, dh = (uint32_t)k->dr.height;
    for (int a = 0; a < 2; a++) {
        VkImageAspectFlags as = a ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT; if (!(s->aspect & as)) continue;
        uint32_t bytes = a ? 1 : s->fmt == VK_FORMAT_D16_UNORM ? 0 : 4; if (!bytes) return 0;   // (16-bit depth: two texels a word, not handled)
        if (!dsc_buf(0, ((VkDeviceSize)sw * sh * bytes + 3) & ~3ull) || !dsc_buf(1, ((VkDeviceSize)dw * dh * bytes + 3) & ~3ull)) return 0;
        if (!g_dsc.set) {
            VkDescriptorSetAllocateInfo sa = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_dsc.dp, 1, &g_dsc.dl};
            if (vkAllocateDescriptorSets(V.dev, &sa, &g_dsc.set)) { g_dsc.set = VK_NULL_HANDLE; VKRED_ONCE(76, "scaled depth copy: no descriptor set left"); return 0; }
            VkDescriptorBufferInfo bi[2] = {{g_dsc.b[0], 0, VK_WHOLE_SIZE}, {g_dsc.b[1], 0, VK_WHOLE_SIZE}};
            VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_dsc.set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_dsc.set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
            vkUpdateDescriptorSets(V.dev, 2, w, 0, NULL);
        }
        VkImageSubresourceLayers sl = ss, dl = ds; sl.aspectMask = as; dl.aspectMask = as;
        VkBufferImageCopy r = {0, 0, 0, sl, {k->sr.xoffset, k->sr.yoffset, 0}, {sw, sh, 1}};
        vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, g_dsc.b[0], 1, &r); vk_img_barrier_all(cb);
        uint32_t pc[5] = {sw, sh, dw, dh, bytes}, n = bytes == 4 ? dw * dh : (dw * dh + 3) / 4, groups = (n + 63) / 64, gx = groups < 65535 ? groups : 65535, gy = (groups + gx - 1) / gx;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dsc.p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dsc.pl, 0, 1, &g_dsc.set, 0, NULL);
        vkCmdPushConstants(cb, g_dsc.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cb, gx, gy, 1); vk_img_barrier_all(cb);
        VkBufferImageCopy w = {0, 0, 0, dl, {k->dr.xoffset, k->dr.yoffset, 0}, {dw, dh, 1}};
        vkCmdCopyBufferToImage(cb, g_dsc.b[1], d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &w); vk_img_barrier_all(cb);
    }
    S.bound_pipe = VK_NULL_HANDLE;   // the compute pipeline took the bind point the replay's dispatches use
    return 1;
}
// A texture blit between formats that needs a transfer image (an sRGB texture over a UNORM image, a format change on either side) is drawn instead: one triangle into a
// view of the destination in its texture's format, sampling the source level in its texture's format (dm/android/shaders/blitdraw.frag; the vertex shader is the masked
// clear's). An sRGB view encodes as the transfer through an sRGB image did, and a filtered sample is what vkCmdBlitImage reads. Link's Awakening blits its 1920x1080
// B10G11R11 scene into an sRGB texture over a UNORM image every frame: through transfer images that was three full-screen transfers and a driver allocation under each
// vkCmdCopyImage (kgsl_sharedmem_alloc, a third of the replay thread on the Y700 with the transfer images kept). DM_VK_BLIT_DRAW=0 (live): transfer images, as before
#include "blitdraw_frag.spv.h"
static struct { VkPipelineLayout pl; VkDescriptorSetLayout dsl; VkSampler samp[2]; VkShaderModule vs, fs; int bad; VkFormat f[8]; VkPipeline p[8]; int n; } g_bd;
static VkPipeline bd_pipeline(VkFormat fmt) {
    for (int i = 0; i < g_bd.n; i++) if (g_bd.f[i] == fmt) return g_bd.p[i];
    if (g_bd.bad || g_bd.n == 8 || !V.has_dynrender) return VK_NULL_HANDLE;
    if (!g_bd.pl) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
        VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkShaderModuleCreateInfo vi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof maskclear_vert_spv, maskclear_vert_spv}, fi = vi;
        fi.codeSize = sizeof blitdraw_frag_spv; fi.pCode = blitdraw_frag_spv;
        VkResult r = vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_bd.dsl);
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_bd.dsl, 1, &pr};
        if (!r) { void vk_dsl_register(VkDescriptorSetLayout l, const VkDescriptorSetLayoutBinding *b, uint32_t n); vk_dsl_register(g_bd.dsl, &b, 1); r = vkCreatePipelineLayout(V.dev, &pli, NULL, &g_bd.pl); }
        for (int k = 0; k < 2 && !r; k++) { VkFilter f = k ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, f, f, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
            r = vkCreateSampler(V.dev, &si, NULL, &g_bd.samp[k]); }
        if (!r) r = vkCreateShaderModule(V.dev, &vi, NULL, &g_bd.vs);
        if (!r) r = vkCreateShaderModule(V.dev, &fi, NULL, &g_bd.fs);
        if (r) { g_bd.bad = 1; VKRED_ONCE(117, "blit draw: layout, sampler or shader (%d): blits go through transfer images", r); return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo ss[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_bd.vs, "main", NULL},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_bd.fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0, 0, 0, 0, 0, 0, 0, 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0, 0, 0, 0}};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &fmt};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci, 0, 2, ss, &vin, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, g_bd.pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &ci, NULL, &p)) { VKRED_ONCE(118, "blit draw: no pipeline for format %d: those blits go through transfer images", fmt); p = VK_NULL_HANDLE; }
    vk_pipeline_cache_changed();
    g_bd.f[g_bd.n] = fmt; g_bd.p[g_bd.n++] = p; return p;
}
static int blit_draw(VkCommandBuffer cb, vkimg_t *s, vkimg_t *d, const vkfmt_t *sf, const vkfmt_t *df, VkImageSubresourceLayers ss, VkImageSubresourceLayers ds, const p_copy_t2t *c, int mir) {   // 1: drawn. mir: NVNcopyFlags' MIRROR_X 4 / MIRROR_Y 8 (CF_MIRROR_*, below)
    { static unsigned chk; static int on = 1; if (!(chk++ & 63)) { const char *e = getenv("DM_VK_BLIT_DRAW"); on = !(e && !atoi(e)); } if (!on) return 0; }
    if (s == d || s->samples > 1 || d->samples > 1 || s->d > 1 || d->d > 1 || s->aspect != VK_IMAGE_ASPECT_COLOR_BIT || d->aspect != VK_IMAGE_ASPECT_COLOR_BIT || sf->is_int || df->is_int || sf->compressed || df->compressed || sf->dec || df->dec) return 0;
    VkFormatProperties sp, dp; vkGetPhysicalDeviceFormatProperties(V.pd, sf->vk, &sp); vkGetPhysicalDeviceFormatProperties(V.pd, df->vk, &dp);
    if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return 0;
    int lin = (c->flags & 1) && (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    VkImageView sv = vk_img_view(s, sf->vk, ss.mipLevel, ss.baseArrayLayer, 0), dv = vk_img_view(d, df->vk, ds.mipLevel, ds.baseArrayLayer, 1);
    if (!sv || !dv) return 0;
    VkPipeline p = bd_pipeline(df->vk); if (!p) return 0;
    uint32_t sw = s->w >> ss.mipLevel ? s->w >> ss.mipLevel : 1, sh = s->h >> ss.mipLevel ? s->h >> ss.mipLevel : 1, dw = d->w >> ds.mipLevel ? d->w >> ds.mipLevel : 1, dh = d->h >> ds.mipLevel ? d->h >> ds.mipLevel : 1;
    float srw = (float)c->sr.width, srh = (float)(c->sr.height ? c->sr.height : 1), drw = (float)c->dr.width, drh = (float)(c->dr.height ? c->dr.height : 1);
    float kx = srw / drw, ky = srh / drh, dx0 = (float)c->dr.xoffset, dy0 = (float)c->dr.yoffset;
    // source texel = sx0 + (x - dx0)·k, or mirrored sx0 + (dx0 + dw - x)·k, over the source level's size
    float m[4] = {(mir & 4 ? -kx : kx) / (float)sw, (mir & 8 ? -ky : ky) / (float)sh,
                  ((float)c->sr.xoffset + (mir & 4 ? (dx0 + drw) * kx : -dx0 * kx)) / (float)sw, ((float)c->sr.yoffset + (mir & 8 ? (dy0 + drh) * ky : -dy0 * ky)) / (float)sh};
    VkDescriptorSet set = vk_alloc_set(g_bd.dsl);
    VkDescriptorImageInfo ii = {g_bd.samp[lin], sv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii};
    vkUpdateDescriptorSets(V.dev, 1, &wr, 0, NULL);
    VkRect2D area = {{c->dr.xoffset, c->dr.yoffset}, {(uint32_t)c->dr.width, (uint32_t)(c->dr.height ? c->dr.height : 1)}};
    int whole = !c->dr.xoffset && !c->dr.yoffset && area.extent.width == dw && area.extent.height == dh;
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, dv, VK_IMAGE_LAYOUT_GENERAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
                                    whole ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, area, 1, 0, 1, &ca, NULL, NULL};
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); S.bound_pipe = VK_NULL_HANDLE;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_bd.pl, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)dw, (float)dh, 0, 1}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &area);
    vkCmdPushConstants(cb, g_bd.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof m, m);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    g_bc_stale = 1;   // the next draw sets its viewport, scissor and bindings again (bc_fresh)
    static uint64_t nd; if (!nd++) VKLOG("texture blits between formats are drawn (the first: %dx%d format %d -> %dx%d format %d, filter %s; DM_VK_BLIT_DRAW=0: transfer images)", c->sr.width, c->sr.height, sf->vk, c->dr.width, c->dr.height, df->vk, lin ? "linear" : "nearest");
    return 1;
}
enum { CF_MIRROR_X = 4, CF_MIRROR_Y = 8 };   // NVNcopyFlags (copy_t2t)
// Transfer commands interpret image formats, not views. Family images are UNORM,
// so an sRGB resolve/blit needs a temporary image in the texture's logical format.
// Copying bytes into/out of it preserves encoding.
// The temporary images are kept for the next copy of the same format and size (XFER_KEEP of them, the least recently used one retired with the submission
// open when it is replaced): Link's Awakening blits sRGB textures every frame, and an image made and retired per copy took 42% of the replay thread in
// Qualcomm's driver on the Y700 (kgsl_sharedmem_alloc ioctls under vkCmdCopyImage at the new image's first use, 11% more in vkAllocateMemory: simpleperf;
// replay 4.2 ms of 330 draws a frame in Mabe Village, docked). A kept image's contents are never read before a copy writes them (UNDEFINED → GENERAL
// below), and every use is between full barriers (copy_t2t), so one image serves any number of copies in and across submissions.
// DM_VK_XFER_KEEP=0 (start-up): made and retired per copy, as before
enum { XFER_KEEP = 16 };
typedef struct { VkImage im; VkDeviceMemory mem; void *sub; VkFormat fmt; uint32_t w, h; uint64_t used; } xfer_img_t;
static xfer_img_t g_xfer[XFER_KEEP]; static uint64_t g_xfer_tick, g_xfer_made, g_xfer_reused;
static VkImage transfer_image(VkCommandBuffer cb, VkFormat fmt, uint32_t w, uint32_t h) {
    static int keep = -1; if (keep < 0) { const char *e = getenv("DM_VK_XFER_KEEP"); keep = !(e && !atoi(e)); }
    VkImage im = VK_NULL_HANDLE; int slot = -1;
    if (keep) for (int i = 0; i < XFER_KEEP; i++) if (g_xfer[i].im && g_xfer[i].fmt == fmt && g_xfer[i].w == w && g_xfer[i].h == h) { slot = i; im = g_xfer[i].im; g_xfer_reused++; break; }
    if (!im) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        VkResult r = vkCreateImage(V.dev, &ci, NULL, &im);
        if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
        if (r) { VKRED_ONCE(108, "transfer image creation failed (%d): %ux%u format %d, copy skipped", r, w, h, fmt); return VK_NULL_HANDLE; }
        VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, im, &rq);
        VkDeviceSize off; void *sub;
        VkDeviceMemory mem = vk_image_memory(&rq, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT), &off, &sub);
        if (!mem) { VKRED_ONCE(109, "transfer image allocation failed (%llu bytes): copy skipped", (unsigned long long)rq.size); vkDestroyImage(V.dev, im, NULL); return VK_NULL_HANDLE; }
        r = vkBindImageMemory(V.dev, im, mem, off);
        if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
        if (r || !keep) { if (sub) vk_defer_free_image_sub(im, sub); else vk_defer_free_image(im, mem); }
        if (r) { VKRED_ONCE(110, "transfer image memory binding failed (%d): copy skipped", r); return VK_NULL_HANDLE; }
        if (keep) {   // the least recently used slot is replaced; its image goes once the GPU is past the submission open now
            slot = 0; for (int i = 1; i < XFER_KEEP; i++) if (!g_xfer[i].im || (g_xfer[slot].im && g_xfer[i].used < g_xfer[slot].used)) slot = i;
            xfer_img_t *o = &g_xfer[slot]; if (o->im) { if (o->sub) vk_defer_free_image_sub(o->im, o->sub); else vk_defer_free_image(o->im, o->mem); }
            *o = (xfer_img_t){im, mem, sub, fmt, w, h, 0};
        }
        if (++g_xfer_made <= 4 || !(g_xfer_made & (g_xfer_made - 1)))
            VKLOG("transfer images: %llu made (the last %ux%u format %d), %llu copies took a kept one%s", (unsigned long long)g_xfer_made, w, h, fmt, (unsigned long long)g_xfer_reused, keep ? "" : " (DM_VK_XFER_KEEP=0: none kept)");
    }
    if (slot >= 0) g_xfer[slot].used = ++g_xfer_tick;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);   // (after a kept image's last copy)
    return im;
}
// A texture copy into a LINEAR texture in CPU-visible memory: on the Switch the copy writes the texture's storage, which the CPU then reads. Here it writes the Vulkan
// image only, so the copied region is also copied back to the storage at the texture's stride, marked as written by the GPU (the pools' copy-back carries it to the CPU).
// Pokémon Violet captures its scene for the enrollment paper's portrait this way (1920x1080 RGBA8_SRGB into a 1920x1080 RGBA8 LINEAR texture in a CPU_UNCACHED pool,
// stride 7680, a 1440x864 region) and encodes the picture to BC1 on the CPU from that storage; without the copy-back it read zeros and the portrait was black.
// bpb is the image's own texel size only for an uncompressed format the device has (f->dec == 0: a CPU-decoded BC format's image texel is dbpp bytes).
// DM_VK_LIN_COPY_BACK=1 (start-up, a profile env row): on. Off by default
static void t2t_lin_back(VkCommandBuffer cb, vkimg_t *d, const tex_t *t, const vkfmt_t *f, const p_copy_t2t *c) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_LIN_COPY_BACK"); on = e && atoi(e) != 0; }
    if (!on || !t->mem || !t->pool || !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return;
    if (f->dec || !f->bpb || f->bw > 1 || f->bh > 1 || d->levels != 1 || d->layers != 1 || d->d != 1 || d->aspect != VK_IMAGE_ASPECT_COLOR_BIT || d->samples > 1) return;
    if (c->dr.xoffset < 0 || c->dr.yoffset < 0 || c->dr.width <= 0 || c->dr.height <= 0) return;
    size_t stride = t->d.stride ? t->d.stride : (size_t)d->w * f->bpb;
    if (stride % f->bpb || stride < (size_t)d->w * f->bpb) return;
    uint64_t start = (uint64_t)(uintptr_t)t->mem + (uint64_t)c->dr.yoffset * stride + (uint64_t)c->dr.xoffset * f->bpb;
    size_t len = stride * (size_t)(c->dr.height - 1) + (size_t)c->dr.width * f->bpb; VkBuffer b; VkDeviceSize o;
    if (!vk_buf_at(start, len, &b, &o) || o % f->bpb) return;
    vk_img_barrier_all(cb);
    VkBufferImageCopy r = {o, (uint32_t)(stride / f->bpb), 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->dr.width, (uint32_t)c->dr.height, 1}};
    vkCmdCopyImageToBuffer(cb, d->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r);
    void vk_gpu_wrote(uint64_t a, uint64_t n); vk_gpu_wrote(start, len); vk_readback_unknown();
    static int n; if (n++ < 4) VKLOG("texture copy into a linear %ux%u texture (nvn format %#x, stride %zu): region %dx%d copied back to its storage %p (DM_VK_LIN_COPY_BACK)", d->w, d->h, t->d.format, stride, c->dr.width, c->dr.height, (void *)t->mem);
}
static void copy_t2t(const p_copy_t2t *c) {
    vkimg_t *s, *d;
    if (g_defer_clear && S.pass_open == 2 && P_cleared) {
        s = vk_tex_lossless(c->src); d = vk_tex_lossless(c->dst);
        int keep_pass = 0;
        if (s && d) {
            int s_att = -1, d_att = -1;
            for (int i = 0; i < 9; i++) {
                if (P_att[i].im == s) s_att = i;
                if (P_att[i].im == d) d_att = i;
            }
            if (s_att < 0 && d_att < 0) {
                // Neither source nor destination is in the deferred clear pass; run copy outside it without committing.
                keep_pass = 1;
            } else if (s_att == 8 && d_att < 0 && P_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
                (!(d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) || (P_sa.imageView && P_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)) &&
                !(c->flags & (CF_MIRROR_X | CF_MIRROR_Y)) && s->aspect == d->aspect &&
                (d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                S.pass_w == s->w && S.pass_h == s->h &&
                s->levels == 1 && d->levels == 1 && s->layers == 1 && d->layers == 1 &&
                s->d <= 1 && d->d <= 1 && c->sr.depth <= 1 && c->dr.depth <= 1 &&
                c->sr.xoffset == 0 && c->sr.yoffset == 0 && c->sr.width == (int32_t)s->w && c->sr.height == (int32_t)s->h &&
                c->dr.xoffset == 0 && c->dr.yoffset == 0 && c->dr.width == (int32_t)d->w && c->dr.height == (int32_t)d->h) {
                VkImageSubresourceLayers ss = sub_of(s, &c->sv, c->has_sv, c->sr.zoffset), ds = sub_of(d, &c->dv, c->has_dv, c->dr.zoffset);
                if (ss.mipLevel == 0 && ss.baseArrayLayer == 0 && ds.mipLevel == 0 && ds.baseArrayLayer == 0) {
                    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, d); vk_img_barrier_all(cb); d->gpu_w = 1;
                    VkImageSubresourceRange rg = {d->aspect, 0, 1, 0, 1};
                    VkClearDepthStencilValue v = P_da.clearValue.depthStencil;
                    if (d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) v.stencil = P_sa.clearValue.depthStencil.stencil;
                    vkCmdClearDepthStencilImage(cb, d->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg);
                    vk_img_barrier_all(cb);
                    return;
                }
            }
        }
        if (!keep_pass) vk_end_pass();
    } else {
        vk_end_pass();
        s = vk_tex_lossless(c->src); d = vk_tex_lossless(c->dst);
    }
    if (!s || !d) return;
    const vkfmt_t *sf = vk_fmt(c->src->d.format), *df = vk_fmt(c->dst->d.format);
    if (!sf || !df) return;
    vk_watch(s, "copy source"); vk_watch(d, "copy destination");
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, s); vk_tex_prepare(cb, d); vk_img_barrier_all(cb);
    VkImageSubresourceLayers ss = sub_of(s, &c->sv, c->has_sv, c->sr.zoffset), ds = sub_of(d, &c->dv, c->has_dv, c->dr.zoffset);
    // sub_of picks one aspect for VkBufferImageCopy; a texture-to-texture copy copies both depth and stencil on combined
    // formats (The Legend of Zelda: Echoes of Wisdom copies its 1024x576 D24S8 depth-stencil target into a second one before
    // its rift stencil-volume pass and samples the copy's stencil in its rift shaders), and STENCIL_BIT on STENCIL8 over D24S8.
    if (!(c->flags & DM_COPY_RESOLVE)) {
        VkImageAspectFlags as = (sf->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (sf->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkImageAspectFlags ad = (df->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (df->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkImageAspectFlags both = (as ? (s->aspect & as) : s->aspect) & (ad ? (d->aspect & ad) : d->aspect);
        if (both) ss.aspectMask = ds.aspectMask = both;
    }
    // Vulkan refuses (vkEndCommandBuffer fails for the whole submission) a region outside either image or a blit the format cannot do: regions are clipped
    // to both images' levels, a copy with nothing left is skipped
    int32_t sw = (int32_t)(s->w >> ss.mipLevel ? s->w >> ss.mipLevel : 1), sh = (int32_t)(s->h >> ss.mipLevel ? s->h >> ss.mipLevel : 1);
    int32_t dw = (int32_t)(d->w >> ds.mipLevel ? d->w >> ds.mipLevel : 1), dh = (int32_t)(d->h >> ds.mipLevel ? d->h >> ds.mipLevel : 1);
    p_copy_t2t k = *c; c = &k; d->gpu_w = 1;
    // NVNcopyFlags: LINEAR_FILTER 1, ENGINE_2D 2 (nothing to do here), MIRROR_X 4, MIRROR_Y 8, MIRROR_Z 0x10: a mirrored copy is a blit with the destination's offsets
    // swapped. Pokémon Sword 1.3.2 captures its picture for a door's fade with MIRROR_Y (its lower-left origin image turned over) and draws it back; copied
    // unmirrored, the fade showed the room upside down for 7 frames (Odin 2, 2026-11-13)
    int mir = (int)(k.flags & (CF_MIRROR_X | CF_MIRROR_Y));
    if (k.flags & ~(DM_COPY_RESOLVE | 1u | 2u | CF_MIRROR_X | CF_MIRROR_Y)) VKRED_ONCE(77, "texture copy flags %#x: mirror Z (or an unknown bit) not done", k.flags & ~DM_COPY_RESOLVE);
    if (k.sr.height <= 0) k.sr.height = 1; if (k.dr.height <= 0) k.dr.height = 1;
    if (ss.mipLevel >= s->levels || ds.mipLevel >= d->levels || k.sr.xoffset < 0 || k.sr.yoffset < 0 || k.dr.xoffset < 0 || k.dr.yoffset < 0 || k.sr.xoffset >= sw || k.sr.yoffset >= sh || k.dr.xoffset >= dw || k.dr.yoffset >= dh) {
        VKRED_ONCE(72, "texture copy outside its images (src %dx%d @%d,%d of %dx%d level %u, dst %dx%d @%d,%d of %dx%d level %u): skipped", c->sr.width, c->sr.height, c->sr.xoffset, c->sr.yoffset, sw, sh, ss.mipLevel,
                   c->dr.width, c->dr.height, c->dr.xoffset, c->dr.yoffset, dw, dh, ds.mipLevel); vk_img_barrier_all(cb); return; }
    int same = k.sr.width == k.dr.width && k.sr.height == k.dr.height;
    if (k.sr.xoffset + k.sr.width > sw) { VKRED_ONCE(73, "texture copy source region clipped to its image"); k.sr.width = sw - k.sr.xoffset; if (same) k.dr.width = k.sr.width; }
    if (k.sr.yoffset + k.sr.height > sh) { VKRED_ONCE(73, "texture copy source region clipped to its image"); k.sr.height = sh - k.sr.yoffset; if (same) k.dr.height = k.sr.height; }
    if (k.dr.xoffset + k.dr.width > dw) { VKRED_ONCE(74, "texture copy destination region clipped to its image"); k.dr.width = dw - k.dr.xoffset; if (same) k.sr.width = k.dr.width; }
    if (k.dr.yoffset + k.dr.height > dh) { VKRED_ONCE(74, "texture copy destination region clipped to its image"); k.dr.height = dh - k.dr.yoffset; if (same) k.sr.height = k.dr.height; }
    if (k.sr.width <= 0 || k.sr.height <= 0 || k.dr.width <= 0 || k.dr.height <= 0) { vk_img_barrier_all(cb); return; }
    if (!(c->flags & DM_COPY_RESOLVE) && (mir || !(k.sr.width == k.dr.width && k.sr.height == k.dr.height && sf->vk == df->vk))) {   // a blit: both formats must allow it (and linear filtering)
        VkFormatProperties sp, dp; vkGetPhysicalDeviceFormatProperties(V.pd, sf->vk, &sp); vkGetPhysicalDeviceFormatProperties(V.pd, df->vk, &dp);
        if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) || (s->aspect != d->aspect) || ((s->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) && s->fmt != d->fmt)) {
            if (depth_scale(cb, s, d, ss, ds, &k)) return;
            VKRED_ONCE(75, "texture blit between formats %d → %d that cannot be blitted (%dx%d → %dx%d, present %llu): skipped", s->fmt, d->fmt, k.sr.width, k.sr.height, k.dr.width, k.dr.height, (unsigned long long)g_tex_frame); vk_img_barrier_all(cb); return; }
        if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) || (s->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) k.flags &= ~1u;   // nearest where linear is not allowed
    }
    if (!mir && s == d && sf->vk == df->vk && !memcmp(&ss, &ds, sizeof ss) && k.sr.xoffset == k.dr.xoffset && k.sr.yoffset == k.dr.yoffset && k.sr.width == k.dr.width && k.sr.height == k.dr.height && k.sr.zoffset == k.dr.zoffset) {
        vk_img_barrier_all(cb); return; }   // a copy of a region onto itself (two textures over the same storage): nothing to do, and Vulkan forbids overlapping copies
    if (c->flags & DM_COPY_RESOLVE) {
        VkImageResolve r = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
        if (s->fmt == d->fmt) vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        else {   // MSAA sRGB is not a family image; its single-sample target can be UNORM.
            if (s->aspect != VK_IMAGE_ASPECT_COLOR_BIT || d->aspect != VK_IMAGE_ASPECT_COLOR_BIT || s->samples <= 1 || d->samples != 1 ||
                sf->vk != s->fmt || sf->vk != df->vk ||
                !((s->fmt == VK_FORMAT_R8G8B8A8_SRGB && d->fmt == VK_FORMAT_R8G8B8A8_UNORM) ||
                  (s->fmt == VK_FORMAT_B8G8R8A8_SRGB && d->fmt == VK_FORMAT_B8G8R8A8_UNORM))) {
                VKRED_ONCE(107, "texture resolve between incompatible image formats %d -> %d (texture formats %d -> %d): skipped", s->fmt, d->fmt, sf->vk, df->vk);
                vk_img_barrier_all(cb); return;
            }
            VkImage tmp = transfer_image(cb, s->fmt, r.extent.width, r.extent.height); if (!tmp) return;
            VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, ds, r.dstOffset, r.extent};
            r.dstSubresource = cp.srcSubresource; r.dstOffset = cp.srcOffset;
            vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, tmp, VK_IMAGE_LAYOUT_GENERAL, 1, &r); vk_img_barrier_all(cb);
            vkCmdCopyImage(cb, tmp, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        }
    } else if (!mir && c->sr.width == c->dr.width && c->sr.height == c->dr.height && sf->vk == df->vk) {
        VkImageCopy r = {ss, {c->sr.xoffset, c->sr.yoffset, s->layers > 1 ? 0 : c->sr.zoffset}, ds, {c->dr.xoffset, c->dr.yoffset, d->layers > 1 ? 0 : c->dr.zoffset},
                         {(uint32_t)c->sr.width, (uint32_t)(c->sr.height ? c->sr.height : 1), s->layers > 1 ? 1 : (uint32_t)(c->sr.depth ? c->sr.depth : 1)}};
        vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    } else if ((s->fmt != sf->vk || d->fmt != df->vk) && blit_draw(cb, s, d, sf, df, ss, ds, c, mir)) {
        // drawn (blit_draw): no transfer images
    } else {
        VkImageBlit r = {ss, {{c->sr.xoffset, c->sr.yoffset, 0}, {c->sr.xoffset + c->sr.width, c->sr.yoffset + (c->sr.height ? c->sr.height : 1), 1}},
                         ds, {{c->dr.xoffset, c->dr.yoffset, 0}, {c->dr.xoffset + c->dr.width, c->dr.yoffset + (c->dr.height ? c->dr.height : 1), 1}}};
        VkImage si = s->img, di = d->img;
        VkImageCopy back = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, ds, r.dstOffsets[0], {(uint32_t)c->dr.width, (uint32_t)c->dr.height, 1}};
        if (s->fmt != sf->vk) {
            si = transfer_image(cb, sf->vk, (uint32_t)c->sr.width, (uint32_t)c->sr.height); if (!si) return;
            VkImageCopy cp = {ss, r.srcOffsets[0], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
            vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, si, VK_IMAGE_LAYOUT_GENERAL, 1, &cp); vk_img_barrier_all(cb);
            r.srcSubresource = cp.dstSubresource; r.srcOffsets[0] = cp.dstOffset; r.srcOffsets[1] = (VkOffset3D){c->sr.width, c->sr.height, 1};
        }
        if (d->fmt != df->vk) {
            di = transfer_image(cb, df->vk, (uint32_t)c->dr.width, (uint32_t)c->dr.height); if (!di) return;
            r.dstSubresource = back.srcSubresource; r.dstOffsets[0] = back.srcOffset; r.dstOffsets[1] = (VkOffset3D){c->dr.width, c->dr.height, 1};
        }
        if (mir & CF_MIRROR_X) { int32_t x = r.dstOffsets[0].x; r.dstOffsets[0].x = r.dstOffsets[1].x; r.dstOffsets[1].x = x; }
        if (mir & CF_MIRROR_Y) { int32_t y = r.dstOffsets[0].y; r.dstOffsets[0].y = r.dstOffsets[1].y; r.dstOffsets[1].y = y; }
        vkCmdBlitImage(cb, si, VK_IMAGE_LAYOUT_GENERAL, di, VK_IMAGE_LAYOUT_GENERAL, 1, &r, (c->flags & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        if (di != d->img) { vk_img_barrier_all(cb); vkCmdCopyImage(cb, di, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &back); }
    }
    t2t_lin_back(cb, d, k.dst, df, &k);
    vk_img_barrier_all(cb);
}
static void clear_tex(const p_clear_tex *c) {
    vk_end_pass();
    vkimg_t *im = vk_tex_lossless(c->tex); if (!im) return;
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, im); vk_img_barrier_all(cb); im->gpu_w = 1;
    VkImageSubresourceLayers l = sub_of(im, &c->view, c->has_view, c->r.zoffset);
    VkImageSubresourceRange rg = {l.aspectMask, l.mipLevel, 1, l.baseArrayLayer, im->layers > 1 ? (uint32_t)(c->r.depth ? c->r.depth : 1) : 1};
    if (c->r.xoffset || c->r.yoffset || (uint32_t)c->r.width < (im->w >> l.mipLevel) || (uint32_t)c->r.height < (im->h >> l.mipLevel)) VKRED_ONCE(71, "partial texture clear: the whole level is cleared");
    if (im->aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearColorValue v; memcpy(&v, c->c.u, 16);
        const vkfmt_t *f = vk_fmt(c->has_view && c->view.set_format ? c->view.format : c->tex->d.format);
        if (f && ((f->vk == VK_FORMAT_R8G8B8A8_SRGB && im->fmt == VK_FORMAT_R8G8B8A8_UNORM) ||
                  (f->vk == VK_FORMAT_B8G8R8A8_SRGB && im->fmt == VK_FORMAT_B8G8R8A8_UNORM))) {
            // ClearColorImage encodes only an sRGB image; family backing is UNORM.
            for (int i = 0; i < 3; i++) { float x = fminf(fmaxf(v.float32[i], 0.0f), 1.0f); v.float32[i] = x <= 0.0031308f ? 12.92f * x : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f; }
        }
        vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg);
    }
    else { VkClearDepthStencilValue v = {c->c.f[0], c->c.u[1]}; rg.aspectMask = im->aspect; vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg); }
    vk_img_barrier_all(cb);
}
// NVN2 DLSS evaluation on Android Vulkan: Qualcomm Snapdragon Game Super Resolution 2 (SGSR 2)
// two-pass fragment pipeline (sgsr2_convert.frag at input resolution + sgsr2_upscale.frag at output
// resolution with MRT history output), falling back to linear blit (copy_t2t) when unavailable.
// DM_VK_DLSS=sgsr2|2 (default): SGSR 2 temporal upscaler; spatial|1: un-jittered single-frame; blit|0: raw linear blit.
#include "sgsr2_convert_frag.spv.h"
#include "sgsr2_upscale_frag.spv.h"
enum { DLSS_F_MV_LOWRES = 1 << 1, DLSS_F_DEPTH_INVERTED = 1 << 3, DLSS_F_AUTO_EXPOSURE = 1 << 6 };
enum { DLSS_SGSR2_KEEP = 8 };
typedef struct {
    uint64_t net, used;
    uint32_t iw, ih, hw, hh;
    VkFormat hfmt;
    int idx, fresh;
    // Pass 1 intermediate (iw x ih, RGBA16F: Motion.xy, DepthClip.z, ReactiveBias.w)
    VkImage mda_img;
    VkDeviceMemory mda_mem;
    void *mda_sub;
    VkImageView mda_view;
    // Pass 2 ping-pong history (hw x hh, matching dst format when B10G11R11 else RGBA16F)
    VkImage hist_img[2];
    VkDeviceMemory hist_mem[2];
    void *hist_sub[2];
    VkImageView hist_view[2];
} dlss_sgsr2_t;
static struct {
    VkPipelineLayout conv_pl, up_pl;
    VkDescriptorSetLayout conv_dsl, up_dsl;
    VkSampler samp_lin, samp_near;
    VkShaderModule vs, conv_fs, up_fs;
    VkPipeline conv_pipe;
    int bad;
    VkFormat dst_f[8], hist_f[8];
    VkPipeline up_p[8];
    int n;
    dlss_sgsr2_t h[DLSS_SGSR2_KEEP];
    uint64_t tick;
} g_dlss;

typedef struct {
    float inRect[4], mvRect[4], auxRect[4], outMeta[4];
    uint32_t flags[4];
} sgsr2_conv_push_t;
typedef struct {
    float inRect[4], outRect[4], rcpSizes[4], jitterScale[4], blendMeta[4];
} sgsr2_up_push_t;
_Static_assert(sizeof(sgsr2_conv_push_t) == 80, "sgsr2_conv_push_t fits 128-byte push constant minimum");
_Static_assert(sizeof(sgsr2_up_push_t) == 80, "sgsr2_up_push_t fits 128-byte push constant minimum");

static void dlss_sgsr2_drop(dlss_sgsr2_t *e) {
    if (e->mda_view) vk_defer_free_view(e->mda_view);
    if (e->mda_img) {
        if (e->mda_sub) vk_defer_free_image_sub(e->mda_img, e->mda_sub);
        else vk_defer_free_image(e->mda_img, e->mda_mem);
    }
    for (int k = 0; k < 2; k++) {
        if (e->hist_view[k]) vk_defer_free_view(e->hist_view[k]);
        if (e->hist_img[k]) {
            if (e->hist_sub[k]) vk_defer_free_image_sub(e->hist_img[k], e->hist_sub[k]);
            else vk_defer_free_image(e->hist_img[k], e->hist_mem[k]);
        }
    }
    memset(e, 0, sizeof *e);
}

static int dlss_make_rt_image(VkCommandBuffer cb, uint32_t w, uint32_t h, VkFormat fmt,
                              VkImage *out_img, VkDeviceMemory *out_mem, void **out_sub, VkImageView *out_view) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {w, h, 1}, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = vkCreateImage(V.dev, &ci, NULL, out_img);
    if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
    if (r) return 0;
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, *out_img, &rq);
    VkDeviceSize off;
    *out_mem = vk_image_memory(&rq, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT), &off, out_sub);
    if (!*out_mem) { vkDestroyImage(V.dev, *out_img, NULL); *out_img = VK_NULL_HANDLE; return 0; }
    r = vkBindImageMemory(V.dev, *out_img, *out_mem, off);
    if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
    if (r) return 0;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, *out_img, VK_IMAGE_VIEW_TYPE_2D, fmt,
        {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(V.dev, &vi, NULL, out_view)) return 0;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        *out_img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    return 1;
}

static dlss_sgsr2_t *dlss_sgsr2_get(VkCommandBuffer cb, uint64_t net, uint32_t iw, uint32_t ih, uint32_t hw, uint32_t hh, VkFormat hfmt) {
    int slot = -1;
    for (int i = 0; i < DLSS_SGSR2_KEEP; i++) {
        if (g_dlss.h[i].hist_img[0] && g_dlss.h[i].net == net && g_dlss.h[i].hw == hw && g_dlss.h[i].hh == hh && g_dlss.h[i].hfmt == hfmt) {
            dlss_sgsr2_t *e = &g_dlss.h[i];
            // Dynamic input resolution: resize only the small Pass 1 MDA buffer while keeping 1080p history intact
            if (e->iw != iw || e->ih != ih) {
                if (e->mda_view) { vk_defer_free_view(e->mda_view); e->mda_view = VK_NULL_HANDLE; }
                if (e->mda_img) {
                    if (e->mda_sub) vk_defer_free_image_sub(e->mda_img, e->mda_sub);
                    else vk_defer_free_image(e->mda_img, e->mda_mem);
                    e->mda_img = VK_NULL_HANDLE; e->mda_mem = VK_NULL_HANDLE; e->mda_sub = NULL;
                }
                if (!dlss_make_rt_image(cb, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT, &e->mda_img, &e->mda_mem, &e->mda_sub, &e->mda_view)) {
                    dlss_sgsr2_drop(e); return NULL;
                }
                e->iw = iw; e->ih = ih;
            }
            e->used = ++g_dlss.tick;
            return e;
        }
        if (slot < 0 || !g_dlss.h[i].hist_img[0] || (g_dlss.h[slot].hist_img[0] && g_dlss.h[i].used < g_dlss.h[slot].used))
            slot = i;
    }
    dlss_sgsr2_t *e = &g_dlss.h[slot];
    if (e->hist_img[0] || e->mda_img) dlss_sgsr2_drop(e);
    if (!dlss_make_rt_image(cb, iw, ih, VK_FORMAT_R16G16B16A16_SFLOAT, &e->mda_img, &e->mda_mem, &e->mda_sub, &e->mda_view)) {
        dlss_sgsr2_drop(e); return NULL;
    }
    for (int k = 0; k < 2; k++) {
        if (!dlss_make_rt_image(cb, hw, hh, hfmt, &e->hist_img[k], &e->hist_mem[k], &e->hist_sub[k], &e->hist_view[k])) {
            dlss_sgsr2_drop(e); return NULL;
        }
    }
    e->net = net; e->iw = iw; e->ih = ih; e->hw = hw; e->hh = hh; e->hfmt = hfmt;
    e->idx = 0; e->fresh = 1; e->used = ++g_dlss.tick;
    return e;
}

static int dlss_sgsr2_init_common(void) {
    if (g_dlss.conv_pipe) return 1;
    if (g_dlss.bad || !V.has_dynrender) return 0;
    void vk_dsl_register(VkDescriptorSetLayout l, const VkDescriptorSetLayoutBinding *b, uint32_t n);
    VkDescriptorSetLayoutBinding b3[3];
    for (uint32_t i = 0; i < 3; i++)
        b3[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 3, b3};
    VkResult r = vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dlss.conv_dsl);
    if (!r) { vk_dsl_register(g_dlss.conv_dsl, b3, 3); r = vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dlss.up_dsl); }
    if (!r) vk_dsl_register(g_dlss.up_dsl, b3, 3);
    VkPushConstantRange pr_c = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sgsr2_conv_push_t)};
    VkPushConstantRange pr_u = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sgsr2_up_push_t)};
    VkPipelineLayoutCreateInfo pl_c = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_dlss.conv_dsl, 1, &pr_c};
    VkPipelineLayoutCreateInfo pl_u = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_dlss.up_dsl, 1, &pr_u};
    if (!r) r = vkCreatePipelineLayout(V.dev, &pl_c, NULL, &g_dlss.conv_pl);
    if (!r) r = vkCreatePipelineLayout(V.dev, &pl_u, NULL, &g_dlss.up_pl);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (!r) r = vkCreateSampler(V.dev, &si, NULL, &g_dlss.samp_lin);
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (!r) r = vkCreateSampler(V.dev, &si, NULL, &g_dlss.samp_near);
    VkShaderModuleCreateInfo vi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof maskclear_vert_spv, maskclear_vert_spv};
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof sgsr2_convert_frag_spv, sgsr2_convert_frag_spv};
    VkShaderModuleCreateInfo ui = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof sgsr2_upscale_frag_spv, sgsr2_upscale_frag_spv};
    if (!r) r = vkCreateShaderModule(V.dev, &vi, NULL, &g_dlss.vs);
    if (!r) r = vkCreateShaderModule(V.dev, &ci, NULL, &g_dlss.conv_fs);
    if (!r) r = vkCreateShaderModule(V.dev, &ui, NULL, &g_dlss.up_fs);
    if (!r) {
        VkPipelineShaderStageCreateInfo ss[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_dlss.vs, "main", NULL},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_dlss.conv_fs, "main", NULL}};
        VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
        VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f};
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState cba = {0, 0, 0, 0, 0, 0, 0, 0xf};
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0, 0, 0, 0}};
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
        VkFormat mfmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &mfmt};
        VkGraphicsPipelineCreateInfo pci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci, 0, 2, ss, &vin, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, g_dlss.conv_pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
        r = vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &pci, NULL, &g_dlss.conv_pipe);
        vk_pipeline_cache_changed();
    }
    if (r) { g_dlss.bad = 1; VKRED_ONCE(183, "DLSS SGSR2: setup failed (%d): falling back to linear blit", r); return 0; }
    return 1;
}

static VkPipeline dlss_sgsr2_up_pipeline(VkFormat dst_fmt, VkFormat hist_fmt) {
    if (!dlss_sgsr2_init_common()) return VK_NULL_HANDLE;
    for (int i = 0; i < g_dlss.n; i++) if (g_dlss.dst_f[i] == dst_fmt && g_dlss.hist_f[i] == hist_fmt) return g_dlss.up_p[i];
    if (g_dlss.n == 8) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo ss[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_dlss.vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_dlss.up_fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[2] = {{0, 0, 0, 0, 0, 0, 0, 0xf}, {0, 0, 0, 0, 0, 0, 0, 0xf}};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 2, cba, {0, 0, 0, 0}};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkFormat fmts[2] = {dst_fmt, hist_fmt};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 2, fmts};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci, 0, 2, ss, &vin, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, g_dlss.up_pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &ci, NULL, &p)) {
        VKRED_ONCE(184, "DLSS SGSR2: no upscale pipeline for format %d: falling back to linear blit", dst_fmt);
        p = VK_NULL_HANDLE;
    }
    vk_pipeline_cache_changed();
    g_dlss.dst_f[g_dlss.n] = dst_fmt; g_dlss.hist_f[g_dlss.n] = hist_fmt; g_dlss.up_p[g_dlss.n++] = p;
    return p;
}

static int dlss_mode_get(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("DM_VK_DLSS");
        if (!e || !*e || !strcmp(e, "sgsr2") || !strcmp(e, "taa") || !strcmp(e, "2")) mode = 2;
        else if (!strcmp(e, "spatial") || !strcmp(e, "1")) mode = 1;
        else mode = 0;
    }
    return mode;
}

static void dlss_signs_get(float s[4]) {
    static int init;
    // Verified on NVN2 (Fire Emblem Fortune's Weave): jitterOffset is added to input UV (+1,+1), matching Qualcomm SGSR 2 and MetalFX.
    static float v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (!init) {
        init = 1;
        const char *e = getenv("DM_VK_DLSS_SIGN");
        if (e && *e) {
            float a, b, c, d;
            if (sscanf(e, "%f,%f,%f,%f", &a, &b, &c, &d) == 4) { v[0] = a; v[1] = b; v[2] = c; v[3] = d; }
        }
    }
    memcpy(s, v, sizeof v);
}

static int dlss_eval_sgsr2(const p_dlss *p, int iw, int ih, int ow, int oh, int spatial_only) {
    const tex_t *src = p->tex[DLSS_COLOR], *dst = p->tex[DLSS_OUTPUT];
    const tex_t *dep = p->tex[DLSS_DEPTH], *mot = p->tex[DLSS_MOTION], *bias = p->tex[DLSS_BIAS];
    if (!V.has_dynrender || src == dst) return 0;
    const vkfmt_t *sf = vk_fmt(src->d.format), *df = vk_fmt(dst->d.format);
    if (!sf || !df || sf->is_int || df->is_int || sf->compressed || df->compressed || sf->dec || df->dec) return 0;
    VkFormatProperties sp, dp;
    vkGetPhysicalDeviceFormatProperties(V.pd, sf->vk, &sp);
    vkGetPhysicalDeviceFormatProperties(V.pd, df->vk, &dp);
    if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return 0;
    // Use compact 4 B/px B10G11R11 history when dst is B10G11R11 (halves 1080p write bandwidth); RGBA16F otherwise (preserves alpha & linear HDR).
    VkFormat hfmt = (df->vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
                     (dp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                    ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;

    vk_end_pass();
    vkimg_t *src_im = NULL, *dst_im = vk_tex_lossless(dst), *dep_im = NULL, *mot_im = NULL, *bias_im = NULL;
    if (!dst_im || dst_im->samples > 1 || dst_im->d > 1 || dst_im->layers > 1 || dst_im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return 0;
    VkImageView sv = vk_tex_view(src, NULL, 1, 0, 0, &src_im);
    VkImageView dv = vk_img_view(dst_im, df->vk, 0, 0, 1);
    if (!sv || !dv || !src_im || src_im == dst_im || src_im->samples > 1) return 0;
    VkPipeline up_pipe = dlss_sgsr2_up_pipeline(df->vk, hfmt);
    if (!up_pipe) return 0;

    int ox = p->base[DLSS_OUTPUT][0], oy = p->base[DLSS_OUTPUT][1];
    if (ox < 0 || oy < 0 || ox + ow > (int)dst_im->w || oy + oh > (int)dst_im->h) return 0;
    int sx = p->base[DLSS_COLOR][0], sy = p->base[DLSS_COLOR][1];
    if (sx < 0 || sy < 0 || sx + iw > (int)src_im->w || sy + ih > (int)src_im->h) return 0;

    uint32_t hw = (uint32_t)(ox + ow), hh = (uint32_t)(oy + oh);
    VkCommandBuffer cb = vk_cmd();
    dlss_sgsr2_t *st = dlss_sgsr2_get(cb, p->net, (uint32_t)iw, (uint32_t)ih, hw, hh, hfmt);
    if (!st) return 0;

    VkImageView dep_v = VK_NULL_HANDLE, mot_v = VK_NULL_HANDLE, bias_v = VK_NULL_HANDLE;
    if (!spatial_only && dep && dep->magic == MAGIC('T', 'E', 'X', 0)) dep_v = vk_tex_view(dep, NULL, 1, 0, 0, &dep_im);
    if (!spatial_only && mot && mot->magic == MAGIC('T', 'E', 'X', 0)) mot_v = vk_tex_view(mot, NULL, 1, 0, 0, &mot_im);
    if (!spatial_only && bias && bias->magic == MAGIC('T', 'E', 'X', 0)) bias_v = vk_tex_view(bias, NULL, 1, 0, 0, &bias_im);

    vk_watch(src_im, "DLSS color"); vk_watch(dst_im, "DLSS output");
    vk_tex_prepare(cb, src_im); vk_tex_prepare(cb, dst_im);
    if (dep_im) vk_tex_prepare(cb, dep_im);
    if (mot_im) vk_tex_prepare(cb, mot_im);
    if (bias_im) vk_tex_prepare(cb, bias_im);
    vk_img_barrier_all(cb);
    dst_im->gpu_w = 1;

    float sgn[4]; dlss_signs_get(sgn);
    VkImageView dummy = vk_dummy_view(1, 0, 0, 0, 0);
    int reset = spatial_only || p->reset || st->fresh || !mot_v;

    // Pass 1: SGSR 2 Convert at input resolution (iw x ih) -> MotionDepthClipAlphaBuffer (RGBA16F)
    if (!spatial_only) {
        VkDescriptorSet cset = vk_alloc_set(g_dlss.conv_dsl);
        VkDescriptorImageInfo cii[3] = {
            {g_dlss.samp_near, dep_v  ? dep_v  : dummy, VK_IMAGE_LAYOUT_GENERAL},
            {g_dlss.samp_near, mot_v  ? mot_v  : dummy, VK_IMAGE_LAYOUT_GENERAL},
            {g_dlss.samp_near, bias_v ? bias_v : dummy, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet cwr[3];
        for (uint32_t i = 0; i < 3; i++)
            cwr[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cset, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cii[i]};
        vkUpdateDescriptorSets(V.dev, 3, cwr, 0, NULL);

        uint32_t cfl = ((p->flags & DLSS_F_DEPTH_INVERTED) ? 2u : 0u)
                     | ((p->flags & DLSS_F_MV_LOWRES) ? 4u : 0u)
                     | (bias_v ? 8u : 0u) | (dep_v ? 16u : 0u) | (mot_v ? 32u : 0u);
        sgsr2_conv_push_t cpc = {
            {(float)p->base[DLSS_DEPTH][0], (float)p->base[DLSS_DEPTH][1], (float)iw, (float)ih},
            {(float)p->base[DLSS_MOTION][0], (float)p->base[DLSS_MOTION][1], p->mv[0] * sgn[2], p->mv[1] * sgn[3]},
            {(float)p->base[DLSS_BIAS][0], (float)p->base[DLSS_BIAS][1], dep_im ? 1.0f / (float)dep_im->w : 0.0f, dep_im ? 1.0f / (float)dep_im->h : 0.0f},
            {(float)ow, (float)oh, 0.95f, 0.0f},
            {cfl, 0u, 0u, 0u},
        };
        VkRect2D carea = {{0, 0}, {(uint32_t)iw, (uint32_t)ih}};
        VkRenderingAttachmentInfo cca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, st->mda_view, VK_IMAGE_LAYOUT_GENERAL,
            VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo cri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, carea, 1, 0, 1, &cca, NULL, NULL};
        vkCmdBeginRendering(cb, &cri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dlss.conv_pipe); S.bound_pipe = VK_NULL_HANDLE;
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dlss.conv_pl, 0, 1, &cset, 0, NULL);
        VkViewport cvp = {0, 0, (float)iw, (float)ih, 0, 1};
        vkCmdSetViewport(cb, 0, 1, &cvp);
        vkCmdSetScissor(cb, 0, 1, &carea);
        vkCmdPushConstants(cb, g_dlss.conv_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof cpc, &cpc);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);

        // Tight color-output -> fragment-read barrier on MDA buffer alone (avoids stalling unrelated GPU work)
        VkImageMemoryBarrier mb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            st->mda_img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &mb);
    }

    // Pass 2: SGSR 2 Upscale at output resolution (ow x oh) -> MRT (dst, hist_write)
    int r_idx = st->idx, w_idx = st->idx ^ 1;
    VkDescriptorSet uset = vk_alloc_set(g_dlss.up_dsl);
    VkDescriptorImageInfo uii[3] = {
        {g_dlss.samp_lin,  st->hist_view[r_idx],                     VK_IMAGE_LAYOUT_GENERAL},
        {g_dlss.samp_lin,  spatial_only ? dummy : st->mda_view,      VK_IMAGE_LAYOUT_GENERAL},
        {g_dlss.samp_near, sv,                                       VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet uwr[3];
    for (uint32_t i = 0; i < 3; i++)
        uwr[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, uset, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &uii[i]};
    vkUpdateDescriptorSets(V.dev, 3, uwr, 0, NULL);

    float sx_ratio = fminf((float)ow / (float)iw, 1.99f);
    float area_ratio = ((float)ow * (float)oh) / ((float)iw * (float)ih);
    float scale_factor = fminf(20.0f, area_ratio * area_ratio * area_ratio);
    sgsr2_up_push_t upc = {
        {(float)sx, (float)sy, (float)iw, (float)ih},
        {(float)ox, (float)oy, (float)ow, (float)oh},
        {1.0f / (float)iw, 1.0f / (float)ih, 1.0f / (float)hw, 1.0f / (float)hh},
        {p->jitter[0] * sgn[0], p->jitter[1] * sgn[1], sx_ratio, scale_factor},
        {0.3f, reset ? 1.0f : 0.0f, p->pre_exposure > 0.0f ? p->pre_exposure : 1.0f, spatial_only ? 1.0f : 0.0f},
    };

    VkRect2D uarea = {{ox, oy}, {(uint32_t)ow, (uint32_t)oh}};
    int whole_dst = !ox && !oy && (uint32_t)ow == dst_im->w && (uint32_t)oh == dst_im->h;
    int whole_hist = !ox && !oy && (uint32_t)ow == hw && (uint32_t)oh == hh;
    VkRenderingAttachmentInfo uca[2] = {
        {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, dv, VK_IMAGE_LAYOUT_GENERAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
         whole_dst ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE},
        {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, st->hist_view[w_idx], VK_IMAGE_LAYOUT_GENERAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
         whole_hist ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE},
    };
    VkRenderingInfo uri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, uarea, 1, 0, 2, uca, NULL, NULL};
    vkCmdBeginRendering(cb, &uri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, up_pipe); S.bound_pipe = VK_NULL_HANDLE;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dlss.up_pl, 0, 1, &uset, 0, NULL);
    VkViewport uvp = {0, 0, (float)hw, (float)hh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &uvp);
    vkCmdSetScissor(cb, 0, 1, &uarea);
    vkCmdPushConstants(cb, g_dlss.up_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof upc, &upc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    g_bc_stale = 1;
    st->idx = w_idx;
    st->fresh = 0;
    vk_img_barrier_all(cb);

    static int once;
    if (!once++) VKLOG("DLSS evaluate: %s %dx%d (@%d,%d fmt %d) -> %dx%d (@%d,%d fmt %d, hist fmt %d), depth %s, motion %s (scale %.2f,%.2f), bias %s, flags %#x, sign (%.0f,%.0f,%.0f,%.0f)",
                       spatial_only ? "SGSR2 spatial" : "Qualcomm SGSR2 2-pass",
                       iw, ih, sx, sy, sf->vk, ow, oh, ox, oy, df->vk, hfmt,
                       dep_v ? "yes" : "no", mot_v ? "yes" : "no", p->mv[0], p->mv[1],
                       bias_v ? "yes" : "no", p->flags, sgn[0], sgn[1], sgn[2], sgn[3]);
    return 1;
}

static void dlss_eval(const p_dlss *p) {
    const tex_t *src = p->tex[DLSS_COLOR], *dst = p->tex[DLSS_OUTPUT];
    if (!src || !dst || src->magic != MAGIC('T', 'E', 'X', 0) || dst->magic != MAGIC('T', 'E', 'X', 0)) {
        VKRED_ONCE(182, "DLSS evaluation missing valid input or output texture: skipped");
        return;
    }
    int iw = p->iw > 0 ? p->iw : (int)src->d.width, ih = p->ih > 0 ? p->ih : (int)src->d.height;
    int ow = p->ow > 0 ? p->ow : (int)dst->d.width, oh = p->oh > 0 ? p->oh : (int)dst->d.height;
    static int dlog = -1, dlog_n;
    if (dlog < 0) { const char *e = getenv("DM_VK_DLSS_LOG"); dlog = e && atoi(e) != 0; }
    if (dlog && dlog_n < 24) {
        dlog_n++;
        const tex_t *dep = p->tex[DLSS_DEPTH], *mot = p->tex[DLSS_MOTION], *bias = p->tex[DLSS_BIAS];
        VKLOG("DLSS[%d]: %dx%d->%dx%d jitter=(%.4f,%.4f) mv=(%.3f,%.3f) exp=%.3f rst=%u fl=%#x col=%#x(%ux%u) out=%#x(%ux%u) dep=%#x(%ux%u) mot=%#x(%ux%u) bias=%#x(%ux%u)",
              dlog_n, iw, ih, ow, oh, p->jitter[0], p->jitter[1], p->mv[0], p->mv[1], p->pre_exposure, p->reset, p->flags,
              (unsigned)src->d.format, src->d.width, src->d.height,
              (unsigned)dst->d.format, dst->d.width, dst->d.height,
              dep ? (unsigned)dep->d.format : 0u, dep ? dep->d.width : 0u, dep ? dep->d.height : 0u,
              mot ? (unsigned)mot->d.format : 0u, mot ? mot->d.width : 0u, mot ? mot->d.height : 0u,
              bias ? (unsigned)bias->d.format : 0u, bias ? bias->d.width : 0u, bias ? bias->d.height : 0u);
    }
    int mode = dlss_mode_get();
    if (mode > 0 && dlss_eval_sgsr2(p, iw, ih, ow, oh, mode == 1)) return;
    static int once;
    if (!once++) VKLOG("DLSS evaluate: linear blit %dx%d (@%d,%d) -> %dx%d (@%d,%d)",
                       iw, ih, p->base[DLSS_COLOR][0], p->base[DLSS_COLOR][1], ow, oh, p->base[DLSS_OUTPUT][0], p->base[DLSS_OUTPUT][1]);
    p_copy_t2t c; memset(&c, 0, sizeof c);
    c.src = src; c.dst = dst;
    c.sr = (NVNcopyRegion){p->base[DLSS_COLOR][0], p->base[DLSS_COLOR][1], 0, iw, ih, 1};
    c.dr = (NVNcopyRegion){p->base[DLSS_OUTPUT][0], p->base[DLSS_OUTPUT][1], 0, ow, oh, 1};
    c.flags = 1;   // NVN_COPY_FLAGS_LINEAR_FILTER_BIT
    copy_t2t(&c);
}

