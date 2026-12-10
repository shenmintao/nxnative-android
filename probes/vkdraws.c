// vkdraws: the GPU front-end cost of many small render passes and draws, the shape of a BotW frame on Mali (V2405A: ~170 passes, ~4,700 draws a
// frame, ~6 % of the tiles shaded; the frame is front-end bound). Compares Vulkan drivers: the system one, or an ICD .so given in VK_DRIVER (e.g. PanVK).
// One command buffer holds a "frame": P render passes (colour + depth loaded and stored, a full memory barrier before each, as gfx_vk_exec.c does),
// D draws of a small triangle each, a pipeline change every 8 draws, push constants per draw. It is recorded R times (CPU time) and submitted N times
// (GPU time from timestamps at its start and end). usage: vkdraws [P D W H N]
// Build: clang --target=aarch64-linux-android29 -O2 vkdraws.c -o vkdraws -ldl   (vkdraws_shaders.h next to it)
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "vkdraws_shaders.h"   // glslc -O of the two shaders below, as uint32 arrays

#define F(n) static PFN_##n n
F(vkGetInstanceProcAddr); F(vkCreateInstance); F(vkEnumeratePhysicalDevices); F(vkGetPhysicalDeviceProperties); F(vkGetPhysicalDeviceQueueFamilyProperties);
F(vkGetPhysicalDeviceMemoryProperties); F(vkCreateDevice); F(vkGetDeviceProcAddr);
F(vkGetDeviceQueue); F(vkCreateImage); F(vkGetImageMemoryRequirements); F(vkAllocateMemory); F(vkBindImageMemory); F(vkCreateImageView); F(vkCreateRenderPass);
F(vkCreateFramebuffer); F(vkCreateShaderModule); F(vkCreatePipelineLayout); F(vkCreateGraphicsPipelines); F(vkCreateCommandPool); F(vkAllocateCommandBuffers);
F(vkBeginCommandBuffer); F(vkEndCommandBuffer); F(vkResetCommandBuffer); F(vkCmdPipelineBarrier); F(vkCmdBeginRenderPass); F(vkCmdEndRenderPass); F(vkCmdBindPipeline);
F(vkCmdPushConstants); F(vkCmdDraw); F(vkCmdSetViewport); F(vkCmdSetScissor); F(vkCreateQueryPool); F(vkCmdResetQueryPool); F(vkCmdWriteTimestamp);
F(vkGetQueryPoolResults); F(vkCreateFence); F(vkResetFences); F(vkWaitForFences); F(vkQueueSubmit);
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAILED %s = %d\n", #x, r_); exit(1); } } while (0)
static uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags want) { for (uint32_t t = 0; t < mp.memoryTypeCount; t++) if ((bits >> t & 1) && (mp.memoryTypes[t].propertyFlags & want) == want) return t; return 0; }
static VkImageView image(VkFormat f, uint32_t w, uint32_t h, VkImageUsageFlags u, VkImageAspectFlags asp, VkImage *out) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, f, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    CK(vkCreateImage(dev, &ci, NULL, out)); VkMemoryRequirements rq; vkGetImageMemoryRequirements(dev, *out, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, mtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)}; VkDeviceMemory m;
    CK(vkAllocateMemory(dev, &ai, NULL, &m)); CK(vkBindImageMemory(dev, *out, m, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, *out, VK_IMAGE_VIEW_TYPE_2D, f, {0}, {asp, 0, 1, 0, 1}}; VkImageView v;
    CK(vkCreateImageView(dev, &vi, NULL, &v)); return v;
}
int main(int argc, char **argv) {
    uint32_t P = argc > 1 ? (uint32_t)atoi(argv[1]) : 170, D = argc > 2 ? (uint32_t)atoi(argv[2]) : 28, W = argc > 3 ? (uint32_t)atoi(argv[3]) : 1152, H = argc > 4 ? (uint32_t)atoi(argv[4]) : 648;
    int N = argc > 5 ? atoi(argv[5]) : 120, R = 20;
    const char *icd = getenv("VK_DRIVER"); void *lib = dlopen(icd ? icd : "libvulkan.so", RTLD_NOW);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
    if (icd) { VkResult (VKAPI_PTR *neg)(uint32_t *) = (VkResult (VKAPI_PTR *)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"); uint32_t iv = 5; if (neg) neg(&iv);
               vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr"); }
    else vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define IG(n) n = (PFN_##n)vkGetInstanceProcAddr(inst, #n)
    IG(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkdraws", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app}; CK(vkCreateInstance(&ici, NULL, &inst));
    IG(vkEnumeratePhysicalDevices); IG(vkGetPhysicalDeviceProperties); IG(vkGetPhysicalDeviceQueueFamilyProperties); IG(vkGetPhysicalDeviceMemoryProperties); IG(vkCreateDevice); IG(vkGetDeviceProcAddr);
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp); vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t qn = 16; VkQueueFamilyProperties qp[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qp); uint32_t qf = 0; while (qf < qn && !(qp[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qf++;
    float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qf, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci}; CK(vkCreateDevice(pd, &dci, NULL, &dev));
#define DG(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    DG(vkGetDeviceQueue); DG(vkCreateImage); DG(vkGetImageMemoryRequirements); DG(vkAllocateMemory); DG(vkBindImageMemory); DG(vkCreateImageView); DG(vkCreateRenderPass);
    DG(vkCreateFramebuffer); DG(vkCreateShaderModule); DG(vkCreatePipelineLayout); DG(vkCreateGraphicsPipelines); DG(vkCreateCommandPool); DG(vkAllocateCommandBuffers);
    DG(vkBeginCommandBuffer); DG(vkEndCommandBuffer); DG(vkResetCommandBuffer); DG(vkCmdPipelineBarrier); DG(vkCmdBeginRenderPass); DG(vkCmdEndRenderPass); DG(vkCmdBindPipeline);
    DG(vkCmdPushConstants); DG(vkCmdDraw); DG(vkCmdSetViewport); DG(vkCmdSetScissor); DG(vkCreateQueryPool); DG(vkCmdResetQueryPool); DG(vkCmdWriteTimestamp);
    DG(vkGetQueryPoolResults); DG(vkCreateFence); DG(vkResetFences); DG(vkWaitForFences); DG(vkQueueSubmit);
    VkQueue q; vkGetDeviceQueue(dev, qf, 0, &q);
    printf("%s, %u passes x %u draws at %ux%u, %d submissions\n", pp.deviceName, P, D, W, H, N);
    VkImage ci_, di_; VkImageView cv = image(VK_FORMAT_R8G8B8A8_UNORM, W, H, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &ci_);
    VkImageView dv = image(VK_FORMAT_D24_UNORM_S8_UINT, W, H, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, &di_);
    VkAttachmentDescription ad[2] = {
        {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL},
        {0, VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL}};
    VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_GENERAL}, dr = {1, VK_IMAGE_LAYOUT_GENERAL};
    VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &cr, NULL, &dr};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 2, ad, 1, &sd}; VkRenderPass rp; CK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
    VkImageView views[2] = {cv, dv}; VkFramebufferCreateInfo fbi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 2, views, W, H, 1}; VkFramebuffer fb; CK(vkCreateFramebuffer(dev, &fbi, NULL, &fb));
    VkShaderModuleCreateInfo vsi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof VS, VS}, fsi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof FS, FS};
    VkShaderModule vm, fm; CK(vkCreateShaderModule(dev, &vsi, NULL, &vm)); CK(vkCreateShaderModule(dev, &fsi, NULL, &fm));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr}; VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkPipeline pipe[2];
    for (int k = 0; k < 2; k++) {
        VkPipelineShaderStageCreateInfo ss[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main"}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main"}};
        VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1};
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, 1, k == 0, VK_COMPARE_OP_LESS_OR_EQUAL};
        VkPipelineColorBlendAttachmentState ba = {(VkBool32)k, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf};
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &ba};
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, ss, &vin, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, pl, rp, 0};
        CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, NULL, &pipe[k]));
    }
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2}; VkQueryPool tq; CK(vkCreateQueryPool(dev, &qpi, NULL, &tq));
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf}; VkCommandPool cp; CK(vkCreateCommandPool(dev, &cpi, NULL, &cp));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1}; VkCommandBuffer cbuf; CK(vkAllocateCommandBuffers(dev, &cai, &cbuf));
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CK(vkCreateFence(dev, &fci, NULL, &fence));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cbuf};
    VkCommandBufferBeginInfo bbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    // the images to GENERAL once
    CK(vkBeginCommandBuffer(cbuf, &bbi));
    VkImageMemoryBarrier ib[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, ci_, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                                  {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, di_, {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}}};
    vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 2, ib);
    CK(vkEndCommandBuffer(cbuf)); CK(vkQueueSubmit(q, 1, &si, fence)); CK(vkWaitForFences(dev, 1, &fence, 1, ~0ull)); CK(vkResetFences(dev, 1, &fence));
    // BAR=full (default, gfx_vk_exec.c's vk_img_barrier_all), BAR=frag (attachment writes before the next pass's fragment work only: its vertex/binning
    // work may overlap the last pass's fragment work), BAR=none
    // BAR=frag2: every earlier stage (ALL_COMMANDS, memory writes) before the next pass's fragment stages only
    const char *bar = getenv("BAR"); int bmode = bar && !strcmp(bar, "none") ? 0 : bar && !strcmp(bar, "frag") ? 2 : bar && !strcmp(bar, "frag2") ? 3 : 1;
    printf("barrier before each pass: %s\n", bmode == 0 ? "none" : bmode == 2 ? "attachment -> fragment" : bmode == 3 ? "all -> fragment" : "full");
    double rec[64]; uint32_t seed = 12345;
    for (int r = 0; r < R; r++) {   // record the frame R times: the driver's CPU cost (the last recording is the one submitted)
        CK(vkResetCommandBuffer(cbuf, 0)); double t0 = now_ms();
        CK(vkBeginCommandBuffer(cbuf, &bbi));
        vkCmdResetQueryPool(cbuf, tq, 0, 2); vkCmdWriteTimestamp(cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tq, 0);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        VkViewport vp = {0, 0, (float)W, (float)H, 0, 1}; VkRect2D sc = {{0, 0}, {W, H}};
        for (uint32_t p = 0; p < P; p++) {
            if (bmode == 1) vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            else if (bmode == 3) {
                VkMemoryBarrier fb3 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
                vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &fb3, 0, NULL, 0, NULL);
            }
            else if (bmode == 2) {
                VkMemoryBarrier fb2 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
                vkCmdPipelineBarrier(cbuf, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &fb2, 0, NULL, 0, NULL);
            }
            VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}};
            vkCmdBeginRenderPass(cbuf, &rbi, VK_SUBPASS_CONTENTS_INLINE); vkCmdSetViewport(cbuf, 0, 1, &vp); vkCmdSetScissor(cbuf, 0, 1, &sc);
            for (uint32_t d = 0; d < D; d++) {
                if (!(d & 7)) vkCmdBindPipeline(cbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[(d >> 3) & 1]);
                seed = seed * 1664525u + 1013904223u; float pc[4] = {(seed >> 8 & 1023) / 512.0f - 1.0f, (seed >> 18 & 1023) / 512.0f - 1.0f, 0.5f, (seed & 255) / 255.0f};
                vkCmdPushConstants(cbuf, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc); vkCmdDraw(cbuf, 3, 1, 0, 0);
            }
            vkCmdEndRenderPass(cbuf);
        }
        vkCmdWriteTimestamp(cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tq, 1);
        CK(vkEndCommandBuffer(cbuf)); rec[r] = now_ms() - t0;
    }
    double *gpu = calloc((size_t)N, sizeof *gpu), *wall = calloc((size_t)N, sizeof *wall);
    for (int i = 0; i < N; i++) {
        double t0 = now_ms(); CK(vkQueueSubmit(q, 1, &si, fence)); CK(vkWaitForFences(dev, 1, &fence, 1, ~0ull)); wall[i] = now_ms() - t0; CK(vkResetFences(dev, 1, &fence));
        uint64_t ts[2]; CK(vkGetQueryPoolResults(dev, tq, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        gpu[i] = (double)(ts[1] - ts[0]) * pp.limits.timestampPeriod / 1e6;
    }
    qsort(rec, (size_t)R, sizeof *rec, cmpd); qsort(gpu, (size_t)N, sizeof *gpu, cmpd); qsort(wall, (size_t)N, sizeof *wall, cmpd);
    printf("RESULT record ms p50 %.3f min %.3f | GPU ms p50 %.3f p10 %.3f p90 %.3f min %.3f | submit+wait ms p50 %.3f\n",
           rec[R / 2], rec[0], gpu[N / 2], gpu[N / 10], gpu[N * 9 / 10], gpu[0], wall[N / 2]);
    return 0;
}
/* The shaders in vkdraws_shaders.h (glslc -O):
   #version 450                                                    | #version 450
   layout(push_constant) uniform PC { vec4 off; } pc;              | layout(push_constant) uniform PC { vec4 off; } pc;
   void main() {                                                   | layout(location = 0) out vec4 o;
       vec2 p[3] = vec2[](vec2(0, 0), vec2(0.03, 0), vec2(0, 0.05)); | void main() { o = vec4(pc.off.w, 0.5, 0.25, 0.5); }
       gl_Position = vec4(pc.off.xy + p[gl_VertexIndex], pc.off.z, 1); }                                                           */
