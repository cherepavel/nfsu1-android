/*
 * nv2a_vk.c -- a Vulkan 1.3 renderer for the pushbuffer executor.
 *
 * The same job as nv2a_gl.c, on Vulkan: registered as the executor's back end
 * (nv2a_backend.h, draw_raw), it turns the method shadow into draws. Built
 * instead of nv2a_gl for the Switch's NVK (mesa-switch, linked statically)
 * and, on Linux, any Vulkan driver (lavapipe runs it headless).
 *
 *   surfaces   one image per colour-surface address (B8G8R8A8, rows top-first
 *              like guest memory), depth per zeta address (as nv2a_gl). All
 *              images live in VK_IMAGE_LAYOUT_GENERAL: a surface is drawn
 *              into, sampled and blitted without layout changes, ordered by
 *              memory barriers between rendering passes.
 *   textures   the GL renderer's cache and decoders; uploaded through the
 *              frame's staging ring. DXT stays compressed (BC1/2/3).
 *   shaders    gl_vsh.c / gl_psh.c in their Vulkan dialect, compiled to
 *              SPIR-V at run time by glslang, cached by what generated them.
 *   pipelines  keyed by the shader pair, blend state, colour mask, whether
 *              there is a depth buffer and the topology class; everything
 *              else (depth, stencil, cull, winding, topology, vertex layout,
 *              viewport) is dynamic state.
 *   uniforms   two std140 blocks per draw in the frame ring, textures as
 *              combined image samplers, all through push descriptors.
 *
 * Two frames in flight. Everything runs on the executor's thread.
 *
 * Runtime switches (the GL renderer's names where they mean the same):
 *   RECOMP_GL_DUMP=<prefix>[,every]  write presented frames as BMP
 *   RECOMP_GL_TRACE=1                shader sources on compile errors
 *   RECOMP_GL_SCALE=<k>              render surfaces at k times the title's
 *                                    resolution, fractions allowed (1.5;
 *                                    0.5..4, default 1)
 *   RECOMP_GL_SCALE_X=<k>            horizontal scale, if not the same
 *   RECOMP_VK_SQUARE=0               widescreen without 4/3 more columns on
 *                                    surfaces without horizontal AA
 *   RECOMP_VK_MIPS=0                 sample level 0 only (no mip chains)
 *   RECOMP_VK_ANISO=<n>              anisotropic filtering of mipmapped
 *                                    textures (default 16; 1 = off)
 *   RECOMP_VK_LOD_BIAS=<b>           mip bias of mipmapped textures
 *                                    (default -0.25: a little sharper)
 *   RECOMP_VK_FXAA=0                 present with a plain blit, no FXAA
 *   RECOMP_VK_FXAA_SUBPIX=<s>        FXAA sub-pixel smoothing 0..1 (0.25)
 *   RECOMP_VK_VALIDATION=1           (Linux) enable the Khronos validation layer
 *   RECOMP_VK_HEADLESS=1             (Linux) no window, no present
 */
#include "../../include/nfsu_log.h"
#include "nv2a_vk.h"
#include "../../include/nfsu_perf.h"
#include "../nv2a_gl/gl_psh.h"
#include "../nv2a_gl/gl_vsh.h"
#include "../kernel/nv2a_backend.h"

#if defined(__SWITCH__)
#include <switch.h>
#define VK_USE_PLATFORM_VI_NN 1
#endif
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include "../platform/android_host.h"
#endif
#include <vulkan/vulkan.h>
#if !defined(__SWITCH__)
#include <SDL.h>
#include <SDL_vulkan.h>
#endif
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#include "texture_decode_pool.h"
#endif
#include <pthread.h>
#ifdef __ANDROID__
#include <unistd.h>

#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);


static int s_state;            /* 0 untried, 1 ready, -1 failed */
static int s_trace;
/* RECOMP_VK_TRACE=<n>: name every step of the first n draws, clears and
 * flips (a crash inside the driver then ends the log at the step). */
static int s_vtrace;
#define VT(...) do { if (s_vtrace > 0) { NFS_LOG_TRACE("graphics", "  [VKT] " __VA_ARGS__); fflush(stderr); } } while (0)
static uint32_t s_frame;
#ifdef __ANDROID__
#include "nv2a_vk_specialization.h"
#endif
/* RECOMP_TEX_CHANGES=1: log every cached texture whose guest bytes changed
 * (re-uploaded). Finds textures a title frees while still drawing them. */
static int s_tex_changes = -1;
static int s_drew_any;
static int fxaa_on(void);
static const uint32_t *s_regs;
static const Nv2aRawBatch *s_batch;

/* Hitch accounting, as in nv2a_gl. */
static int s_hitch_timing = 1;
static uint32_t s_hz_progs, s_hz_texs, s_hz_draws;
static uint64_t s_hz_prog_ns, s_hz_tex_ns, s_hz_tex_bytes;
static uint64_t hz_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Renderer-owned wall timings, also attached to the individual hitch.
 * Vulkan stages measure host work/recording, not GPU execution timestamps. */
static uint64_t s_hz_tex_stage[NFSU_PERF_TEX_WORKER_COPY - NFSU_PERF_TEX_HASH + 1];
static void tex_perf_end(int metric, uint64_t start)
{
    if (!start) return;
    uint64_t now = hz_now();
    uint64_t elapsed = now >= start ? now - start : 0;
    s_hz_tex_stage[metric - NFSU_PERF_TEX_HASH] += elapsed;
    nfsu_perf_add(metric, elapsed);
}

/* ── Device ───────────────────────────────────────────────────────── */

static VkInstance       s_inst;
static VkPhysicalDevice s_pd;
static VkDevice         s_dev;
static VkQueue          s_queue;
static uint32_t         s_qfam;
static VkPhysicalDeviceMemoryProperties s_memprops;
static VkDeviceSize     s_ubo_align = 256;
static uint32_t         s_ubo_range = 16384;
static VkFormat         s_depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;
static int              s_have_bc, s_have_depth_clamp;
/* Opt-in GPU queue timestamps. Intervals include queue bubbles, not just
 * shader occupancy; no extra submit, fence wait or query WAIT bit is used. */
static float s_gpu_period;
static uint32_t s_gpu_bits;
static int s_gpu_profile;
static int s_gpu_cube_profile;

static PFN_vkCmdPushDescriptorSetKHR  p_push_desc;
static PFN_vkCmdSetVertexInputEXT     p_vertex_input;
static PFN_vkCmdBeginRendering        p_begin_rendering;
static PFN_vkCmdEndRendering          p_end_rendering;
static PFN_vkCmdSetCullMode           p_cull_mode;
static PFN_vkCmdSetFrontFace          p_front_face;
static PFN_vkCmdSetPrimitiveTopology  p_topology;
static PFN_vkCmdSetDepthTestEnable    p_depth_test;
static PFN_vkCmdSetDepthWriteEnable   p_depth_write;
static PFN_vkCmdSetDepthCompareOp     p_depth_op;
static PFN_vkCmdSetStencilTestEnable  p_stencil_test;
static PFN_vkCmdSetStencilOp          p_stencil_op;

/* Presentation. */
static VkSurfaceKHR   s_surface;
static VkSwapchainKHR s_swapchain;
#ifdef __ANDROID__
typedef enum AndroidPresentationState {
    ANDROID_PRESENT_READY,
    ANDROID_REBUILD_SWAPCHAIN,
    ANDROID_REBUILD_SURFACE,
    ANDROID_WAIT_SURFACE
} AndroidPresentationState;
static AndroidPresentationState s_android_present;
static AndroidHostWindow s_android_window;
#endif
static VkFormat       s_sc_format;
static VkExtent2D     s_sc_extent;
static VkExtent2D     s_sc_logical_extent;
static uint32_t       s_sc_rotation;
#include "nv2a_vk_prerotation.h"
#ifdef __ANDROID__
static int s_android_prerotate = -1, s_android_prerotate_failed;
#endif
static uint32_t       s_sc_count;
static VkImage        s_sc_images[8];
static VkImageView    s_sc_views[8];
#ifdef __ANDROID__
/* A submit fence does not establish that presentation consumed its wait
 * semaphore. Reacquiring the same swapchain image allows its reuse. */
static VkSemaphore s_sc_rendered[8];
#endif
static int            s_headless;
#if !defined(__SWITCH__)
static SDL_Window    *s_win;
#endif

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < s_memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (s_memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static VkDeviceMemory alloc_mem(VkMemoryRequirements rq, VkMemoryPropertyFlags want)
{
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkDeviceMemory m = VK_NULL_HANDLE;
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, want);
    if (ai.memoryTypeIndex == UINT32_MAX && (want & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, want & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        return VK_NULL_HANDLE;
    if (vkAllocateMemory(s_dev, &ai, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

#include "nv2a_vk_image_pool.h"

/* ── Frames in flight ─────────────────────────────────────────────── */

#define VK_FRAMES 2
#define VK_CBS 8
#define GPU_PASS_LIMIT 64
#include "nv2a_vk_cube_profile.h"
#define RING_BYTES (48u << 20)

typedef struct {
    VkImage image; VkImageView view; VkDeviceMemory mem; VkPipeline pipe;
} Garbage;

typedef struct {
    VkCommandPool   pool;
    VkCommandBuffer cbs[VK_CBS];
    uint32_t        ncb; /* current buffer; the last one is reserved for flip */
    VkFence         fence;
    VkSemaphore     acquired, rendered;
    VkBuffer        ring;
    VkDeviceMemory  ring_mem;
    uint8_t        *ring_ptr;
    VkDeviceSize    ring_off;
    int             submitted;
    VkQueryPool     gpu_queries;
    uint32_t gpu_passes, gpu_barriers, gpu_pass_barriers, gpu_blits;
    uint64_t gpu_draws, gpu_indices;
    uint32_t gpu_depth_passes;
    uint64_t gpu_depth_load_pixels, gpu_depth_store_pixels;
    uint32_t gpu_pass_count;
    int gpu_active_pass;
    VkCubeProfile gpu_cube;
    struct {
        uint32_t target, width, height, clears, depth;
        uint64_t draws, indices, compact_eligible, compact_selected;
        const char *end_reason;
    } gpu_targets[GPU_PASS_LIMIT];
    Garbage        *garbage;
    uint32_t        ngarbage, garbage_cap;
#ifdef __ANDROID__
    VkDescriptorPool descriptors;
    struct AndroidDescriptorCache *descriptor_cache;
    struct AndroidDescriptorReuse *descriptor_reuse;
    VkFramebuffer *framebuffers;
    uint32_t nframebuffers, framebuffer_cap;
#endif
} Frame;

static Frame  s_fr[VK_FRAMES];
static Frame *s_f;             /* the frame being recorded */
static uint32_t s_fi;
static VkCommandBuffer s_cb;   /* s_f->cbs[s_f->ncb] while recording */
static uint32_t s_kick_draws, s_st_kicks;
static uint32_t s_ring_gen; /* invalidates cached uploads when the ring resets */
static uint32_t s_cb_gen;      /* bumped at every vkBeginCommandBuffer */
static int s_dyn_valid;

#ifdef __ANDROID__
static VkDescriptorSetLayout s_dsl, s_pp_dsl;
static int s_android_dynamic_descriptors;
static int s_android_descriptor_reuse;
static int s_android_descriptor_contents;
static void android_descriptor_cache_reset(Frame *frame);
#include "nv2a_vk_android.h"
#include "nv2a_vk_push_descriptors.h"
#include "nv2a_vk_dynamic_descriptors.h"

static int android_descriptor_reuse_requested(void)
{
    char property[PROP_VALUE_MAX] = {0};
    const char *value = getenv("RECOMP_VK_DESCRIPTOR_REUSE");
    if (!value && __system_property_get("debug.nfsu.descriptor_reuse", property) > 0)
        value = property;
    return !value || !*value || !strcmp(value, "1");
}

static int android_descriptor_contents_requested(void)
{
    char property[PROP_VALUE_MAX] = {0};
    const char *value = getenv("RECOMP_VK_DESCRIPTOR_CONTENTS");
    if (!value && __system_property_get("debug.nfsu.descriptor_contents", property) > 0)
        value = property;
    if (value && !strcmp(value, "2")) return 2; /* Count matches, keep original calls. */
    return !value || !*value || !strcmp(value, "1");
}
#endif
static void garbage_add_pipe(VkPipeline pipe);
static void garbage_add(VkImage img, VkImageView view, VkDeviceMemory mem)
{
    Frame *f = s_f;
#ifdef __ANDROID__
    android_framebuffer_retire_view(view, f);
#endif
    if (f->ngarbage == f->garbage_cap) {
        f->garbage_cap = f->garbage_cap ? f->garbage_cap * 2 : 64;
        f->garbage = (Garbage *)realloc(f->garbage, f->garbage_cap * sizeof *f->garbage);
    }
    f->garbage[f->ngarbage].image = img;
    f->garbage[f->ngarbage].view = view;
    f->garbage[f->ngarbage].mem = mem;
    f->garbage[f->ngarbage].pipe = VK_NULL_HANDLE;
    f->ngarbage++;
}

static void garbage_add_pipe(VkPipeline pipe)
{
    garbage_add(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    s_f->garbage[s_f->ngarbage - 1].pipe = pipe;
}

static void garbage_free(Frame *f)
{
    uint32_t i;
#ifdef __ANDROID__
    android_frame_reset(f);
#endif
    for (i = 0; i < f->ngarbage; i++) {
        if (f->garbage[i].view) vkDestroyImageView(s_dev, f->garbage[i].view, NULL);
        if (f->garbage[i].image) vkDestroyImage(s_dev, f->garbage[i].image, NULL);
        if (f->garbage[i].mem) vkFreeMemory(s_dev, f->garbage[i].mem, NULL);
        else if (f->garbage[i].image) pool_release(f->garbage[i].image);
        if (f->garbage[i].pipe) vkDestroyPipeline(s_dev, f->garbage[i].pipe, NULL);
    }
    f->ngarbage = 0;
}

static void gpu_report(Frame *f)
{
    static uint64_t count, last;
    static double game_sum, present_sum, game_max, present_max;
    static uint64_t passes, barriers, pass_barriers, blits, draws, indices;
    static uint64_t depth_passes, depth_load_pixels, depth_store_pixels;
    static uint64_t cube_timed, cube_missing, cube_overflow, cube_faces, cube_mip_blits;
    static double cube_copy_sum, cube_mip_sum;
    static struct {
        uint32_t target, width, height, depth;
        const char *end_reason;
        uint64_t calls, draws, indices, compact_eligible, compact_selected;
        double ms;
    } targets[GPU_PASS_LIMIT];
    static double overflow_ms;
    uint64_t ticks[3];
    if (!f->gpu_queries || vkGetQueryPoolResults(s_dev, f->gpu_queries,
            0, 3, sizeof ticks, ticks, sizeof ticks[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    uint64_t mask = s_gpu_bits >= 64 ? UINT64_MAX : (1ull << s_gpu_bits) - 1;
    double game = ((ticks[1] - ticks[0]) & mask) * (double)s_gpu_period / 1e6;
    double present = ((ticks[2] - ticks[1]) & mask) * (double)s_gpu_period / 1e6;
    game_sum += game;
    present_sum += present;
    if (game > game_max) game_max = game;
    if (present > present_max) present_max = present;
    count++;
    passes += f->gpu_passes;
    barriers += f->gpu_barriers;
    pass_barriers += f->gpu_pass_barriers;
    blits += f->gpu_blits;
    draws += f->gpu_draws;
    indices += f->gpu_indices;
    depth_passes += f->gpu_depth_passes;
    depth_load_pixels += f->gpu_depth_load_pixels;
    depth_store_pixels += f->gpu_depth_store_pixels;
    if (s_gpu_cube_profile) {
        VkCubeProfileTimes times = gpu_cube_profile_read(&f->gpu_cube,
            s_dev, f->gpu_queries, s_gpu_bits, s_gpu_period);
        cube_copy_sum += times.copy_ms;
        cube_mip_sum += times.mip_ms;
        cube_timed += times.timed;
        cube_missing += times.missing;
        cube_overflow += f->gpu_cube.overflow;
        cube_faces += f->gpu_cube.faces;
        cube_mip_blits += f->gpu_cube.mip_blits;
    }
    uint64_t pass_ticks[GPU_PASS_LIMIT * 2];
    if (f->gpu_pass_count && vkGetQueryPoolResults(s_dev, f->gpu_queries,
            3, f->gpu_pass_count * 2, sizeof pass_ticks, pass_ticks,
            sizeof pass_ticks[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (uint32_t i = 0; i < f->gpu_pass_count; i++) {
            const char *reason = f->gpu_targets[i].end_reason;
            if (!reason) reason = "unknown";
            double ms = ((pass_ticks[i * 2 + 1] - pass_ticks[i * 2]) & mask)
                * (double)s_gpu_period / 1e6;
            uint32_t j;
            for (j = 0; j < GPU_PASS_LIMIT; j++) {
                if (!targets[j].calls) {
                    targets[j].target = f->gpu_targets[i].target;
                    targets[j].width = f->gpu_targets[i].width;
                    targets[j].height = f->gpu_targets[i].height;
                    targets[j].depth = f->gpu_targets[i].depth;
                    targets[j].end_reason = reason;
                    break;
                }
                if (targets[j].target == f->gpu_targets[i].target
                    && targets[j].width == f->gpu_targets[i].width
                    && targets[j].height == f->gpu_targets[i].height
                    && targets[j].depth == f->gpu_targets[i].depth
                    && !strcmp(targets[j].end_reason, reason)) break;
            }
            if (j == GPU_PASS_LIMIT) overflow_ms += ms;
            else {
                targets[j].calls++;
                targets[j].ms += ms;
                targets[j].draws += f->gpu_targets[i].draws;
                targets[j].indices += f->gpu_targets[i].indices;
                targets[j].compact_eligible += f->gpu_targets[i].compact_eligible;
                targets[j].compact_selected += f->gpu_targets[i].compact_selected;
            }
        }
    }
    uint64_t now = hz_now();
    if (!last) last = now;
    if (now - last >= 5000000000ull) {
        NFS_LOG_INFO("performance", "[GPU5] frames=%llu game_ms=%.3f game_max_ms=%.3f present_ms=%.3f present_max_ms=%.3f passes=%.1f full_barriers=%.1f blits=%.1f pass_barriers=%.1f guest_draws=%.1f guest_indices=%.0f depth_passes=%.1f depth_load_mpix=%.3f depth_store_mpix=%.3f\n",
            (unsigned long long)count, game_sum / count, game_max,
            present_sum / count, present_max, (double)passes / count,
            (double)barriers / count, (double)blits / count, (double)pass_barriers / count,
            (double)draws / count, (double)indices / count,
            (double)depth_passes / count, (double)depth_load_pixels / count / 1e6,
            (double)depth_store_pixels / count / 1e6);
        if (s_gpu_cube_profile)
            NFS_LOG_INFO("performance", "[GPUCUBE] frames=%llu builds_per_frame=%.3f timed_per_frame=%.3f copy_ms=%.3f mip_ms=%.3f total_ms=%.3f faces_per_frame=%.1f mip_blits_per_frame=%.1f missing=%llu overflow=%llu\n",
                (unsigned long long)count,
                (double)(cube_timed + cube_missing + cube_overflow) / count,
                (double)cube_timed / count, cube_copy_sum / count, cube_mip_sum / count,
                (cube_copy_sum + cube_mip_sum) / count, (double)cube_faces / count,
                (double)cube_mip_blits / count,
                (unsigned long long)cube_missing, (unsigned long long)cube_overflow);
        for (unsigned rank = 0; rank < 10; rank++) {
            unsigned best = GPU_PASS_LIMIT;
            for (unsigned j = 0; j < GPU_PASS_LIMIT; j++)
                if (targets[j].calls && (best == GPU_PASS_LIMIT || targets[j].ms > targets[best].ms)) best = j;
            if (best == GPU_PASS_LIMIT) break;
            NFS_LOG_INFO("performance", "[GPUPASS] rank=%u target=%08X size=%ux%u end=%s ms_per_frame=%.3f calls_per_frame=%.1f draws_per_frame=%.1f indices_per_frame=%.0f compact_eligible_per_frame=%.1f compact_selected_per_frame=%.1f depth=%u\n",
                rank + 1, targets[best].target, targets[best].width, targets[best].height,
                targets[best].end_reason,
                targets[best].ms / count, (double)targets[best].calls / count,
                (double)targets[best].draws / count, (double)targets[best].indices / count,
                (double)targets[best].compact_eligible / count, (double)targets[best].compact_selected / count,
                targets[best].depth);
            targets[best].calls = 0;
        }
        if (overflow_ms > 0)
            NFS_LOG_INFO("performance", "[GPUPASS] overflow_ms_per_frame=%.3f\n", overflow_ms / count);
        memset(targets, 0, sizeof targets);
        overflow_ms = 0;
        count = passes = barriers = pass_barriers = blits = draws = indices = 0;
        depth_passes = depth_load_pixels = depth_store_pixels = 0;
        cube_timed = cube_missing = cube_overflow = cube_faces = cube_mip_blits = 0;
        cube_copy_sum = cube_mip_sum = 0;
        game_sum = present_sum = game_max = present_max = 0;
        last = now;
    }
}

static void frame_begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    s_f = &s_fr[s_fi];
    if (s_f->submitted) {
        uint64_t perf_fence = nfsu_perf_begin();
        vkWaitForFences(s_dev, 1, &s_f->fence, VK_TRUE, UINT64_MAX);
        nfsu_perf_end(NFSU_PERF_VK_FENCE, perf_fence);
        gpu_report(s_f);
        vkResetFences(s_dev, 1, &s_f->fence);
        s_f->submitted = 0;
    }
    s_f->gpu_passes = s_f->gpu_barriers = s_f->gpu_pass_barriers = s_f->gpu_blits = 0;
    s_f->gpu_draws = s_f->gpu_indices = 0;
    s_f->gpu_depth_passes = 0;
    s_f->gpu_depth_load_pixels = s_f->gpu_depth_store_pixels = 0;
    s_f->gpu_pass_count = 0;
    s_f->gpu_active_pass = -1;
    gpu_cube_profile_reset(&s_f->gpu_cube);
    garbage_free(s_f);
    s_f->ring_off = 0;
    s_ring_gen++;
    vkResetCommandPool(s_dev, s_f->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    s_f->ncb = 0;
    s_cb = s_f->cbs[0];
    vkBeginCommandBuffer(s_cb, &bi);
    if (s_f->gpu_queries) {
        vkCmdResetQueryPool(s_cb, s_f->gpu_queries, 0,
            gpu_timestamp_query_count(s_gpu_profile, s_gpu_cube_profile));
        vkCmdWriteTimestamp(s_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_f->gpu_queries, 0);
    }
    s_cb_gen++;
    s_dyn_valid = 0;
    s_kick_draws = 0;
}

/* Space in this frame's ring: returns the offset, *ptr the mapping. */
static void flush_frame_wait(void);
static VkDeviceSize ring_alloc(VkDeviceSize size, VkDeviceSize align, void **ptr)
{
    VkDeviceSize at = (s_f->ring_off + align - 1) & ~(align - 1);
    if (at + size > RING_BYTES) {
        /* A frame larger than the ring: finish what is recorded, wait for
         * it, and start over in the same ring. Slow, but only in extremes. */
        static int warned;
        if (!warned++)
            NFS_LOG_DEBUG("graphics", "  [VK] " "frame ring (%u MB) full: flushing mid-frame\n", RING_BYTES >> 20);
        flush_frame_wait();
        at = 0;
        if (size > RING_BYTES) {
            *ptr = NULL;
            return 0;
        }
    }
    s_f->ring_off = at + size;
    *ptr = s_f->ring_ptr + at;
    return at;
}

/* ── Rendering passes and barriers ────────────────────────────────── */

/* w, h are the surface in the title's pixels (anti-aliasing included) --
 * what the shaders, clip rectangles and texture lookups work in. pw, ph are
 * the image: w, h times the render scale. */
typedef struct {
    uint32_t va, w, h, pw, ph;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    uint32_t used;
    uint32_t aa_sx, aa_sy;
    int dirty;                 /* written since the last barrier */
    uint32_t gen;              /* bumped by every draw and clear into it */
    uint32_t screen_seen, screen_frame; /* selected as flip output recently */
    int clear_pending;
    VkClearColorValue clear_value;
} VkSurf;

typedef struct {
    uint32_t va, pw, ph;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    uint32_t used;
    int clear_pending;
    VkClearDepthStencilValue clear_value;
} VkDepthBuf;

#define VK_MAX_SURF 32
#define VK_MAX_DEPTH 16

/* RECOMP_GL_SCALE, as in nv2a_gl: only the pixels behind a surface grow, so
 * the viewport, clear rectangles, read-backs and the present blit scale and
 * nothing else does. Capped per surface by the device's image limits.
 * Horizontal: s_scale times s_xratio, 1 unless RECOMP_GL_SCALE_X sets the
 * horizontal scale outright (a game option's rescale keeps the ratio).
 * s_square: widescreen shows the title's 640x480 at 16:9, so surfaces
 * without horizontal AA get 4/3 more columns -- square pixels (races: 1.5x
 * -> 1280x720). The front end's 1280x480 (aa 2x1) is wide enough already.
 * RECOMP_VK_SQUARE=0 off; RECOMP_GL_SCALE_X overrides it. */
static double   s_scale = 1.0, s_scale_x = 1.0, s_xratio = 1.0;
static int      s_square, s_square_env;

/* Picture options set at run time (NFSU2: Options -> Video), read by the
 * renderer: FXAA on/off (at every present), anisotropic level 1..16 (per
 * sampler key, capped by RECOMP_VK_ANISO and the device) and square pixels
 * on/off (at the next flip, like nv2a_vk_scale_pct). The env switches
 * (RECOMP_VK_FXAA=0, RECOMP_VK_SQUARE=0, ...) still force them off. */
volatile int nv2a_vk_fxaa = 1;
volatile int nv2a_vk_aniso = 16;
volatile int nv2a_vk_square = 1;
static uint32_t s_max_size = 4096;

/* Render scale asked for at run time, in percent (a game option: NFSU2's
 * Options -> Video); 0 = none, keep RECOMP_GL_SCALE. Applied at the next
 * flip (rescale_surfaces). */
volatile int nv2a_vk_scale_pct;

/* The stored size of a w x h surface at the current scale, capped per axis
 * by the device's image limits. */
static void stored_size(uint32_t w, uint32_t h, uint32_t aa_sx, uint32_t *pw, uint32_t *ph)
{
    double kx = s_scale_x * (s_square && aa_sx <= 1 ? 4.0 / 3.0 : 1.0), ky = s_scale;
    if (w * kx > (double)s_max_size)
        kx = (double)s_max_size / w;
    if (h * ky > (double)s_max_size)
        ky = (double)s_max_size / h;
    *pw = (uint32_t)(w * kx + 0.5); *ph = (uint32_t)(h * ky + 0.5);
    if (!*pw) *pw = 1;
    if (!*ph) *ph = 1;
}

/* v title pixels of a surface l wide, in the p stored pixels behind it. */
static uint32_t to_stored(uint32_t v, uint32_t p, uint32_t l)
{
    return (uint32_t)(((uint64_t)v * p + l / 2) / l);
}
static VkSurf     s_surf[VK_MAX_SURF];
static VkDepthBuf s_depth[VK_MAX_DEPTH];
static VkSurf    *s_last;

static int         s_in_render;
static VkSurf     *s_rt;
static VkDepthBuf *s_rt_depth;
static VkRect2D    s_sc_cur;            /* scissor set in this pass */
static void pend_flush(void);

#ifdef __ANDROID__
static int s_reflection_instance_mode, s_main_instance_mode;
static void scene_instance_poll(void);
#include "nv2a_vk_unused_depth.h"
#include "nv2a_vk_draw_audit.h"
#endif
#include "nv2a_vk_barrier.h"

static void end_rendering_at(const char *reason)
{
    if (s_in_render) {
#ifdef __ANDROID__
        if (s_reflection_instance_mode == 1 || s_main_instance_mode == 1) pend_flush();
        if (s_draw_audit) s_draw_audit_span++;
#endif
        p_end_rendering(s_cb);
        if (s_f->gpu_queries && s_f->gpu_active_pass >= 0) {
            s_f->gpu_targets[s_f->gpu_active_pass].end_reason = reason;
            vkCmdWriteTimestamp(s_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                s_f->gpu_queries, 4 + (uint32_t)s_f->gpu_active_pass * 2);
            s_f->gpu_active_pass = -1;
        }
        s_in_render = 0;
    }
}
#define end_rendering() end_rendering_at(__func__)

static void set_viewport(uint32_t pw, uint32_t ph)
{
    VkViewport vp = { 0, 0, (float)pw, (float)ph, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { pw, ph } };
    vkCmdSetViewport(s_cb, 0, 1, &vp);
    vkCmdSetScissor(s_cb, 0, 1, &sc);
    s_sc_cur = sc;
}

/* SET_SURFACE_CLIP as the scissor, in s's stored pixels. NFSU2's split
 * screen draws each player's world with the clip set to that player's
 * half; the vertex programs place it there but do not stop at the edge.
 * Same as nv2a_gl.c (and xemu). Call inside the pass (begin_rendering
 * resets it to the whole surface). */
static void set_surface_scissor(const uint32_t *r, const VkSurf *s)
{
    uint32_t x0 = (r[0x200 / 4] & 0xFFFF) * s->aa_sx, x1 = x0 + (r[0x200 / 4] >> 16) * s->aa_sx;
    uint32_t y0 = (r[0x204 / 4] & 0xFFFF) * s->aa_sy, y1 = y0 + (r[0x204 / 4] >> 16) * s->aa_sy;
    VkRect2D sc = { { 0, 0 }, { s->pw, s->ph } };

    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x1 > x0 && y1 > y0) {
        sc.offset.x = (int32_t)to_stored(x0, s->pw, s->w);
        sc.offset.y = (int32_t)to_stored(y0, s->ph, s->h);
        sc.extent.width = to_stored(x1, s->pw, s->w) - (uint32_t)sc.offset.x;
        sc.extent.height = to_stored(y1, s->ph, s->h) - (uint32_t)sc.offset.y;
    }
    if (memcmp(&sc, &s_sc_cur, sizeof sc)) {
        vkCmdSetScissor(s_cb, 0, 1, &sc);
        s_sc_cur = sc;
    }
}

#include "nv2a_vk_render_pass.h"

/* An image in GENERAL layout, from UNDEFINED; recorded outside rendering. */
static void image_to_general(VkImage img, VkImageAspectFlags aspect)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    end_rendering();
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* layers: 1 = a 2D image, 6 = a cube map (cube view); levels: mip levels. */
static int make_image_ml(uint32_t w, uint32_t h, uint32_t layers, uint32_t levels, VkFormat fmt,
                         VkImageUsageFlags usage, VkImageAspectFlags aspect,
                         VkImage *img, VkImageView *view, VkDeviceMemory *mem)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements rq;

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    if (layers == 6)
        ci.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &ci, NULL, img) != VK_SUCCESS)
        return 0;
    /* Vulkan 1.1: a driver may require or prefer a dedicated allocation. */
    VkMemoryDedicatedRequirements dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 requirements = { VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
    VkImageMemoryRequirementsInfo2 query = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2 };
    query.image = *img;
    requirements.pNext = &dedicated;
    vkGetImageMemoryRequirements2(s_dev, &query, &requirements);
    rq = requirements.memoryRequirements;
    *mem = VK_NULL_HANDLE;
    int standalone = dedicated.requiresDedicatedAllocation || dedicated.prefersDedicatedAllocation;
    if (standalone || !pool_bind(*img, &rq)) {
        VkMemoryDedicatedAllocateInfo image_alloc = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
        VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        image_alloc.image = *img;
        allocate.pNext = standalone ? &image_alloc : NULL;
        allocate.allocationSize = rq.size;
        allocate.memoryTypeIndex = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex != UINT32_MAX
            && vkAllocateMemory(s_dev, &allocate, NULL, mem) != VK_SUCCESS)
            *mem = VK_NULL_HANDLE;
        if (!*mem || vkBindImageMemory(s_dev, *img, *mem, 0) != VK_SUCCESS) {
            vkDestroyImage(s_dev, *img, NULL);
            if (*mem) vkFreeMemory(s_dev, *mem, NULL);
            *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
            return 0;
        }
        s_pool_fallbacks++;
    }
    vi.image = *img;
    vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = layers;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (vkCreateImageView(s_dev, &vi, NULL, view) != VK_SUCCESS) {
        vkDestroyImage(s_dev, *img, NULL);
        if (*mem) vkFreeMemory(s_dev, *mem, NULL);
        else pool_release(*img);
        *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
        return 0;
    }
    image_to_general(*img, aspect);
    return 1;
}

static int make_image_n(uint32_t w, uint32_t h, uint32_t layers, VkFormat fmt,
                        VkImageUsageFlags usage, VkImageAspectFlags aspect,
                        VkImage *img, VkImageView *view, VkDeviceMemory *mem)
{
    return make_image_ml(w, h, layers, 1, fmt, usage, aspect, img, view, mem);
}

static int make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, VkImage *img, VkImageView *view,
                      VkDeviceMemory *mem)
{
    return make_image_n(w, h, 1, fmt, usage, aspect, img, view, mem);
}

/* ── Surfaces ─────────────────────────────────────────────────────── */

static void native_ui_drop(VkSurf *s);
static void native_ui_restore(VkSurf *s, int discard);

static VkSurf *surf_find(uint32_t va)
{
    int i;
    for (i = 0; i < VK_MAX_SURF; i++)
        if (s_surf[i].image && s_surf[i].va == va)
            return &s_surf[i];
    return NULL;
}

static void clear_image_color(VkImage img, float r, float g, float b, float a)
{
    VkClearColorValue c = { { r, g, b, a } };
    VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                   VK_REMAINING_ARRAY_LAYERS };
    end_rendering();
    vkCmdClearColorImage(s_cb, img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rg);
}

static VkSurf *surf_get(uint32_t va, uint32_t w, uint32_t h, uint32_t aa_sx, uint32_t aa_sy)
{
    VkSurf *s = surf_find(va), *victim = NULL;
    int i;

    /* h is the surface clip, not the allocation (NFSU2's split screen clips
     * the back buffer to each player's half): keep the surface while the
     * clip fits, grow it when it does not. Same as nv2a_gl.c. */
    if (s && s->w == w && s->h >= h) {
        s->used = s_frame;
        return s;
    }
    if (s && s->w == w && s->h > h)
        h = s->h;
    if (!s) {
        for (i = 0; i < VK_MAX_SURF; i++) {
            if (!s_surf[i].image) { victim = &s_surf[i]; break; }
            if (!victim || s_surf[i].used < victim->used) victim = &s_surf[i];
        }
        s = victim;
    }
    if (s->image) {
        if (s_rt == s) end_rendering(), s_rt = NULL;
        if (s_last == s) s_last = NULL;
        native_ui_drop(s);
        garbage_add(s->image, s->view, s->mem);
    }
    memset(s, 0, sizeof *s);
    s->va = va; s->w = w; s->h = h; s->used = s_frame;
    s->aa_sx = aa_sx; s->aa_sy = aa_sy;
    stored_size(w, h, aa_sx, &s->pw, &s->ph);
    if (!make_image(s->pw, s->ph, VK_FORMAT_B8G8R8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &s->image, &s->view, &s->mem)) {
        NFS_LOG_ERROR("graphics", "  [VK] " "surface 0x%08X %ux%u: image creation failed\n", va, w, h);
        memset(s, 0, sizeof *s);
        return NULL;
    }
    clear_image_color(s->image, 0, 0, 0, 1);
    if (s_trace)
        NFS_LOG_DEBUG("graphics", "  [VK] " "surface 0x%08X %ux%u (aa %ux%u, stored %ux%u)\n", va, w, h, aa_sx, aa_sy,
             s->pw, s->ph);
    return s;
}

/* A new render scale (nv2a_vk_scale_pct), at a flip, outside rendering:
 * every surface is rebuilt at its new stored size with its pixels scaled
 * over -- render targets the title keeps across frames (glow accumulators,
 * reflection faces, the frame being presented) do not go black -- and the
 * depth buffers are dropped; depth_get makes new ones on the next draw. */
static void rescale_surfaces(double k)
{
    int i, copied = 0;

    s_scale = k;
    s_scale_x = k * s_xratio;
    NFS_LOG_DEBUG("graphics", "  [VK] rendering at %g x %g%s\n", s_scale_x, k,
            s_square ? ", square pixels" : "");
    for (i = 0; i < VK_MAX_SURF; i++) {
        VkSurf *s = &s_surf[i];
        VkImage img; VkImageView view; VkDeviceMemory mem;
        VkImageBlit bl;
        uint32_t pw, ph;
        if (!s->image)
            continue;
        native_ui_restore(s, 0);
        color_ready(s);
        stored_size(s->w, s->h, s->aa_sx, &pw, &ph);
        if (pw == s->pw && ph == s->ph)
            continue;
        if (!make_image(pw, ph, VK_FORMAT_B8G8R8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, &img, &view, &mem)) {
            NFS_LOG_ERROR("graphics", "  [VK] " "surface 0x%08X %ux%u: image creation failed\n", s->va, pw, ph);
            continue;
        }
        if (!copied) {
            barrier_all();
            copied = 1;
        }
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.layerCount = 1;
        bl.srcOffsets[1].x = (int32_t)s->pw;
        bl.srcOffsets[1].y = (int32_t)s->ph;
        bl.srcOffsets[1].z = 1;
        bl.dstSubresource = bl.srcSubresource;
        bl.dstOffsets[1].x = (int32_t)pw;
        bl.dstOffsets[1].y = (int32_t)ph;
        bl.dstOffsets[1].z = 1;
        if (s_f->gpu_queries) s_f->gpu_blits++;
        vkCmdBlitImage(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        garbage_add(s->image, s->view, s->mem);
        s->image = img; s->view = view; s->mem = mem;
        s->pw = pw; s->ph = ph;
        s->gen++;                       /* cube maps built from it refill */
    }
    for (i = 0; i < VK_MAX_DEPTH; i++)
        if (s_depth[i].image) {
            garbage_add(s_depth[i].image, s_depth[i].view, s_depth[i].mem);
            memset(&s_depth[i], 0, sizeof s_depth[i]);
        }
    if (copied)
        barrier_all();
}

static VkDepthBuf *depth_get(uint32_t va, uint32_t pw, uint32_t ph)
{
    VkDepthBuf *d, *victim = NULL;
    int i;

    for (i = 0; i < VK_MAX_DEPTH; i++) {
        if (s_depth[i].image && s_depth[i].va == va && s_depth[i].pw == pw && s_depth[i].ph == ph) {
            s_depth[i].used = s_frame;
            return &s_depth[i];
        }
        if (!victim || (victim->image && (!s_depth[i].image || s_depth[i].used < victim->used)))
            victim = &s_depth[i];
    }
    d = victim;
    if (d->image) {
        if (s_rt_depth == d) end_rendering(), s_rt = NULL, s_rt_depth = NULL;
        garbage_add(d->image, d->view, d->mem);
    }
    memset(d, 0, sizeof *d);
    d->va = va; d->pw = pw; d->ph = ph; d->used = s_frame;
    if (!make_image(pw, ph, s_depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                    &d->image, &d->view, &d->mem)) {
        NFS_LOG_ERROR("graphics", "  [VK] " "depth 0x%08X %ux%u: image creation failed\n", va, pw, ph);
        memset(d, 0, sizeof *d);
        return NULL;
    }
    {
        VkClearDepthStencilValue z = { 1.0f, 0 };
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(s_cb, d->image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    }
    if (s_trace)
        NFS_LOG_DEBUG("graphics", "  [VK] " "depth 0x%08X %ux%u\n", va, pw, ph);
    return d;
}

#include "nv2a_vk_ui_native.h"

/* The target of a draw or clear: surface (created on first use) and the
 * depth buffer of its zeta address. */
static VkSurf *target(const Nv2aSurface *sf, uint32_t zeta_va, VkDepthBuf **dout,
                      int ui_draw, uint32_t clear_flags)
{
    uint32_t bpp = sf->bytes_per_pixel ? sf->bytes_per_pixel : 4;
    uint32_t w = sf->pitch ? sf->pitch / bpp : sf->width;
    uint32_t h = sf->clip_y + sf->height;   /* the clip need not start at 0 */
    VkSurf *s;

    *dout = NULL;
    if (w < sf->clip_x + sf->width) w = sf->clip_x + sf->width;
    if (!w || !h || !sf->color_va || w > 4096 || h > 4096)
        return NULL;
    s = surf_get(sf->color_va, w, h, sf->aa_sx ? sf->aa_sx : 1, sf->aa_sy ? sf->aa_sy : 1);
    if (s) native_ui_select(s, ui_draw, clear_flags);
    if (s && zeta_va && !s_native_ui[s - s_surf].active)
        *dout = depth_get(zeta_va, s->pw, s->ph);
    if (s)
        s_last = s;
    return s;
}

/* ── Textures ─────────────────────────────────────────────────────── */

#include "nv2a_vk_texture_hash.h"
typedef struct {
    uint32_t va, color, w, h, pitch, hash, bytes;
    uint32_t face;              /* cube map: bytes per face; 0 = 2D */
    uint32_t levels;            /* mip levels in the image */
    VkImage image; VkImageView view; VkDeviceMemory mem;
    VkFormat fmt;
    uint32_t used, checked;
#ifdef __ANDROID__
    VkTextureHashSnapshot *snapshot;
#endif
} VkTex;

/* RECOMP_VK_MIPS=0: level 0 only (the old look). RECOMP_VK_ANISO=<n>:
 * anisotropic filtering of mipmapped textures, 1 = off (default 16, capped
 * by the device). RECOMP_VK_LOD_BIAS: their mip bias. */
static int   s_mips = 1;
static float s_aniso = 16.0f, s_lod_bias = -0.25f;

#define VK_MAX_TEX 1024
#define TEX_BUCKETS 2048
static VkTex    s_tex[VK_MAX_TEX];
static uint16_t s_tex_head[TEX_BUCKETS], s_tex_next[VK_MAX_TEX];
static uint64_t s_tex_bytes;
static uint32_t s_palette_reg, s_palette_va;
static VkImage  s_dummy_img;
static VkImageView s_dummy_view;
static VkDeviceMemory s_dummy_mem;
/* A transparent black cube, for a cube map stage with nothing to sample. */
static VkImage  s_dummy_cube_img;
static VkImageView s_dummy_cube_view;
static VkDeviceMemory s_dummy_cube_mem;

#ifdef __ANDROID__
static int s_texture_snapshot_mode = -1;
static uint32_t s_texture_snapshot_live;
static struct { uint64_t checks, hits, captures, allocations, oom, skipped; } s_texture_snapshot_stats;
static VkTextureHashSnapshot s_texture_snapshot_pending;

static int texture_snapshot_enabled(void)
{
    if (s_texture_snapshot_mode < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_TEXTURE_SAMPLES");
        if (!value && __system_property_get("debug.nfsu.tex_samples", property) > 0)
            value = property;
        s_texture_snapshot_mode = !value || !*value || !strcmp(value, "1");
        NFS_LOG_INFO("graphics", "[VKTEXS] enabled=%d bytes_per_entry=%zu (startup only)\n",
            s_texture_snapshot_mode, sizeof(VkTextureHashSnapshot));
    }
    return s_texture_snapshot_mode;
}

static void texture_snapshot_store(VkTex *t)
{
    if (!t->snapshot) {
        t->snapshot = malloc(sizeof *t->snapshot);
        if (!t->snapshot) { s_texture_snapshot_stats.oom++; return; }
        s_texture_snapshot_live++;
        s_texture_snapshot_stats.allocations++;
    }
    memcpy(t->snapshot, &s_texture_snapshot_pending, sizeof *t->snapshot);
}
#endif

uint64_t nv2a_gl_texture_bytes(void) { return s_tex_bytes; }
uint32_t nv2a_gl_frame_count(void) { return s_frame; }

static uint32_t tex_bucket(uint32_t va, uint32_t color, uint32_t w, uint32_t h)
{
    uint32_t k = va ^ (color << 24) ^ (w << 12) ^ (h << 4);
    k ^= k >> 15; k *= 0x2C1B3C6Du; k ^= k >> 12;
    return k & (TEX_BUCKETS - 1);
}
static void tex_index_add(VkTex *t)
{
    uint32_t b = tex_bucket(t->va, t->color, t->w, t->h);
    uint16_t i = (uint16_t)(t - s_tex);
    s_tex_next[i] = s_tex_head[b];
    s_tex_head[b] = (uint16_t)(i + 1);
}
static void tex_index_del(VkTex *t)
{
    uint16_t *at = &s_tex_head[tex_bucket(t->va, t->color, t->w, t->h)];
    uint16_t i = (uint16_t)(t - s_tex);
    while (*at) {
        if (*at == i + 1) { *at = s_tex_next[i]; return; }
        at = &s_tex_next[*at - 1];
    }
}

static int tex_size_from_format(uint32_t color)
{
    if (color >= 0x0C && color <= 0x0F)
        return 1;
    switch (color) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x1B: case 0x1C: case 0x1D:
    case 0x1E: case 0x1F: case 0x20: case 0x24: case 0x25: case 0x26:
    case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x40: case 0x41: case 0x43: case 0x44:
    case 0x45: case 0x46:
        return 0;
    default:
        return 1;
    }
}

static uint32_t bytes_hash(uint32_t va, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint32_t h = 2166136261u ^ bytes, step, i;
    if (!bytes)
        return h;
    step = bytes / 256;
    if (step < 4) step = 4;
    step &= ~3u;
    for (i = 0; i + 4 <= bytes; i += step) {
        uint32_t w;
        memcpy(&w, mem + i, 4);
        h = (h ^ w) * 16777619u;
    }
    return (h ^ nv2a_vk_texture_hash_tail(mem, bytes)) * 16777619u;
}

static uint32_t tex_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    if (color == 0x0C) return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (color == 0x0E || color == 0x0F) return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    if (pitch) return pitch * h;
    return w * h * 4;
}

static uint32_t indexed_palette_entries(void)
{
    if (!(s_palette_reg & ~0x3Fu))
        return 0;
    return 256u >> ((s_palette_reg >> 2) & 3);
}

static uint32_t swizzle_index(uint32_t u, uint32_t v, uint32_t w, uint32_t h)
{
    uint32_t out = 0, bit = 0, mw = w - 1, mh = h - 1, m;
    for (m = 1; mw >= m || mh >= m; m <<= 1) {
        if (mw >= m) { if (u & m) out |= 1u << bit; bit++; }
        if (mh >= m) { if (v & m) out |= 1u << bit; bit++; }
    }
    return out;
}

/* The swizzle splits into an x part and a y part (their bits never share a
 * position), so a whole image needs two small tables instead of a bit loop
 * per texel: index(u, v) = s_swz_x[u] | s_swz_y[v]. */
static uint32_t s_swz_x[4096], s_swz_y[4096], s_swz_w, s_swz_h;

static void swizzle_tables(uint32_t w, uint32_t h)
{
    uint32_t i;
    if (w == s_swz_w && h == s_swz_h)
        return;
    for (i = 0; i < w; i++) s_swz_x[i] = swizzle_index(i, 0, w, h);
    for (i = 0; i < h; i++) s_swz_y[i] = swizzle_index(0, i, w, h);
    s_swz_w = w;
    s_swz_h = h;
}

#ifdef __ANDROID__
#include "nv2a_vk_indexed.h"
static struct {
    uint64_t calls, tiled, scalar, invalid, tiled_pixels, scalar_pixels;
} s_indexed_stats;

static int indexed_tiles_enabled(void)
{
    static int mode = -1;
    if (mode < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_INDEXED_TILES");
        if (!value && __system_property_get("debug.nfsu.indexed_tiles", property) > 0)
            value = property;
        mode = !value || !*value || !strcmp(value, "1");
        NFS_LOG_INFO("graphics", "[VKP8] tiles=%d neon=%d max_dimension=512 (startup only)\n",
            mode, NV2A_VK_INDEXED_NEON);
    }
    return mode;
}
#endif

static int decode_indexed(uint32_t va, uint32_t w, uint32_t h, uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t entries = indexed_palette_entries();
    const uint8_t *idx = mem + va;
    uint32_t x, y;
    uint32_t pal[256];
#ifdef __ANDROID__
    int tiles = indexed_tiles_enabled();
    if (tiles) s_indexed_stats.calls++;
#endif
    if (!entries) {
#ifdef __ANDROID__
        if (tiles) s_indexed_stats.invalid++;
#endif
        return 0;
    }
    memcpy(pal, mem + s_palette_va, entries * 4);
    for (x = entries; x < 256; x++)
        pal[x] = pal[0];                     /* past the end reads entry 0 */
    swizzle_tables(w, h);
#ifdef __ANDROID__
    if (tiles && nv2a_vk_indexed_tiles(idx, w, h, pal, s_swz_x, s_swz_y, out)) {
        s_indexed_stats.tiled++;
        s_indexed_stats.tiled_pixels += (uint64_t)w * h;
        return 1;
    }
    if (tiles) {
        s_indexed_stats.scalar++;
        s_indexed_stats.scalar_pixels += (uint64_t)w * h;
    }
#endif
    for (y = 0; y < h; y++) {
        const uint8_t *row = idx + s_swz_y[y];
        uint32_t *o = out + (size_t)y * w;
        for (x = 0; x < w; x++)
            o[x] = pal[row[s_swz_x[x]]];
    }
    return 1;
}

static void tex_free(VkTex *t)
{
#ifdef __ANDROID__
    if (t->snapshot) {
        free(t->snapshot);
        s_texture_snapshot_live--;
    }
#endif
    garbage_add(t->image, t->view, t->mem);
    s_tex_bytes -= t->bytes;
    tex_index_del(t);
    memset(t, 0, sizeof *t);
}

static void tex_account(VkTex *t, uint32_t bytes)
{
    static uint64_t budget;
    s_hz_texs++;
    s_hz_tex_bytes += bytes;
    if (!budget) {
        const char *e = getenv("RECOMP_GL_TEX_MB");
        budget = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 256) << 20;
    }
    s_tex_bytes += (uint64_t)bytes - t->bytes;
    t->bytes = bytes;
    while (s_tex_bytes > budget) {
        VkTex *lru = NULL;
        uint32_t i;
        for (i = 0; i < VK_MAX_TEX; i++) {
            VkTex *c = &s_tex[i];
            if (c->image && c != t && c->used != s_frame && (!lru || c->used < lru->used))
                lru = c;
        }
        if (!lru)
            break;
        tex_free(lru);
    }
}

/* Copy the image's texels, already in the ring at `at` (row length
 * `row_texels`, 0 = tight), into mip level `level` of layer `layer`. */
static void tex_copy_from_ring(VkTex *t, VkDeviceSize at, uint32_t row_texels,
                               uint32_t layer, uint32_t level)
{
    VkBufferImageCopy rg;
    uint64_t perf_upload = nfsu_perf_begin();

    end_rendering();
    if (!level)
        barrier_all();
    memset(&rg, 0, sizeof rg);
    rg.bufferOffset = at;
    rg.bufferRowLength = row_texels;
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rg.imageSubresource.mipLevel = level;
    rg.imageSubresource.baseArrayLayer = layer;
    rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = t->w >> level ? t->w >> level : 1;
    rg.imageExtent.height = t->h >> level ? t->h >> level : 1;
    rg.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cb, s_f->ring, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    tex_perf_end(NFSU_PERF_TEX_UPLOAD, perf_upload);
}

/* Copy `bytes` at `src` (row length `row_texels`, 0 = tight) into the image. */
static void tex_upload(VkTex *t, const void *src, uint32_t bytes, uint32_t row_texels,
                       uint32_t layer, uint32_t level)
{
    void *dst;
    uint64_t perf_staging = nfsu_perf_begin();
    VkDeviceSize at = ring_alloc(bytes, 16, &dst);
    tex_perf_end(NFSU_PERF_TEX_STAGING, perf_staging);

    if (!dst)
        return;
    uint64_t perf_upload = nfsu_perf_begin();
    memcpy(dst, src, bytes);
    tex_perf_end(NFSU_PERF_TEX_UPLOAD, perf_upload);
    tex_copy_from_ring(t, at, row_texels, layer, level);
}

/* Mip levels 1.. of every layer from level 0, by GPU blits (decoded
 * textures: building them costs no CPU, unlike decoding the title's). */
static void gen_mips(VkImage img, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    uint32_t l;

    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    for (l = 1; l < levels; l++) {
        VkImageBlit bl;
        vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.mipLevel = l - 1;
        bl.srcSubresource.layerCount = layers;
        bl.srcOffsets[1].x = (int32_t)w;
        bl.srcOffsets[1].y = (int32_t)h;
        bl.srcOffsets[1].z = 1;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
        bl.dstSubresource = bl.srcSubresource;
        bl.dstSubresource.mipLevel = l;
        bl.dstOffsets[1].x = (int32_t)w;
        bl.dstOffsets[1].y = (int32_t)h;
        bl.dstOffsets[1].z = 1;
        if (s_f->gpu_queries) s_f->gpu_blits++;
        vkCmdBlitImage(s_cb, img, VK_IMAGE_LAYOUT_GENERAL, img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    }
}

static uint32_t full_levels(uint32_t w, uint32_t h)
{
    uint32_t n = 1;
    while ((w > h ? w : h) >> n) n++;
    return n;
}

/* Cube map faces follow each other, each with its mip chain, padded to 128
 * bytes (xemu's NV2A_CUBEMAP_FACE_ALIGNMENT); +X -X +Y -Y +Z -Z, the same
 * order and texel orientation as Vulkan's cube layers. */
static uint32_t cube_face_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t levels)
{
    uint32_t n = 0, l;

    if (!levels)
        levels = 1;
    for (l = 0; l < levels; l++) {
        n += tex_bytes(color, w, h, 0);
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return (n + 127) & ~127u;
}

#ifdef __ANDROID__
/* CPU-only pool owned by the renderer pthread, independent of presentation
 * surfaces. Every texture drains its job before returning. */
static TextureDecodePool *s_texture_decode_pool;
static pthread_key_t s_texture_pool_key;
static void texture_workers_destroy(void *pool)
{
    texture_decode_pool_destroy(pool);
    s_texture_decode_pool = NULL;
}
static int texture_workers_begin(const uint8_t *source, uint32_t format,
                                  uint32_t width, uint32_t height)
{
    if ((size_t)width * height < 65536 || height < 8) return 0;
    static int mode = -1, failed;
    if (mode < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_TEX_WORKERS");
        if (!value && __system_property_get("debug.nfsu.tex_workers", property) > 0)
            value = property;
        mode = value && !strcmp(value, "2") ? 2 : 0;
        NFS_LOG_INFO("graphics", "[TEXWORK] workers=%d (experimental, restart to change)\n", mode);
    }
    if (!mode || failed) return 0;
    if (!s_texture_decode_pool) {
        if (pthread_key_create(&s_texture_pool_key, texture_workers_destroy)) {
            failed = 1;
            return 0;
        }
        s_texture_decode_pool = texture_decode_pool_create();
        if (!s_texture_decode_pool) {
            failed = 1;
            NFS_LOG_WARN("graphics", "[TEXWORK] cannot create pool; using synchronous decode\n");
            pthread_key_delete(s_texture_pool_key);
            return 0;
        }
        if (pthread_setspecific(s_texture_pool_key, s_texture_decode_pool)) {
            texture_workers_destroy(s_texture_decode_pool);
            pthread_key_delete(s_texture_pool_key);
            failed = 1;
            return 0;
        }
    }
    return texture_decode_pool_begin(s_texture_decode_pool, source, format, width, height);
}
#endif

/* One 2D image (layer 0) or cube face from guest memory at va. */
static void tex_fill(VkTex *t, uint32_t va, uint32_t layer)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t color = t->color, w = t->w, h = t->h, pitch = t->pitch, *px;
    Nv2aTexture nt;
    VkDeviceSize at;
    void *map;

    if (t->fmt != VK_FORMAT_B8G8R8A8_UNORM) {
        /* DXT as it is, with the title's mip levels (they follow level 0). */
        uint32_t l, lw = w, lh = h;
        for (l = 0; l < t->levels; l++) {
            uint32_t n = tex_bytes(color, lw, lh, 0);
            tex_upload(t, mem + va, n, 0, layer, l);
            va += n;
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
        return;
    }
    if (color == 0x12 && pitch && !(pitch & 3) && pitch / 4 >= w) {
        /* Linear A8R8G8B8 (movie frames): the bytes are B8G8R8A8 already. */
        tex_upload(t, mem + va, pitch * (h - 1) + w * 4, pitch / 4, layer, 0);
        return;
    }
    /* Workers own a snapshot and CPU output, never upload-ring storage. */
#ifdef __ANDROID__
    int parallel = (color == 0x0C || color == 0x0E || color == 0x0F)
        && texture_workers_begin(mem + va, color, w, h);
#endif
    uint64_t perf_staging = nfsu_perf_begin();
    at = ring_alloc(w * h * 4, 16, &map);
    tex_perf_end(NFSU_PERF_TEX_STAGING, perf_staging);
    px = (uint32_t *)map;
#ifdef __ANDROID__
    if (parallel) {
        TextureDecodeTiming timing;
        const uint32_t *decoded = texture_decode_pool_finish(s_texture_decode_pool, &timing);
        if (nfsu_perf_begin()) {
            nfsu_perf_add(NFSU_PERF_TEX_SNAPSHOT, timing.snapshot_ns);
            nfsu_perf_add(NFSU_PERF_TEX_WORKER_WAIT, timing.wait_ns);
            nfsu_perf_add(NFSU_PERF_TEX_WORKER_CPU, timing.worker_cpu_ns);
            s_hz_tex_stage[7] += timing.snapshot_ns;
            s_hz_tex_stage[8] += timing.wait_ns;
            s_hz_tex_stage[9] += timing.worker_cpu_ns;
        }
        if (!px) return; /* Job drained even if the ring allocation failed. */
        uint64_t perf_copy = nfsu_perf_begin();
        memcpy(px, decoded, (size_t)w * h * sizeof(*px));
        tex_perf_end(NFSU_PERF_TEX_WORKER_COPY, perf_copy);
        tex_copy_from_ring(t, at, 0, layer, 0);
        return;
    }
#endif
    if (!px)
        return;
    uint64_t perf_decode = nfsu_perf_begin();
    if (color == 0x06 || color == 0x07) {
        const uint32_t *src = (const uint32_t *)(mem + va);
        uint32_t x, y, fill = color == 0x07 ? 0xFF000000u : 0;
        swizzle_tables(w, h);
        for (y = 0; y < h; y++) {
            const uint32_t *row = src + s_swz_y[y];
            uint32_t *out = px + (size_t)y * w;
            for (x = 0; x < w; x++)
                out[x] = row[s_swz_x[x]] | fill;
        }
    } else {
        int ok;
        memset(&nt, 0, sizeof nt);
        nt.offset = va; nt.width = w; nt.height = h; nt.pitch = pitch; nt.color = color;
        nt.addr_u = nt.addr_v = 1;
        ok = color == 0x0B ? decode_indexed(va, w, h, px)
                           : nv2a_backend_decode_texture(&nt, px);
        if (!ok) {
            uint32_t k;
            for (k = 0; k < w * h; k++)
                px[k] = 0xFFFF00FFu;
            if (s_trace)
                NFS_LOG_WARN("graphics", "  [VK] " "texture 0x%08X format 0x%02X not decodable\n", va, color);
        }
    }
    tex_perf_end(color == 0x0C || color == 0x0E || color == 0x0F
                 ? NFSU_PERF_TEX_DXT : NFSU_PERF_TEX_DECODE, perf_decode);
    tex_copy_from_ring(t, at, 0, layer, 0);
}

/* face: bytes per cube face (cube_face_bytes), 0 for a 2D texture;
 * levels: mip levels to sample (1 = none). */
static VkImageView tex_get(uint32_t va, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch,
                           uint32_t face, uint32_t levels)
{
    VkTex *t = NULL, *victim = NULL;
    uint32_t i, hash;
    VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t layers = face ? 6 : 1, f, size;

    for (i = s_tex_head[tex_bucket(va, color, w, h)]; i; i = s_tex_next[i - 1]) {
        VkTex *c = &s_tex[i - 1];
        if (c->image && c->va == va && c->color == color && c->w == w && c->h == h
            && c->face == face) {
            t = c;
            break;
        }
    }
    if (t && t->checked == s_frame) {
        t->used = s_frame;
        return t->view;
    }
    uint64_t perf_hash = nfsu_perf_begin();
    uint32_t bytes = face ? face * 6 : tex_bytes(color, w, h, pitch);
    /* P8 decoding consumes one byte per index. Four bytes per pixel is the
     * size of the decoded Vulkan image, not the guest 2D texture. */
    if (color == 0x0B && !face)
        bytes = w * h;
    uint32_t palette_bytes = color == 0x0B ? indexed_palette_entries() * 4u : 0;
#ifdef __ANDROID__
    int snapshot_on = texture_snapshot_enabled();
    if (snapshot_on && (bytes < NV2A_VK_SNAPSHOT_MIN_BYTES || bytes > NV2A_VK_SNAPSHOT_MAX_BYTES)) {
        s_texture_snapshot_stats.skipped++;
        snapshot_on = 0;
    }
    if (snapshot_on) {
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        VkTextureHashSnapshot *previous = t ? t->snapshot : NULL;
        if (previous) {
            s_texture_snapshot_stats.checks++;
            if (previous->hash == t->hash && previous->bytes == bytes
                && previous->palette_bytes == palette_bytes
                && nv2a_vk_texture_hash_matches(mem + va, bytes, previous->data)
                && (!palette_bytes || nv2a_vk_texture_hash_matches(mem + s_palette_va,
                    palette_bytes, previous->palette))) {
                s_texture_snapshot_stats.hits++;
                t->used = t->checked = s_frame;
                tex_perf_end(NFSU_PERF_TEX_HASH, perf_hash);
                return t->view;
            }
        }
        s_texture_snapshot_stats.captures++;
        s_texture_snapshot_pending.bytes = bytes;
        s_texture_snapshot_pending.palette_bytes = palette_bytes;
        hash = nv2a_vk_texture_hash_capture(mem + va, bytes, s_texture_snapshot_pending.data);
        if (palette_bytes)
            hash ^= nv2a_vk_texture_hash_capture(mem + s_palette_va, palette_bytes,
                s_texture_snapshot_pending.palette) * 31u;
        s_texture_snapshot_pending.hash = hash;
    } else
#endif
    {
        hash = bytes_hash(va, bytes);
        if (palette_bytes)
            hash ^= bytes_hash(s_palette_va, palette_bytes) * 31u;
    }
    tex_perf_end(NFSU_PERF_TEX_HASH, perf_hash);
    if (t && t->hash == hash) {
#ifdef __ANDROID__
        if (snapshot_on) texture_snapshot_store(t);
#endif
        t->used = t->checked = s_frame;
        return t->view;
    }
    if (s_tex_changes < 0) {
        const char *e = getenv("RECOMP_TEX_CHANGES");
        s_tex_changes = e && atoi(e) > 0;
    }
    if (t && s_tex_changes)
        NFS_LOG_DEBUG("graphics", "[tex] frame %u: %08X format %02X %ux%u changed\n",
                s_frame, va, color, w, h);
    if (s_have_bc && color == 0x0C) fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    if (s_have_bc && color == 0x0E) fmt = VK_FORMAT_BC2_UNORM_BLOCK;
    if (s_have_bc && color == 0x0F) fmt = VK_FORMAT_BC3_UNORM_BLOCK;
    if (t && (t->fmt != fmt || t->pitch != pitch || t->levels != levels)) {
        tex_free(t);
        t = NULL;
    }
    if (!t) {
        for (i = 0; i < VK_MAX_TEX; i++) {
            VkTex *c = &s_tex[i];
            if (!c->image) { if (!victim || victim->image) victim = c; }
            else if (!victim || (victim->image && c->used < victim->used)) victim = c;
        }
        t = victim;
        if (t->image)
            tex_free(t);
        t->va = va; t->color = color; t->w = w; t->h = h; t->pitch = pitch; t->fmt = fmt;
        t->face = face; t->levels = levels;
        VT("texture %08X fmt %02X %ux%u pitch %u%s\n", va, color, w, h, pitch,
           face ? " cube" : "");
        uint64_t perf_image = nfsu_perf_begin();
        int made = make_image_ml(w, h, layers, levels, fmt,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &t->image, &t->view, &t->mem);
        tex_perf_end(NFSU_PERF_TEX_IMAGE, perf_image);
        if (!made) {
            memset(t, 0, sizeof *t);
            return face ? s_dummy_cube_view : s_dummy_view;
        }
        tex_index_add(t);
        if (s_trace)
            NFS_LOG_DEBUG("graphics", "  [VK] " "texture 0x%08X format 0x%02X %ux%u pitch %u%s\n", va, color, w, h, pitch,
                 face ? " cube" : "");
    }
    t->hash = hash;
    t->used = t->checked = s_frame;
#ifdef __ANDROID__
    if (snapshot_on) texture_snapshot_store(t);
#endif

    for (f = 0; f < layers; f++)
        tex_fill(t, va + f * face, f);
    if (fmt == VK_FORMAT_B8G8R8A8_UNORM && levels > 1) {
        uint64_t perf_mips = nfsu_perf_begin();
        gen_mips(t->image, w, h, levels, layers);
        tex_perf_end(NFSU_PERF_TEX_MIPS, perf_mips);
    }
    size = fmt != VK_FORMAT_B8G8R8A8_UNORM ? tex_bytes(color, w, h, 0) : w * h * 4;
    if (levels > 1)
        size += size / 3;                   /* the mip chain */
    tex_account(t, size * layers);
    return t->view;
}

/* A cube map whose faces the title renders (race car reflections: six
 * 128x128 targets, one per face, every frame). The faces exist only as
 * surface images, so the cube is assembled from them on the GPU, again
 * whenever a face was drawn into since the last copy. */
typedef struct {
    uint32_t va, w, h, face, size, levels;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    VkSurf  *src[6];
    uint32_t gen[6];
    uint32_t used;
    uint32_t early_frame, sampled_frame;
    int early_pending, sampled;
} VkCube;
#define VK_MAX_CUBE 4
static VkCube s_cube[VK_MAX_CUBE];
static int s_cube_early_preparing;
static uint32_t s_cube_early_builds, s_cube_lazy_builds, s_cube_early_fallbacks;
static uint32_t s_cube_early_hits;

static VkImageView cube_from_surfaces(uint32_t va, uint32_t w, uint32_t h, uint32_t face,
                                      VkSurf *faces[6])
{
    VkCube *c = NULL;
    uint32_t f, size = 0, cube_query = UINT32_MAX;
    int i, copied = 0;

#ifdef __ANDROID__
    if (s_draw_audit)
        for (f = 0; f < 6; f++)
            if (faces[f])
                fprintf(s_draw_audit, "face\t%08x\t%u\t%08x\n", va, f, faces[f]->va);
#endif
    for (f = 0; f < 6; f++)
        if (faces[f] && to_stored(w, faces[f]->pw, faces[f]->w) > size)
            size = to_stored(w, faces[f]->pw, faces[f]->w);
    for (i = 0; i < VK_MAX_CUBE; i++)
        if (s_cube[i].image && s_cube[i].va == va && s_cube[i].w == w && s_cube[i].h == h
            && s_cube[i].face == face && s_cube[i].size == size) {
            c = &s_cube[i];
            break;
        }
    if (!c) {
        for (i = 0; i < VK_MAX_CUBE; i++)
            if (!c || !s_cube[i].image || (c->image && s_cube[i].used < c->used))
                c = &s_cube[i];
        if (c->image)
            garbage_add(c->image, c->view, c->mem);
        memset(c, 0, sizeof *c);
        /* Mipmapped (sampled trilinear, bind_stage): a reflection on a
         * curved or distant body no longer sparkles. */
        c->levels = s_mips ? full_levels(size, size) : 1;
        if (!make_image_ml(size, size, 6, c->levels, VK_FORMAT_B8G8R8A8_UNORM,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &c->image, &c->view, &c->mem)) {
            memset(c, 0, sizeof *c);
            return s_dummy_cube_view;
        }
        clear_image_color(c->image, 0, 0, 0, 0);
        c->va = va; c->w = w; c->h = h; c->face = face; c->size = size;
        if (s_trace)
            NFS_LOG_DEBUG("graphics", "  [VK] " "cube 0x%08X %ux%u from surfaces (stored %u)\n", va, w, h, size);
    }
    c->used = s_frame;
    if (!s_cube_early_preparing) {
        c->sampled = 1;
        c->sampled_frame = s_frame;
        if (c->early_pending) {
            s_cube_early_hits++;
            c->early_pending = 0;
        }
    }
    for (f = 0; f < 6; f++) {
        VkSurf *sf = faces[f];
        VkImageBlit bl;
        if (!sf || (c->src[f] == sf && c->gen[f] == sf->gen))
            continue;
        color_ready(sf);
        if (!copied) {
            end_rendering();
            cube_query = gpu_cube_profile_begin(&s_f->gpu_cube, s_cb,
                s_f->gpu_queries, s_gpu_profile, s_gpu_cube_profile);
            barrier_all();
            copied = 1;
        }
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.layerCount = 1;
        bl.srcOffsets[1].x = (int32_t)to_stored(w, sf->pw, sf->w);
        bl.srcOffsets[1].y = (int32_t)to_stored(h, sf->ph, sf->h);
        bl.srcOffsets[1].z = 1;
        bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.dstSubresource.baseArrayLayer = f;
        bl.dstSubresource.layerCount = 1;
        bl.dstOffsets[1].x = (int32_t)size;
        bl.dstOffsets[1].y = (int32_t)size;
        bl.dstOffsets[1].z = 1;
        if (s_f->gpu_queries) s_f->gpu_blits++;
        vkCmdBlitImage(s_cb, sf->image, VK_IMAGE_LAYOUT_GENERAL, c->image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        if (s_gpu_cube_profile && s_f->gpu_queries) s_f->gpu_cube.faces++;
        c->src[f] = sf;
        c->gen[f] = sf->gen;
    }
    if (copied) {
        gpu_cube_profile_stamp(&s_f->gpu_cube, s_cb, s_f->gpu_queries, cube_query, 1);
        if (s_cube_early_preparing) {
            s_cube_early_builds++;
            c->early_frame = s_frame;
            c->early_pending = 1;
        } else {
            s_cube_lazy_builds++;
            if (c->early_frame == s_frame && c->early_frame)
                s_cube_early_fallbacks++;
        }
        if (c->levels > 1) {
            gen_mips(c->image, size, size, c->levels, 6);
            if (s_gpu_cube_profile && s_f->gpu_queries)
                s_f->gpu_cube.mip_blits += c->levels - 1;
        }
        barrier_all();
        gpu_cube_profile_stamp(&s_f->gpu_cube, s_cb, s_f->gpu_queries, cube_query, 2);
    }
    return c->view;
}

/* Car reflections on/off at run time, for a game option (NFSU2: Options ->
 * Video). Read on the executor thread at every cube stage bind. */
volatile int nv2a_vk_cube_maps = 1;

#include "nv2a_vk_cube_early.h"

static int cube_early_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RECOMP_VK_CUBE_EARLY");
#ifdef __ANDROID__
        char property[PROP_VALUE_MAX] = {0};
        if (!value && __system_property_get("debug.nfsu.cube_early", property) > 0)
            value = property;
#endif
        const char *cube = getenv("RECOMP_VK_CUBE");
        enabled = cube_early_config_enabled(value, cube);
        NFS_LOG_INFO("graphics", "[VKCUBE] early assembly=%d\n", enabled);
    }
    return enabled;
}

static void cube_prepare_transition(VkSurf *next)
{
    if (!cube_early_enabled() || !nv2a_vk_cube_maps || !s_in_render || s_rt == next)
        return;
    /* Capture the old target before assembly ends rendering. No speculative
     * guest command execution; fallback still checks generations on sampling. */
    VkSurf *previous = s_rt;
    for (int i = 0; i < VK_MAX_CUBE; i++) {
        VkCube *c = &s_cube[i];
        VkSurf *faces[6];
        if (!cube_early_faces(c, previous, next, faces)) continue;
        s_cube_early_preparing = 1;
        cube_from_surfaces(c->va, c->w, c->h, c->face, faces);
        s_cube_early_preparing = 0;
    }
}

/* Samplers: wrap u, wrap v, mag, min, mipmapped. */
typedef struct { uint32_t key; VkSampler s; } SamplerEnt;
static SamplerEnt s_samplers[512];
static int s_nsamplers;

static VkSamplerAddressMode wrap_mode(uint32_t m)
{
    switch (m) {
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkSampler sampler_get(uint32_t key)
{
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    int i;
    for (i = 0; i < s_nsamplers; i++)
        if (s_samplers[i].key == key)
            return s_samplers[i].s;
    ci.addressModeU = wrap_mode(key & 0xF);
    ci.addressModeV = wrap_mode((key >> 8) & 0xF);
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    ci.magFilter = (key & 0x10000) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = (key & 0x20000) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.maxLod = 0.0f;
    if (key & 0x40000) {
        /* The title's mipmapped filters, always trilinear (GPU time only). */
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        ci.maxLod = VK_LOD_CLAMP_NONE;
        ci.mipLodBias = s_lod_bias;
        if (key >> 20) {
            ci.anisotropyEnable = VK_TRUE;
            ci.maxAnisotropy = (float)(key >> 20);
        }
    }
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (s_nsamplers == 512)
        s_nsamplers = 0;                    /* never in practice: 6 x 6 x 8 keys x levels */
    if (vkCreateSampler(s_dev, &ci, NULL, &s_samplers[s_nsamplers].s) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    s_samplers[s_nsamplers].key = key;
    return s_samplers[s_nsamplers++].s;
}

/* A surface kept taller than its clip (surf_get) and sampled as a texture
 * of the clip's size: texcoords cover the w x h texels at the top left, not
 * the whole surface. A texture of the surface's logical or real size keeps
 * the old full-surface mapping (anti-aliased surfaces). */
static void rt_scale(uint32_t w, uint32_t h, uint32_t sw, uint32_t sh,
                     uint32_t aa_sx, uint32_t aa_sy, float scale[2])
{
    uint32_t lw = sw / (aa_sx ? aa_sx : 1), lh = sh / (aa_sy ? aa_sy : 1);

    if (w < lw) scale[0] *= (float)w / (float)lw;
    if (h < lh) scale[1] *= (float)h / (float)lh;
}

/* Stage i: its image view (a surface or a cached texture), sampler and
 * texcoord scale. Records uploads, so call it outside rendering or accept
 * that it ends the pass. */
static void bind_stage(const uint32_t *regs, int i, float scale[2], VkDescriptorImageInfo *out,
                       VkSurf **sampled)
{
    /* Texture mode CUBE_MAP: the shader declares a samplerCube (gl_psh.c),
     * so the descriptor must be a cube view whatever is bound. */
    int cube = ((regs[0x1E70 / 4] >> (5 * i)) & 0x1F) == 3;
    /* RECOMP_VK_CUBE=0, or the title's option (nv2a_vk_cube_maps): cube
     * stages sample the black dummy (no car reflections, the old look). */
    static int cube_env = -1;
    if (cube_env < 0) {
        const char *e = getenv("RECOMP_VK_CUBE");
        cube_env = !(e && *e == '0');
    }
    int cube_on = cube_env && nv2a_vk_cube_maps;
    uint32_t base = (0x1B00u + (uint32_t)i * 0x40u) / 4;
    uint32_t control0 = regs[base + 3];
    uint32_t format = regs[base + 1];
    uint32_t color = (format >> 8) & 0xFF;
    uint32_t va, w, h, pitch = 0, addr, filter, key, levels = 1, minf;
    int dyn_cube = 0;
    VkSurf *rt;

    scale[0] = scale[1] = 1.0f;
    out->imageView = cube ? s_dummy_cube_view : s_dummy_view;
    out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    out->sampler = sampler_get(0);
    *sampled = NULL;
    if (!(control0 & 0x40000000u) || !regs[base])
        return;
    va = s_batch->tex_va[i];
    if (tex_size_from_format(color)) {
        uint32_t most;
        w = 1u << ((format >> 20) & 0xF);
        h = 1u << ((format >> 24) & 0xF);
        /* SET_TEXTURE_FORMAT [19:16]: mip levels, down to 1x1 at most. */
        most = full_levels(w, h);
        levels = (format >> 16) & 0xF;
        if (!levels || !s_mips) levels = 1;
        if (levels > most) levels = most;
    } else {
        uint32_t rect = regs[base + 7];
        w = rect >> 16;
        h = rect & 0xFFFF;
        pitch = regs[base + 4] >> 16;
        if (w) scale[0] = 1.0f / (float)w;
        if (h) scale[1] = 1.0f / (float)h;
    }
    if (!w || !h || w > 4096 || h > 4096)
        return;
    s_palette_reg = regs[base + 8];
    s_palette_va = s_batch->pal_va[i];
    rt = cube ? NULL : surf_find(va);
    if (cube) {
        /* SET_TEXTURE_FORMAT bit 2: CUBEMAP_ENABLE; mip levels in [19:16]. */
        if (cube_on && (format & 4)) {
            uint32_t face = cube_face_bytes(color, w, h, (format >> 16) & 0xF), f;
            VkSurf *faces[6];
            int any = 0;
            for (f = 0; f < 6; f++)
                any |= (faces[f] = surf_find(va + f * face)) != NULL;
            if (any) {
                out->imageView = cube_from_surfaces(va, w, h, face, faces);
                levels = s_mips ? 2 : 1;            /* has a chain: see below */
                dyn_cube = 1;
            } else {
                uint32_t texs = s_hz_texs;
                uint64_t t0 = s_hitch_timing ? hz_now() : 0;
                out->imageView = tex_get(va, color, w, h, 0, face, levels);
                if (t0 && s_hz_texs != texs)
                    s_hz_tex_ns += hz_now() - t0;
            }
        }
    } else if (rt) {
        color_ready(rt);
        out->imageView = rt->view;
        *sampled = rt;
        rt_scale(w, h, rt->w, rt->h, rt->aa_sx, rt->aa_sy, scale);
    } else {
        uint32_t texs = s_hz_texs;
        uint64_t t0 = s_hitch_timing ? hz_now() : 0;
        out->imageView = tex_get(va, color, w, h, pitch, 0, levels);
        if (t0 && s_hz_texs != texs)
            s_hz_tex_ns += hz_now() - t0;
    }
    addr = regs[base + 2];
    filter = regs[base + 5];
    key = (addr & 0xF0F);
    minf = (filter >> 16) & 0xFF;
    if (((filter >> 24) & 0xF) == 1) key |= 0x10000;
    if (minf == 1) key |= 0x20000;
    /* MIN 3..6: the *_MIPMAP_* filters. */
    if (levels > 1 && ((minf >= 3 && minf <= 6) || (dyn_cube && minf != 1))) {
        int an = nv2a_vk_aniso;
        key |= 0x40000;
        if (an > (int)s_aniso) an = (int)s_aniso;
        if (an > 1 && !(key & 0x30000))
            key |= (uint32_t)an << 20;          /* bits 20..24: anisotropy */
    }
    out->sampler = sampler_get(key);
}

/* ── Shaders and pipelines ────────────────────────────────────────── */

#ifndef __ANDROID__
static VkDescriptorSetLayout s_dsl;
#endif
static VkPipelineLayout      s_layout;
static VkPipelineCache       s_pcache;

typedef struct {
    uint64_t   vkey;
    Nv2aPshKey pkey;
    VkShaderModule vs, fs, fs_compact;
    int compact_attempted;
    uint32_t   used;
    uint32_t   hash;
    int        next;
} VkProg;

#define VK_MAX_PROG 1024
#define PROG_BUCKETS 1024
static VkProg s_prog[VK_MAX_PROG];
static int s_prog_head[PROG_BUCKETS];
static uint32_t s_prog_made, s_prog_live;

uint32_t nv2a_gl_program_count(void) { return s_prog_live; }
/* The GL renderer's thread statistics; the Vulkan one records on the
 * executor's thread. */
void nv2a_gl_queue_stats(double secs, int *gl_idle_pct, int *exec_wait_pct)
{
    (void)secs;
    if (gl_idle_pct) *gl_idle_pct = 0;
    if (exec_wait_pct) *exec_wait_pct = 0;
}

typedef struct {
    glslang_stage_t stage;
    const char *src;
    uint32_t *words;
    size_t nwords;
    int ok;
} CompileJob;

static void *compile_thread(void *arg)
{
    CompileJob *j = (CompileJob *)arg;
    glslang_input_t in;
    glslang_shader_t *sh;
    glslang_program_t *pr;

    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = j->stage;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_1;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_3;
    in.code = j->src;
    in.default_version = 450;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT;
    in.resource = glslang_default_resource();
    sh = glslang_shader_create(&in);
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        NFS_LOG_ERROR("graphics", "  [VK] " "%s shader failed:\n%s\n", j->stage == GLSLANG_STAGE_VERTEX ? "vertex" : "fragment",
             glslang_shader_get_info_log(sh));
        if (s_trace)
            NFS_LOG_DEBUG("graphics", "%s\n", j->src);
        glslang_shader_delete(sh);
        return NULL;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        NFS_LOG_ERROR("graphics", "  [VK] " "link failed: %s\n", glslang_program_get_info_log(pr));
    } else {
        glslang_program_SPIRV_generate(pr, j->stage);
        j->nwords = glslang_program_SPIRV_get_size(pr);
        j->words = (uint32_t *)malloc(j->nwords * 4);
        if (j->words) {
            glslang_program_SPIRV_get(pr, j->words);
            j->ok = 1;
        }
    }
    glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return NULL;
}

/* ── Caches across runs ───────────────────────────────────────────
 *
 * A program compiled at first use stalled a race start for ~1 s (glslang,
 * then NIR and NAK inside NVK: ~50 ms each on the console). Three files, next
 * to the NRO (the current directory on Linux); RECOMP_PROG_CACHE=0 disables
 * them all, =<path> moves the program list:
 *   progcache.bin    what each program was built from -- the GL renderer's
 *                    records, shared (the format does not depend on the back end)
 *   vkspirv.bin      glslang's output by hash of the GLSL source
 *   vkpipes.bin      the pipeline variants seen (program + fixed state)
 *   vkpipecache.bin  the driver's VkPipelineCache (NAK binaries), saved while
 *                    running whenever pipelines were added
 * At start-up every recorded program and pipeline is built before the title
 * draws. */
static int s_prewarming;
static int s_cache_off = -1;

static const char *cache_dir(void)
{
#if defined(__SWITCH__)
    return "sdmc:/switch/nfsu1x/";
#else
    return "";
#endif
}

static int cache_path(char *out, size_t cap, const char *name)
{
    if (s_cache_off < 0) {
        const char *e = getenv("RECOMP_PROG_CACHE");
        s_cache_off = e && e[0] == '0' && !e[1];
    }
    if (s_cache_off)
        return 0;
    if (!strcmp(name, "progcache.bin")) {
        const char *e = getenv("RECOMP_PROG_CACHE");
        if (e && *e) {
            snprintf(out, cap, "%s", e);
            return 1;
        }
    }
    snprintf(out, cap, "%s%s", cache_dir(), name);
    return 1;
}

#define SPV_MAGIC 0x31565053u                   /* "SPV1" */
typedef struct { uint64_t hash; uint32_t stage, nwords; uint32_t *words; } SpvEnt;
static SpvEnt *s_spv;
static uint32_t s_nspv, s_spv_cap, s_spv_hits;

static uint64_t text_hash(const char *t, uint32_t stage)
{
    uint64_t h = 1469598103934665603ull ^ stage;
    while (*t)
        h = (h ^ (uint8_t)*t++) * 1099511628211ull;
    return h;
}

static void spv_add(uint64_t hash, uint32_t stage, const uint32_t *w, uint32_t n)
{
    if (s_nspv == s_spv_cap) {
        s_spv_cap = s_spv_cap ? s_spv_cap * 2 : 256;
        s_spv = (SpvEnt *)realloc(s_spv, s_spv_cap * sizeof *s_spv);
    }
    s_spv[s_nspv].hash = hash;
    s_spv[s_nspv].stage = stage;
    s_spv[s_nspv].nwords = n;
    s_spv[s_nspv].words = (uint32_t *)malloc((size_t)n * 4);
    memcpy(s_spv[s_nspv].words, w, (size_t)n * 4);
    s_nspv++;
}

static const SpvEnt *spv_find(uint64_t hash, uint32_t stage)
{
    uint32_t i;
    for (i = 0; i < s_nspv; i++)
        if (s_spv[i].hash == hash && s_spv[i].stage == stage)
            return &s_spv[i];
    return NULL;
}

static void spv_load(void)
{
    char path[256];
    FILE *f;
    uint32_t hdr[4];
    if (!cache_path(path, sizeof path, "vkspirv.bin") || !(f = fopen(path, "rb")))
        return;
    while (fread(hdr, sizeof hdr, 1, f) == 1) {
        uint64_t hash;
        uint32_t *w;
        if (hdr[0] != SPV_MAGIC || hdr[3] > (1u << 22))
            break;
        memcpy(&hash, &hdr[1], 8);
        w = (uint32_t *)malloc((size_t)hdr[3] * 8 + 8);
        if (!w || fread(w, 4, hdr[3], f) != hdr[3]) { free(w); break; }
        /* the stage is in the word after the header */
        spv_add(hash, w[0], w + 1, hdr[3] - 1);
        free(w);
    }
    fclose(f);
}

static void spv_append(uint64_t hash, uint32_t stage, const uint32_t *w, uint32_t n)
{
    char path[256];
    FILE *f;
    uint32_t hdr[4];
    if (!cache_path(path, sizeof path, "vkspirv.bin") || !(f = fopen(path, "ab")))
        return;
    hdr[0] = SPV_MAGIC;
    memcpy(&hdr[1], &hash, 8);
    hdr[3] = n + 1;
    fwrite(hdr, sizeof hdr, 1, f);
    fwrite(&stage, 4, 1, f);
    fwrite(w, 4, n, f);
    fclose(f);
}

/* GLSL to a shader module. glslang's parser recurses deeply: it runs on a
 * thread with a 4 MB stack (the executor's is smaller). */
static VkShaderModule compile(glslang_stage_t stage, const char *src)
{
    CompileJob j = { stage, src, NULL, 0, 0 };
    pthread_t t;
    pthread_attr_t at;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m = VK_NULL_HANDLE;

    uint64_t hash = text_hash(src, (uint32_t)stage);
    const SpvEnt *hit = spv_find(hash, (uint32_t)stage);

    if (hit) {
        s_spv_hits++;
        ci.codeSize = (size_t)hit->nwords * 4;
        ci.pCode = hit->words;
        vkCreateShaderModule(s_dev, &ci, NULL, &m);
        return m;
    }
    VT("compile %s (%u bytes of GLSL)\n", stage == GLSLANG_STAGE_VERTEX ? "vs" : "fs",
       (unsigned)strlen(src));
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 4u << 20);
    if (pthread_create(&t, &at, compile_thread, &j) == 0)
        pthread_join(t, NULL);
    else
        compile_thread(&j);
    pthread_attr_destroy(&at);
    if (!j.ok)
        return VK_NULL_HANDLE;
    ci.codeSize = j.nwords * 4;
    ci.pCode = j.words;
    VT("  SPIR-V %u words -> vkCreateShaderModule\n", (unsigned)j.nwords);
    vkCreateShaderModule(s_dev, &ci, NULL, &m);
    spv_add(hash, (uint32_t)stage, j.words, (uint32_t)j.nwords);
    spv_append(hash, (uint32_t)stage, j.words, (uint32_t)j.nwords);
    free(j.words);
    return m;
}

static uint64_t prog_hash(const Nv2aRawBatch *b)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t pc, k;
    for (pc = b->vp_start; pc < b->vp_slots; pc++) {
        for (k = 0; k < 4; k++)
            h = (h ^ b->vp_program[pc][k]) * 1099511628211ull;
        if (b->vp_program[pc][3] & 1)
            break;
    }
    return h ? h : 1;
}

static uint32_t prog_bucket(uint64_t vkey, const Nv2aPshKey *pk)
{
    const uint32_t *w = (const uint32_t *)pk;
    uint64_t h = vkey ^ 1469598103934665603ull;
    size_t i;
    for (i = 0; i < sizeof *pk / 4; i++)
        h = (h ^ w[i]) * 1099511628211ull;
    return (uint32_t)(h ^ (h >> 32)) & (PROG_BUCKETS - 1);
}

static void pipes_forget_prog(int prog);

/* progcache.bin records: nv2a_gl.c's ProgRec, byte for byte. */
#define PROG_REC_MAGIC 0x4350564Eu              /* "NVPC" */
typedef struct {
    uint32_t   magic, xform, vp_start, slots;
    Nv2aPshKey pk;
    uint32_t   prog[136][4];
} ProgRec;

static void prog_rec_fill(ProgRec *rec, const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    memset(rec, 0, sizeof *rec);
    rec->magic = PROG_REC_MAGIC;
    rec->xform = b->xform == 2 ? 2 : 1;
    rec->pk = *pk;
    if (rec->xform == 2 && b->vp_program && b->vp_slots <= 136) {
        rec->vp_start = b->vp_start;
        rec->slots = b->vp_slots;
        memcpy(rec->prog, b->vp_program, (size_t)b->vp_slots * 16);
    }
}

static void prog_rec_append(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    char path[256];
    ProgRec rec;
    FILE *f;
    if (s_prewarming || !cache_path(path, sizeof path, "progcache.bin"))
        return;
    prog_rec_fill(&rec, b, pk);
    if ((f = fopen(path, "ab"))) {
        fwrite(&rec, sizeof rec, 1, f);
        fclose(f);
    }
}

/* The batch a record describes (vertex program slots in rec). */
static void prog_rec_batch(const ProgRec *rec, Nv2aRawBatch *bb, uint32_t n)
{
    memset(bb, 0, sizeof *bb);
    bb->xform = rec->xform;
    bb->vp_program = (const uint32_t (*)[4])rec->prog;
    bb->vp_slots = rec->slots ? rec->slots : 136;
    bb->vp_start = rec->vp_start;
    bb->vp_prog_gen = 0x80000000u + n;          /* hash it: not an executor version */
}

static VkProg *prog_get(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    static uint32_t last_gen;
    static uint64_t last_vkey;
    static VkProg *last;
    static char vsrc[320 * 1024], fsrc[64 * 1024];
    uint64_t vkey = 0;
    uint32_t bucket;
    VkProg *p, *victim = NULL;
    int i;
    size_t n;

    if (b->xform == 2) {
        if (b->vp_prog_gen != last_gen || !last_vkey) {
            last_vkey = prog_hash(b);
            last_gen = b->vp_prog_gen;
        }
        vkey = last_vkey;
    }
    if (last && last->vs && last->vkey == vkey && !memcmp(&last->pkey, pk, sizeof *pk)) {
        last->used = s_frame;
        return last;
    }
    bucket = prog_bucket(vkey, pk);
    for (i = s_prog_head[bucket]; i; i = s_prog[i - 1].next) {
        VkProg *c = &s_prog[i - 1];
        if (c->vs && c->vkey == vkey && !memcmp(&c->pkey, pk, sizeof *pk)) {
            c->used = s_frame;
            last = c;
            return c;
        }
    }
    for (i = 0; i < VK_MAX_PROG; i++) {
        VkProg *c = &s_prog[i];
        if (!c->vs) { if (!victim || victim->vs) victim = c; }
        else if (!victim || (victim->vs && c->used < victim->used)) victim = c;
    }
    p = victim;
    last = NULL;
    if (p->vs) {
        int *at = &s_prog_head[p->hash], me = (int)(p - s_prog) + 1;
        while (*at) {
            if (*at == me) { *at = p->next; break; }
            at = &s_prog[*at - 1].next;
        }
        pipes_forget_prog((int)(p - s_prog));
        vkDestroyShaderModule(s_dev, p->vs, NULL);
        vkDestroyShaderModule(s_dev, p->fs, NULL);
        if (p->fs_compact) vkDestroyShaderModule(s_dev, p->fs_compact, NULL);
        s_prog_live--;
    }
    memset(p, 0, sizeof *p);

    n = (size_t)snprintf(vsrc, sizeof vsrc, "%s", nv2a_gl_vsh_prelude());
    if (vkey) {
        int k = nv2a_gl_vsh_program(b->vp_program, b->vp_slots, b->vp_start, vsrc + n, sizeof vsrc - n);
        if (k < 0)
            return NULL;
        n += (size_t)k;
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_main_program());
    } else {
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_fixed());
    }
    if (nv2a_gl_psh(pk, fsrc, sizeof fsrc) < 0)
        return NULL;
    p->vs = compile(GLSLANG_STAGE_VERTEX, vsrc);
    p->fs = compile(GLSLANG_STAGE_FRAGMENT, fsrc);
    if (!p->vs || !p->fs) {
        if (p->vs) vkDestroyShaderModule(s_dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(s_dev, p->fs, NULL);
        memset(p, 0, sizeof *p);
        return NULL;
    }
    s_prog_live++;
    if ((++s_prog_made % 100) == 0)
        NFS_LOG_DEBUG("graphics", "  [VK] " "%u shader programs compiled (%u live)\n", s_prog_made, s_prog_live);
    p->vkey = vkey;
    p->pkey = *pk;
    p->used = s_frame;
    p->hash = bucket;
    p->next = s_prog_head[bucket];
    s_prog_head[bucket] = (int)(p - s_prog) + 1;
    last = p;
    prog_rec_append(b, pk);
    return p;
}

#include "nv2a_vk_zero_source.h"
typedef struct {
    int      prog;
    uint32_t blend, bsrc, bdst, beq, cmask, depth, topo;
#ifdef __ANDROID__
    uint32_t alpha_test, zero_source, compact; /* fragment specialization constants, VkBool32 */
    uint32_t state[11], strides[16], formats[16];
#endif
} PipeKey;

typedef struct {
    PipeKey key;
    VkPipeline pipe;
    uint32_t hash;
    int next;
} PipeEnt;

#define VK_MAX_PIPE 4096
#define PIPE_BUCKETS 4096
static PipeEnt s_pipes[VK_MAX_PIPE];
static int s_pipe_head[PIPE_BUCKETS];
static int s_npipes;

static void pipes_forget_prog(int prog)
{
    int i;
    /* Rare (1024 live programs): drop every pipeline using it. */
    for (i = 0; i < s_npipes; i++) {
        PipeEnt *e = &s_pipes[i];
        if (e->pipe && e->key.prog == prog) {
            int *at = &s_pipe_head[e->hash], me = i + 1;
            while (*at) {
                if (*at == me) { *at = e->next; break; }
                at = &s_pipes[*at - 1].next;
            }
            garbage_add_pipe(e->pipe);               /* may still be in flight */
            e->pipe = VK_NULL_HANDLE;
        }
    }
}

static VkBlendFactor blend_factor(uint32_t v)
{
    switch (v) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(uint32_t v)
{
    switch (v) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

/* vkpipes.bin: the program by what generated it, and the pipeline's own
 * state. */
#define PIPE_REC_MAGIC 0x4C504B56u              /* "VKPL" */
typedef struct {
    uint32_t   magic, pad;
    uint64_t   vkey;
    Nv2aPshKey pk;
    uint32_t   blend, bsrc, bdst, beq, cmask, depth, topo;
} PipeRec;
static uint32_t s_pipes_unsaved;

static void pipe_rec_append(const PipeKey *k)
{
#ifdef __ANDROID__
    /* The desktop record omits baked vertex/depth/rasterizer state. SPIR-V
     * and the driver's pipeline cache still persist on Android. */
    (void)k;
    return;
#endif
    char path[256];
    PipeRec rec;
    FILE *f;
    if (s_prewarming || !cache_path(path, sizeof path, "vkpipes.bin"))
        return;
    memset(&rec, 0, sizeof rec);
    rec.magic = PIPE_REC_MAGIC;
    rec.vkey = s_prog[k->prog].vkey;
    rec.pk = s_prog[k->prog].pkey;
    rec.blend = k->blend; rec.bsrc = k->bsrc; rec.bdst = k->bdst; rec.beq = k->beq;
    rec.cmask = k->cmask; rec.depth = k->depth; rec.topo = k->topo;
    if ((f = fopen(path, "ab"))) {
        fwrite(&rec, sizeof rec, 1, f);
        fclose(f);
    }
}

#ifdef __ANDROID__
static VkCompareOp cmp_op(uint32_t v, uint32_t dflt);
static VkStencilOp stencil_op(uint32_t v);
/* Android bakes vertex formats/strides into PipeKey, not dynamic state. */
static uint32_t android_vertex_strides[16];
static VkFormat android_vertex_formats[16];
#endif
static VkPipeline pipe_get(const PipeKey *k)
{
    const uint32_t *w = (const uint32_t *)k;
    uint32_t h = 2166136261u, i;
    int e;
    PipeEnt *pe;
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkFormat cfmt = VK_FORMAT_B8G8R8A8_UNORM;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkProg *p = &s_prog[k->prog];

    for (i = 0; i < sizeof *k / 4; i++)
        h = (h ^ w[i]) * 16777619u;
    h &= PIPE_BUCKETS - 1;
    for (e = s_pipe_head[h]; e; e = s_pipes[e - 1].next)
        if (s_pipes[e - 1].pipe && !memcmp(&s_pipes[e - 1].key, k, sizeof *k))
            return s_pipes[e - 1].pipe;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = p->vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = p->fs;
#ifdef __ANDROID__
    if (k->compact) {
        if (!p->compact_attempted) {
            char source[4096];
            p->compact_attempted = 1;
            int bytes = nv2a_gl_psh_compact(&p->pkey, source, sizeof source);
            if (bytes >= 0) p->fs_compact = compile(GLSLANG_STAGE_FRAGMENT, source);
            NFS_LOG_INFO("graphics", "[VKCOMPACT] prog=%d bytes=%d compiled=%d\n",
                k->prog, bytes, p->fs_compact != VK_NULL_HANDLE);
        }
        if (p->fs_compact) st[1].module = p->fs_compact;
    }
#endif
    st[1].pName = "main";
#ifdef __ANDROID__
    VkBool32 specialization_values[2] = {k->alpha_test, k->zero_source};
    VkSpecializationMapEntry entries[2] = {{0, 0, sizeof(VkBool32)}, {1, sizeof(VkBool32), sizeof(VkBool32)}};
    VkSpecializationInfo specialization = {2, entries, sizeof specialization_values, specialization_values};
    st[1].pSpecializationInfo = &specialization;
#endif
    ia.topology = k->topo == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : k->topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                               : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    rs.depthClampEnable = s_have_depth_clamp ? VK_TRUE : VK_FALSE;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ba, 0, sizeof ba);
    ba.blendEnable = k->blend ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = blend_factor(k->bsrc);
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = blend_factor(k->bdst);
    ba.colorBlendOp = ba.alphaBlendOp = blend_op(k->beq);
    ba.colorWriteMask = k->cmask;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]);
    dy.pDynamicStates = dyn;
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &cfmt;
    if (k->depth) {
        rci.depthAttachmentFormat = s_depth_fmt;
        rci.stencilAttachmentFormat = s_depth_fmt;
    }
#ifdef __ANDROID__
    VkVertexInputBindingDescription bindings[16];
    VkVertexInputAttributeDescription attributes[16];
    for (i = 0; i < 16; i++) {
        bindings[i] = (VkVertexInputBindingDescription){ i, k->strides[i], VK_VERTEX_INPUT_RATE_VERTEX };
        attributes[i] = (VkVertexInputAttributeDescription){ i, i, (VkFormat)k->formats[i], 0 };
    }
    vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = 16;
    vi.pVertexBindingDescriptions = bindings;
    vi.pVertexAttributeDescriptions = attributes;
    ia.topology = (VkPrimitiveTopology)k->topo;
    rs.cullMode = !k->state[0] ? VK_CULL_MODE_NONE : k->state[1] == 0x404
        ? VK_CULL_MODE_FRONT_BIT : k->state[1] == 0x408
        ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
    rs.frontFace = k->state[2] == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    ds.depthTestEnable = k->depth && k->state[3];
    ds.depthWriteEnable = k->depth && k->state[4];
    ds.depthCompareOp = cmp_op(k->state[5], 0x203);
    ds.stencilTestEnable = k->depth && k->state[6];
    ds.front.failOp = stencil_op(k->state[7]);
    ds.front.depthFailOp = stencil_op(k->state[8]);
    ds.front.passOp = stencil_op(k->state[9]);
    ds.front.compareOp = cmp_op(k->state[10], 0x207);
    ds.back = ds.front;
    dy.dynamicStateCount = 6;
    ci.renderPass = android_render_pass(cfmt, k->depth, 0, 0);
#else
    ci.pNext = &rci;
#endif
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = s_layout;
    VT("vkCreateGraphicsPipelines prog %d blend %u cmask %X depth %u topo %u\n", k->prog, k->blend,
       k->cmask, k->depth, k->topo);
    if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
        NFS_LOG_ERROR("graphics", "  [VK] " "pipeline creation failed\n");
        return VK_NULL_HANDLE;
    }
    if (s_npipes == VK_MAX_PIPE) {
        NFS_LOG_ERROR("graphics", "  [VK] " "pipeline table full\n");
        return pipe;                          /* leaks; never seen in practice */
    }
    pe = &s_pipes[s_npipes];
    pe->key = *k;
    pe->pipe = pipe;
    pe->hash = h;
    pe->next = s_pipe_head[h];
    s_pipe_head[h] = ++s_npipes;
    s_pipes_unsaved++;
    pipe_rec_append(k);
    return pipe;
}

static VkProg *prog_find(uint64_t vkey, const Nv2aPshKey *pk)
{
    int i;
    for (i = s_prog_head[prog_bucket(vkey, pk)]; i; i = s_prog[i - 1].next) {
        VkProg *c = &s_prog[i - 1];
        if (c->vs && c->vkey == vkey && !memcmp(&c->pkey, pk, sizeof *pk))
            return c;
    }
    return NULL;
}

static void *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    void *d = NULL;
    long n;
    *size = 0;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        d = malloc((size_t)n);
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n)
            *size = (size_t)n;
        else { free(d); d = NULL; }
    }
    fclose(f);
    return d;
}

static void pcache_save(void)
{
    char path[256], tmp[272];
    size_t n = 0;
    void *d;
    FILE *f;
    if (!s_pcache || !cache_path(path, sizeof path, "vkpipecache.bin"))
        return;
    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, NULL) != VK_SUCCESS || !n)
        return;
    d = malloc(n);
    if (!d || vkGetPipelineCacheData(s_dev, s_pcache, &n, d) != VK_SUCCESS) { free(d); return; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if ((f = fopen(tmp, "wb"))) {
        int ok = fwrite(d, 1, n, f) == n;
        fclose(f);
        if (ok) {
            remove(path);                  /* FAT: rename does not replace */
            rename(tmp, path);
        }
    }
    free(d);
    s_pipes_unsaved = 0;
}

static void prewarm(void)
{
    char path[256];
    FILE *f;
    uint64_t t0 = hz_now();
    uint32_t nprog = 0, npipe = 0, bad = 0;
    ProgRec rec;
    PipeRec pr;

    spv_load();
    s_prewarming = 1;
    if (cache_path(path, sizeof path, "progcache.bin") && (f = fopen(path, "rb"))) {
        while (fread(&rec, sizeof rec, 1, f) == 1) {
            Nv2aRawBatch bb;
            if (rec.magic != PROG_REC_MAGIC || rec.slots > 136) { bad++; break; }
            prog_rec_batch(&rec, &bb, nprog);
            if (prog_get(&bb, &rec.pk))
                nprog++;
        }
        fclose(f);
    }
#ifndef __ANDROID__
    if (cache_path(path, sizeof path, "vkpipes.bin") && (f = fopen(path, "rb"))) {
        while (fread(&pr, sizeof pr, 1, f) == 1) {
            VkProg *p;
            PipeKey k;
            if (pr.magic != PIPE_REC_MAGIC) { bad++; break; }
            if (!(p = prog_find(pr.vkey, &pr.pk)))
                continue;
            memset(&k, 0, sizeof k);
            k.prog = (int)(p - s_prog);
            k.blend = pr.blend; k.bsrc = pr.bsrc; k.bdst = pr.bdst; k.beq = pr.beq;
            k.cmask = pr.cmask; k.depth = pr.depth; k.topo = pr.topo;
            if (pipe_get(&k))
                npipe++;
        }
        fclose(f);
    }
#endif
    s_prewarming = 0;
    NFS_LOG_DEBUG("graphics", "  [VK] prewarm: %u programs (%u SPIR-V from cache), %u pipelines in %.0f ms%s\n",
            nprog, s_spv_hits, npipe, (hz_now() - t0) / 1e6, bad ? " (a file ends in a bad record)" : "");
    if (s_pipes_unsaved)
        pcache_save();
}

/* ── Context ──────────────────────────────────────────────────────── */

static int create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[16];
    VkPresentModeKHR modes[8], mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t nf = 16, nm = 8, i;
    VkResult result;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };

    result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pd, s_surface, &caps);
    if (result != VK_SUCCESS) {
        NFS_LOG_ERROR("graphics", "  [VK] " "surface capabilities failed: %d\n", result);
        return 0;
    }
    if (!caps.currentExtent.width || !caps.currentExtent.height)
        return 0;
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(s_pd, s_surface, &nf, fmts);
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || !nf) {
        NFS_LOG_ERROR("graphics", "  [VK] " "surface formats failed: %d\n", result);
        return 0;
    }
    result = vkGetPhysicalDeviceSurfacePresentModesKHR(s_pd, s_surface, &nm, modes);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        NFS_LOG_ERROR("graphics", "  [VK] " "surface present modes failed: %d\n", result);
        return 0;
    }
    ci.imageColorSpace = fmts[0].colorSpace;
    s_sc_format = fmts[0].format;
    for (i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            s_sc_format = fmts[i].format;
            ci.imageColorSpace = fmts[i].colorSpace;
            break;
        }
    /* The game paces itself (vblank emulation): presenting must not block
     * it. Horizon's immediate mode does not tear (nvnflinger composes). */
    for (i = 0; i < nm; i++)
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
    for (i = 0; i < nm && mode == VK_PRESENT_MODE_FIFO_KHR; i++)
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
    s_sc_extent = caps.currentExtent;
    if (s_sc_extent.width == 0xFFFFFFFFu) {
        s_sc_extent.width = 1280;
        s_sc_extent.height = 720;
    }
    ci.surface = s_surface;
    ci.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount)
        ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = s_sc_format;
    s_sc_logical_extent = s_sc_extent;
    s_sc_rotation = 0;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = caps.currentTransform;
#ifdef __ANDROID__
    /* Legacy output is upright landscape. Native pre-rotation must also
     * rotate the pixels in the existing final pass, not only this flag. */
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (s_android_prerotate < 0) {
        char property[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.nfsu.prerotate", property);
        s_android_prerotate = present_rotation_requested(property);
    }
    if (s_android_prerotate && !s_android_prerotate_failed
        && (caps.supportedTransforms & caps.currentTransform)
        && (caps.currentTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR || present_rotation(caps.currentTransform))) {
        ci.preTransform = caps.currentTransform;
        s_sc_rotation = present_rotation(caps.currentTransform);
        s_sc_extent = present_physical_extent(s_sc_logical_extent, s_sc_rotation);
    }
#endif
    ci.imageExtent = s_sc_extent;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = s_swapchain;
    {
        VkSwapchainKHR sc;
        result = vkCreateSwapchainKHR(s_dev, &ci, NULL, &sc);
#ifdef __ANDROID__
        if (result != VK_SUCCESS && s_sc_rotation) {
            NFS_LOG_WARN("graphics", "[VKROT] swapchain failed=%d; restoring legacy presentation\n", result);
            s_android_prerotate_failed = 1;
            s_sc_rotation = 0;
            s_sc_extent = s_sc_logical_extent;
            ci.imageExtent = s_sc_extent;
            ci.preTransform = caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
            /* Even a failed creation can retire oldSwapchain. The Android
             * rebuild loop releases the old surface/chain before retrying. */
            if (s_swapchain) return 0;
            result = vkCreateSwapchainKHR(s_dev, &ci, NULL, &sc);
        }
#endif
        if (result != VK_SUCCESS) {
            NFS_LOG_ERROR("graphics", "  [VK] " "swapchain creation failed: %d\n", result);
            return 0;
        }
        for (i = 0; i < 8; i++) {
#ifdef __ANDROID__
            android_framebuffer_retire_view(s_sc_views[i], NULL);
#endif
            if (s_sc_views[i]) vkDestroyImageView(s_dev, s_sc_views[i], NULL);
            s_sc_views[i] = VK_NULL_HANDLE;
#ifdef __ANDROID__
            if (s_sc_rendered[i]) vkDestroySemaphore(s_dev, s_sc_rendered[i], NULL);
            s_sc_rendered[i] = VK_NULL_HANDLE;
#endif
        }
        if (s_swapchain)
            vkDestroySwapchainKHR(s_dev, s_swapchain, NULL);
        s_swapchain = sc;
    }
    s_sc_count = 8;
    result = vkGetSwapchainImagesKHR(s_dev, s_swapchain, &s_sc_count, s_sc_images);
    if (result != VK_SUCCESS || !s_sc_count) {
        NFS_LOG_ERROR("graphics", "  [VK] " "swapchain images failed: %d\n", result);
        return 0;
    }
    for (i = 0; i < s_sc_count; i++) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
#ifdef __ANDROID__
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        result = vkCreateSemaphore(s_dev, &sci, NULL, &s_sc_rendered[i]);
        if (result != VK_SUCCESS) {
            NFS_LOG_ERROR("graphics", "  [VK] " "presentation semaphore creation failed: %d\n", result);
            return 0;
        }
#endif
        vi.image = s_sc_images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = s_sc_format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vi, NULL, &s_sc_views[i]) != VK_SUCCESS)
            s_sc_views[i] = VK_NULL_HANDLE;     /* that image falls back to the blit */
    }
    NFS_LOG_DEBUG("graphics", "  [VK] swapchain %ux%u, %u images, format %d, present mode %d\n",
            s_sc_extent.width, s_sc_extent.height, s_sc_count, s_sc_format, mode);
#ifdef __ANDROID__
    NFS_LOG_INFO("graphics", "[VKROT] requested=%d failed=%d current=%u selected=%u rotation=%u logical=%ux%u buffer=%ux%u\n",
        s_android_prerotate, s_android_prerotate_failed, caps.currentTransform, ci.preTransform, s_sc_rotation,
        s_sc_logical_extent.width, s_sc_logical_extent.height, s_sc_extent.width, s_sc_extent.height);
    xbox_video_set_output_size(s_sc_logical_extent.width, s_sc_logical_extent.height);
    NFS_LOG_INFO("graphics", "[WIDE] adaptive=%d output=%ux%u aspect=%.6f\n",
        xbox_video_adaptive_widescreen(), s_sc_logical_extent.width, s_sc_logical_extent.height,
        xbox_video_output_aspect());
#endif
    return 1;
}

#ifdef __ANDROID__
/* These helpers run before acquiring an image. The recording frame contains
 * guest rendering only; no command in it references the presentation images. */
static void android_presentation_idle(void)
{
    uint32_t i, j;
    vkDeviceWaitIdle(s_dev);
    /* Completed command buffers can still own framebuffers referencing the
     * old swapchain views. The recording frame owns guest targets only. */
    for (i = 0; i < VK_FRAMES; i++) {
        Frame *f = &s_fr[i];
        if (!f->submitted) continue;
        for (j = 0; j < f->nframebuffers; j++)
            vkDestroyFramebuffer(s_dev, f->framebuffers[j], NULL);
        f->nframebuffers = 0;
    }
}

static void android_release_presentation(void)
{
    uint32_t i;
    android_presentation_idle();
    for (i = 0; i < 8; i++) {
        android_framebuffer_retire_view(s_sc_views[i], NULL);
        if (s_sc_views[i]) vkDestroyImageView(s_dev, s_sc_views[i], NULL);
        s_sc_views[i] = VK_NULL_HANDLE;
        if (s_sc_rendered[i]) vkDestroySemaphore(s_dev, s_sc_rendered[i], NULL);
        s_sc_rendered[i] = VK_NULL_HANDLE;
    }
    if (s_swapchain) vkDestroySwapchainKHR(s_dev, s_swapchain, NULL);
    s_swapchain = VK_NULL_HANDLE;
    s_sc_count = 0;
    if (s_surface) vkDestroySurfaceKHR(s_inst, s_surface, NULL);
    s_surface = VK_NULL_HANDLE;
    s_android_present = ANDROID_WAIT_SURFACE;
}

static int android_create_surface(void)
{
    PFN_vkCreateAndroidSurfaceKHR create = (PFN_vkCreateAndroidSurfaceKHR)
        vkGetInstanceProcAddr(s_inst, "vkCreateAndroidSurfaceKHR");
    VkAndroidSurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
    ci.window = s_android_window.window;
    return create && create(s_inst, &ci, NULL, &s_surface) == VK_SUCCESS;
}

static void android_prepare_presentation(void)
{
    for (;;) {
        AndroidHostWindow window;
        if (!android_host_acquire_window(&window, 0)) {
            if (s_surface) android_release_presentation();
            android_host_release_window(&s_android_window);
            if (!android_host_acquire_window(&window, 1)) _exit(0);
        }
        if (window.generation != s_android_window.generation) {
            android_release_presentation();
            android_host_release_window(&s_android_window);
            s_android_window = window;
            s_android_present = ANDROID_REBUILD_SURFACE;
        } else {
            if (window.width != s_android_window.width || window.height != s_android_window.height) {
                s_android_window.width = window.width;
                s_android_window.height = window.height;
                if (s_android_present == ANDROID_PRESENT_READY)
                    s_android_present = ANDROID_REBUILD_SWAPCHAIN;
            }
            android_host_release_window(&window);
        }
        if (s_android_present == ANDROID_PRESENT_READY) return;
        if (s_android_present == ANDROID_REBUILD_SURFACE)
            android_release_presentation();
        if (!s_surface && !android_create_surface()) {
            NFS_LOG_ERROR("graphics", "  [VK] " "Android surface creation failed\n");
            SDL_Delay(100);
            continue;
        }
        android_presentation_idle();
        if (create_swapchain()) {
            NFS_LOG_INFO("graphics", "  [VK] " "Android presentation restored: generation=%llu size=%ux%u\n",
                 (unsigned long long)s_android_window.generation,
                 s_sc_extent.width, s_sc_extent.height);
            s_android_present = ANDROID_PRESENT_READY;
            return;
        }
        s_android_present = ANDROID_REBUILD_SURFACE;
        SDL_Delay(100); /* Failed driver operation; host events remain serviced. */
    }
}
#endif

static int ready(void)
{
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    const char *iext[8];
    uint32_t niext = 0, n, i;
    VkPhysicalDevice pds[8];
    VkPhysicalDeviceProperties pp;
    VkQueueFamilyProperties qf[8];
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT fvi =
        { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT feds =
        { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceFeatures have;
    const char *dext[4];
    uint32_t ndext = 0;
    const char *layers[1];
    uint32_t nlayers = 0;

    if (s_state)
        return s_state > 0;
    s_state = -1;
    s_trace = getenv("RECOMP_GL_TRACE") != NULL;
#ifdef NFSU_USE_ZLOG
    /* The Android log level is configured before the renderer starts. */
    s_hitch_timing = nfs_log_enabled("graphics", NFS_LOG_LEVEL_DEBUG);
#endif
    {
        const char *e = getenv("RECOMP_VK_TRACE");
        s_vtrace = e ? atoi(e) : 0;
    }
    nv2a_shader_vk = 1;
    glslang_initialize_process();

    iext[niext++] = VK_KHR_SURFACE_EXTENSION_NAME;
#if defined(__SWITCH__)
    iext[niext++] = VK_NN_VI_SURFACE_EXTENSION_NAME;
#else
    {
        const char *e = getenv("RECOMP_VK_HEADLESS");
        const char *drv = getenv("SDL_VIDEODRIVER");
        s_headless = (e && *e == '1') || (drv && !strcmp(drv, "offscreen"));
        if (!s_headless) {
#ifdef __ANDROID__
            s_win = android_host_window();
            {
#else
            if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
                s_headless = 1;
            } else {
                s_win = SDL_CreateWindow("NV2A (Vulkan)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                         1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
#endif
                if (!s_win) {
                    s_headless = 1;
                } else {
                    unsigned int ne = 0;
                    const char *names[8];
                    SDL_Vulkan_GetInstanceExtensions(s_win, &ne, NULL);
                    if (ne > 6) ne = 6;
                    SDL_Vulkan_GetInstanceExtensions(s_win, &ne, names);
                    niext = 0;
                    for (i = 0; i < ne; i++)
                        iext[niext++] = names[i];
                }
            }
        }
        if (s_headless)
            niext = 0;
    }
    {
        const char *v = getenv("RECOMP_VK_VALIDATION");
        if (v && *v == '1')
            layers[nlayers++] = "VK_LAYER_KHRONOS_validation";
    }
#endif
    ai.pApplicationName = "nfsu2x";
    ai.pEngineName = "xboxrecomp";
#ifdef __ANDROID__
    ai.apiVersion = VK_API_VERSION_1_1;
#else
    ai.apiVersion = VK_API_VERSION_1_3;
#endif
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = niext;
    ici.ppEnabledExtensionNames = iext;
    ici.enabledLayerCount = nlayers;
    ici.ppEnabledLayerNames = layers;
    if (vkCreateInstance(&ici, NULL, &s_inst) != VK_SUCCESS) {
        NFS_LOG_ERROR("graphics", "  [VK] " "vkCreateInstance failed\n");
        return 0;
    }
    n = 8;
    if (vkEnumeratePhysicalDevices(s_inst, &n, pds) != VK_SUCCESS || !n) {
        NFS_LOG_ERROR("graphics", "  [VK] " "no Vulkan device\n");
        return 0;
    }
    s_pd = pds[0];
    vkGetPhysicalDeviceProperties(s_pd, &pp);
    NFS_LOG_INFO("graphics", "  [VK] %s, Vulkan %u.%u.%u\n", pp.deviceName, VK_API_VERSION_MAJOR(pp.apiVersion),
            VK_API_VERSION_MINOR(pp.apiVersion), VK_API_VERSION_PATCH(pp.apiVersion));
    s_gpu_period = pp.limits.timestampPeriod;
    s_ubo_align = pp.limits.minUniformBufferOffsetAlignment;
    s_ubo_range = pp.limits.maxUniformBufferRange;
#ifdef __ANDROID__
    {
        char property[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.nfsu.dynamic_desc", property);
        int requested = !strcmp(property, "1");
        s_android_dynamic_descriptors = requested && pp.limits.maxDescriptorSetUniformBuffersDynamic >= 3;
        NFS_LOG_INFO("graphics", "[VKDYN] requested=%d dynamic_limit=%u active=%d (startup only)\n",
            requested, pp.limits.maxDescriptorSetUniformBuffersDynamic, s_android_dynamic_descriptors);
    }
#endif
    {
        const char *e = getenv("RECOMP_GL_SCALE");
        double k = e ? strtod(e, NULL) : 1.0;
        uint32_t m = pp.limits.maxImageDimension2D;
        if (pp.limits.maxFramebufferWidth < m) m = pp.limits.maxFramebufferWidth;
        if (pp.limits.maxFramebufferHeight < m) m = pp.limits.maxFramebufferHeight;
        s_max_size = m ? m : 4096;
        if (!(k > 0.0)) k = 1.0;                    /* unset, 0 or garbage */
        s_scale = k < 0.5 ? 0.5 : k > 4.0 ? 4.0 : k;
        e = getenv("RECOMP_VK_SQUARE");
        s_square_env = xbox_video_widescreen() && !(e && *e == '0');
        e = getenv("RECOMP_GL_SCALE_X");
        k = e ? strtod(e, NULL) : 0.0;
        if (k > 0.0)
            s_square_env = 0;
        s_square = s_square_env && nv2a_vk_square;
        if (k > 0.0)
            s_xratio = (k < 0.5 ? 0.5 : k > 4.0 * 4.0 / 3.0 ? 4.0 * 4.0 / 3.0 : k) / s_scale;
        s_scale_x = s_scale * s_xratio;
        if (s_scale != 1.0 || s_scale_x != 1.0 || s_square)
            NFS_LOG_DEBUG("graphics", "  [VK] rendering at %g x %g (RECOMP_GL_SCALE[_X])%s, surfaces up to %u\n",
                    s_scale_x, s_scale, s_square ? ", square pixels" : "", s_max_size);
    }
    if (s_ubo_align < 16) s_ubo_align = 16;
    vkGetPhysicalDeviceMemoryProperties(s_pd, &s_memprops);
    vkGetPhysicalDeviceFeatures(s_pd, &have);
    s_have_bc = have.textureCompressionBC;
    s_have_depth_clamp = have.depthClamp;
    {
        const char *e = getenv("RECOMP_VK_MIPS");
        s_mips = !(e && *e == '0');
        e = getenv("RECOMP_VK_ANISO");
        if (e)
            s_aniso = (float)atof(e);
        e = getenv("RECOMP_VK_LOD_BIAS");
        if (e)
            s_lod_bias = (float)atof(e);
        if (s_lod_bias < -pp.limits.maxSamplerLodBias) s_lod_bias = -pp.limits.maxSamplerLodBias;
        if (s_lod_bias > pp.limits.maxSamplerLodBias) s_lod_bias = pp.limits.maxSamplerLodBias;
        if (!have.samplerAnisotropy || !s_mips || !(s_aniso > 1.0f))
            s_aniso = 1.0f;
        if (s_aniso > pp.limits.maxSamplerAnisotropy)
            s_aniso = pp.limits.maxSamplerAnisotropy;
    }
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_pd, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            s_depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
        {
            const char *e = getenv("RECOMP_GL_DXT");
            if (e && *e == '0')
                s_have_bc = 0;
        }
    }

    n = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(s_pd, &n, qf);
    for (s_qfam = 0; s_qfam < n; s_qfam++)
        if (qf[s_qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            break;
    if (s_qfam == n) {
        NFS_LOG_ERROR("graphics", "  [VK] " "no graphics queue\n");
        return 0;
    }

#if defined(__SWITCH__)
    {
        NWindow *win = nwindowGetDefault();
        VkViSurfaceCreateInfoNN sci = { VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN };
        nwindowSetDimensions(win, 1280, 720);
        sci.window = win;
        if (vkCreateViSurfaceNN(s_inst, &sci, NULL, &s_surface) != VK_SUCCESS) {
            NFS_LOG_ERROR("graphics", "  [VK] " "vkCreateViSurfaceNN failed\n");
            return 0;
        }
    }
#else
#ifdef __ANDROID__
    if (!s_headless && (!android_host_acquire_window(&s_android_window, 1) || !android_create_surface())) {
#else
    if (!s_headless && !SDL_Vulkan_CreateSurface(s_win, s_inst, &s_surface)) {
#endif
        NFS_LOG_ERROR("graphics", "  [VK] " "SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        s_headless = 1;
    }
#endif

    {
        const char *profile = getenv("RECOMP_VK_GPU_PROFILE");
#ifdef __ANDROID__
        char property[PROP_VALUE_MAX];
        if (!profile && __system_property_get("debug.nfsu.gpu_profile", property) > 0)
            profile = property;
#endif
        s_gpu_bits = qf[s_qfam].timestampValidBits;
        s_gpu_profile = 0;
        if (profile && s_gpu_bits && s_gpu_period > 0) {
            if (!strcmp(profile, "1")) s_gpu_profile = 1;
            if (!strcmp(profile, "2")) s_gpu_profile = 2;
        }
        const char *cube_profile = getenv("RECOMP_VK_CUBE_PROFILE");
#ifdef __ANDROID__
        char cube_property[PROP_VALUE_MAX] = {0};
        if (!cube_profile && __system_property_get("debug.nfsu.cube_profile", cube_property) > 0)
            cube_profile = cube_property;
#endif
        s_gpu_cube_profile = s_gpu_profile == 1 && cube_profile && !strcmp(cube_profile, "1");
        NFS_LOG_INFO("graphics", "[GPU] timestamps=%d valid_bits=%u period_ns=%g mode=%d pass_timestamps=%d cube_timestamps=%d\n",
            s_gpu_profile != 0, s_gpu_bits, (double)s_gpu_period,
            s_gpu_profile, s_gpu_profile == 1, s_gpu_cube_profile);
    }
    qci.queueFamilyIndex = s_qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    f13.dynamicRendering = VK_TRUE;
    fvi.vertexInputDynamicState = VK_TRUE;
    feds.extendedDynamicState = VK_TRUE;
    f13.pNext = &fvi;
#ifndef __ANDROID__
    f2.pNext = &f13;
#endif
    f2.features.textureCompressionBC = s_have_bc ? VK_TRUE : VK_FALSE;
    f2.features.depthClamp = s_have_depth_clamp ? VK_TRUE : VK_FALSE;
    f2.features.samplerAnisotropy = s_aniso > 1.0f ? VK_TRUE : VK_FALSE;
    if (!s_headless)
        dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#ifdef __ANDROID__
    uint32_t push_limit = 0;
    int push_requested = android_push_requested();
    int push_supported = android_push_supported(s_pd, &push_limit);
    s_android_native_push = push_requested && push_supported && !s_android_dynamic_descriptors;
    if (s_android_native_push)
        dext[ndext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
#else
    dext[ndext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    dext[ndext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
#endif
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = ndext;
    dci.ppEnabledExtensionNames = dext;
    (void)feds;
    VkResult device_result = vkCreateDevice(s_pd, &dci, NULL, &s_dev);
#ifdef __ANDROID__
    if (device_result != VK_SUCCESS && s_android_native_push) {
        NFS_LOG_WARN("graphics", "[VKDESC] native device creation failed (%d); retrying fallback\n", device_result);
        /* On Android the optional push extension was appended last. */
        dci.enabledExtensionCount = --ndext;
        s_android_native_push = 0;
        device_result = vkCreateDevice(s_pd, &dci, NULL, &s_dev);
    }
#endif
    if (device_result != VK_SUCCESS) {
        NFS_LOG_ERROR("graphics", "  [VK] " "vkCreateDevice failed (needs push descriptors, dynamic vertex input, Vulkan 1.3)\n");
        return 0;
    }
    vkGetDeviceQueue(s_dev, s_qfam, 0, &s_queue);
#define GET(p, name) p = (void *)vkGetDeviceProcAddr(s_dev, name); if (!p) { NFS_LOG_ERROR("graphics", "missing %s\n", name); return 0; }
#ifdef __ANDROID__
    p_push_desc = android_push_descriptors;
    if (s_android_dynamic_descriptors) p_push_desc = android_dynamic_descriptors;
    if (s_android_native_push) {
        PFN_vkCmdPushDescriptorSetKHR native_push =
            (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(s_dev, "vkCmdPushDescriptorSetKHR");
        if (native_push) p_push_desc = native_push;
        else {
            s_android_native_push = 0;
            NFS_LOG_WARN("graphics", "[VKDESC] native function missing; retaining descriptor-set fallback\n");
        }
    }
    NFS_LOG_INFO("graphics", "[VKDESC] requested=%d supported=%d max_push=%u native=%d\n",
        push_requested, push_supported, push_limit, s_android_native_push);
    int reuse_requested = android_descriptor_reuse_requested();
    s_android_descriptor_reuse = reuse_requested && !s_android_dynamic_descriptors && !s_android_native_push;
    NFS_LOG_INFO("graphics", "[VKSET] requested=%d active=%d (startup only)\n",
        reuse_requested, s_android_descriptor_reuse);
    int contents_requested = android_descriptor_contents_requested();
    s_android_descriptor_contents = s_android_descriptor_reuse ? contents_requested : 0;
    NFS_LOG_INFO("graphics", "[VKCONT] requested=%d active=%d (startup only)\n",
        contents_requested, s_android_descriptor_contents);
    p_begin_rendering = android_begin_rendering;
    p_end_rendering = android_end_rendering;
#else
    GET(p_push_desc, "vkCmdPushDescriptorSetKHR");
    GET(p_vertex_input, "vkCmdSetVertexInputEXT");
    GET(p_begin_rendering, "vkCmdBeginRendering");
    GET(p_end_rendering, "vkCmdEndRendering");
    GET(p_cull_mode, "vkCmdSetCullMode");
    GET(p_front_face, "vkCmdSetFrontFace");
    GET(p_topology, "vkCmdSetPrimitiveTopology");
    GET(p_depth_test, "vkCmdSetDepthTestEnable");
    GET(p_depth_write, "vkCmdSetDepthWriteEnable");
    GET(p_depth_op, "vkCmdSetDepthCompareOp");
    GET(p_stencil_test, "vkCmdSetStencilTestEnable");
    GET(p_stencil_op, "vkCmdSetStencilOp");
#endif
#undef GET

    if (!s_headless && !create_swapchain()) {
        NFS_LOG_ERROR("graphics", "  [VK] " "swapchain creation failed; running headless\n");
        s_headless = 1;
    }

    {
        VkDescriptorSetLayoutBinding b[7];
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkPipelineCacheCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        memset(b, 0, sizeof b);
        for (i = 0; i < 7; i++) {
            b[i].binding = i;
            b[i].descriptorCount = 1;
            b[i].descriptorType = i < 2 || i == 6 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                  : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
#ifdef __ANDROID__
            if (s_android_dynamic_descriptors && (i < 2 || i == 6))
                b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
#endif
            b[i].stageFlags = i == 0 || i == 6 ? VK_SHADER_STAGE_VERTEX_BIT
                                               : VK_SHADER_STAGE_FRAGMENT_BIT;
        }
#ifdef __ANDROID__
        lci.flags = android_descriptor_layout_flags();
#else
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
#endif
        lci.bindingCount = 7;
        lci.pBindings = b;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_dsl) != VK_SUCCESS)
            return 0;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_dsl;
        if (vkCreatePipelineLayout(s_dev, &pli, NULL, &s_layout) != VK_SUCCESS)
            return 0;
        {
            char path[256];
            size_t n = 0;
            void *d = cache_path(path, sizeof path, "vkpipecache.bin") ? read_file(path, &n) : NULL;
            pci.initialDataSize = n;
            pci.pInitialData = d;
            if (vkCreatePipelineCache(s_dev, &pci, NULL, &s_pcache) != VK_SUCCESS) {
                pci.initialDataSize = 0;       /* another driver's or a damaged file */
                pci.pInitialData = NULL;
                vkCreatePipelineCache(s_dev, &pci, NULL, &s_pcache);
            }
            if (n)
                NFS_LOG_DEBUG("graphics", "  [VK] pipeline cache: %u KB from %s\n", (unsigned)(n >> 10), path);
            free(d);
        }
    }

    for (i = 0; i < VK_FRAMES; i++) {
        Frame *f = &s_fr[i];
        VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryRequirements rq;
        cpi.queueFamilyIndex = s_qfam;
        vkCreateCommandPool(s_dev, &cpi, NULL, &f->pool);
        cai.commandPool = f->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = VK_CBS;
        if (vkAllocateCommandBuffers(s_dev, &cai, f->cbs) != VK_SUCCESS)
            return 0;
        if (s_gpu_profile) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = gpu_timestamp_query_count(s_gpu_profile, s_gpu_cube_profile);
            if (vkCreateQueryPool(s_dev, &qi, NULL, &f->gpu_queries) != VK_SUCCESS) {
                f->gpu_queries = VK_NULL_HANDLE;
                NFS_LOG_WARN("graphics", "[GPU] timestamp pool unavailable\n");
            }
        }
        vkCreateFence(s_dev, &fci, NULL, &f->fence);
        vkCreateSemaphore(s_dev, &sci, NULL, &f->acquired);
#ifndef __ANDROID__
        vkCreateSemaphore(s_dev, &sci, NULL, &f->rendered);
#endif
        bci.size = RING_BYTES;
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(s_dev, &bci, NULL, &f->ring) != VK_SUCCESS)
            return 0;
        vkGetBufferMemoryRequirements(s_dev, f->ring, &rq);
        f->ring_mem = alloc_mem(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!f->ring_mem || vkBindBufferMemory(s_dev, f->ring, f->ring_mem, 0) != VK_SUCCESS ||
            vkMapMemory(s_dev, f->ring_mem, 0, RING_BYTES, 0, (void **)&f->ring_ptr) != VK_SUCCESS) {
            NFS_LOG_ERROR("graphics", "  [VK] " "frame ring allocation failed\n");
            return 0;
        }
    }
    s_fi = 0;
    frame_begin();
    if (!make_image(1, 1, VK_FORMAT_B8G8R8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &s_dummy_img, &s_dummy_view, &s_dummy_mem))
        return 0;
    clear_image_color(s_dummy_img, 0, 0, 0, 0);
    if (!make_image_n(1, 1, 6, VK_FORMAT_B8G8R8A8_UNORM,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, &s_dummy_cube_img, &s_dummy_cube_view,
                      &s_dummy_cube_mem))
        return 0;
    clear_image_color(s_dummy_cube_img, 0, 0, 0, 0);
    s_state = 1;
#ifdef __ANDROID__
    /* Honor ADB overrides before the first draw, including an explicit 0. */
    scene_instance_poll();
#endif
    NFS_LOG_DEBUG("graphics", "  [VK] ready%s: BC %s, depth %s, depth clamp %s, UBO align %u,"
            " mips %s (bias %g), aniso %gx, FXAA %s\n",
            s_headless ? " (headless)" : "", s_have_bc ? "yes" : "no",
            s_depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8",
            s_have_depth_clamp ? "yes" : "no", (unsigned)s_ubo_align,
            s_mips ? "yes" : "no", s_lod_bias, s_aniso, fxaa_on() ? "on" : "off");
    prewarm();
    return 1;
}

#include "nv2a_vk_submit.h"

/* ── Render state ─────────────────────────────────────────────────── */

static float byte_f(uint32_t v, int shift) { return (float)((v >> shift) & 0xFF) / 255.0f; }
static void argb_vec4(uint32_t v, float out[4])
{
    out[0] = byte_f(v, 16); out[1] = byte_f(v, 8);
    out[2] = byte_f(v, 0);  out[3] = byte_f(v, 24);
}

static VkCompareOp cmp_op(uint32_t v, uint32_t dflt)
{
    if (!v) v = dflt;
    if (v < 0x200 || v > 0x207) v = dflt;
    return (VkCompareOp)(v - 0x200);
}

static VkStencilOp stencil_op(uint32_t v)
{
    switch (v) {
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;         /* KEEP, and 0 (never set) */
    }
}

/* Dynamic state for a draw, set only when it changed. */
typedef struct {
    uint32_t cull, cullmode, front, topo;
    uint32_t dtest, dwrite, dop;
    uint32_t stest, sfail, szfail, spass, sop, smask, swrite, sref;
    uint32_t bcolor;
} DynState;
static DynState s_dyn;

#ifdef __ANDROID__
#include "nv2a_vk_dynamic_state.h"
static uint64_t s_android_state_draws, s_android_state_emitted, s_android_state_redundant;

/* Live comparison; both modes count redundant effective values. Disabled
 * retains the original four commands on every draw. No per-draw clocks. */
static int android_state_cache_enabled(void)
{
    static int enabled = -1;
    static uint32_t checked;
    if (enabled < 0 || s_frame - checked >= 300) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_STATE_CACHE");
        if (!value && __system_property_get("debug.nfsu.state_cache", property) > 0)
            value = property;
        int next = !value || !*value || !strcmp(value, "1");
        NFS_LOG_INFO("performance", "[VKSTATE] cache=%d next_cache=%d frame=%u draws=%llu requested=%llu emitted=%llu redundant=%llu\n",
            enabled < 0 ? next : enabled, next, s_frame,
            (unsigned long long)s_android_state_draws,
            (unsigned long long)(s_android_state_draws * 4),
            (unsigned long long)s_android_state_emitted,
            (unsigned long long)s_android_state_redundant);
        if (enabled != next) s_dyn_valid = 0;
        enabled = next;
        checked = s_frame;
        s_android_state_draws = s_android_state_emitted = s_android_state_redundant = 0;
    }
    return enabled;
}
#endif

static void apply_dynamic(const uint32_t *r, int has_depth, VkPrimitiveTopology topo)
{
#ifdef __ANDROID__
    VkDynamicStateWrites writes = android_apply_dynamic(r, android_state_cache_enabled());
    s_android_state_draws++;
    s_android_state_emitted += dynamic_state_write_count(writes.emitted);
    s_android_state_redundant += 4 - dynamic_state_write_count(writes.needed);
    return;
#endif
    DynState d;
    memset(&d, 0, sizeof d);
    d.cull = r[0x308 / 4] != 0;
    d.cullmode = r[0x39C / 4];
    d.front = r[0x3A0 / 4];
    d.topo = (uint32_t)topo;
    d.dtest = has_depth && r[0x30C / 4];
    d.dwrite = has_depth && r[0x35C / 4];
    d.dop = r[0x354 / 4];
    d.stest = has_depth && r[0x32C / 4];
    if (d.stest) {
        d.sfail = r[0x370 / 4]; d.szfail = r[0x374 / 4]; d.spass = r[0x378 / 4];
        d.sop = r[0x364 / 4]; d.smask = r[0x36C / 4] & 0xFF; d.swrite = r[0x360 / 4] & 0xFF;
        d.sref = r[0x368 / 4] & 0xFF;
    }
    d.bcolor = r[0x34C / 4];
    if (s_dyn_valid && !memcmp(&d, &s_dyn, sizeof d))
        return;
    if (!s_dyn_valid || d.cull != s_dyn.cull || d.cullmode != s_dyn.cullmode) {
        VkCullModeFlags cm = VK_CULL_MODE_NONE;
        if (d.cull)
            cm = d.cullmode == 0x404 ? VK_CULL_MODE_FRONT_BIT
               : d.cullmode == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
        p_cull_mode(s_cb, cm);
    }
    if (!s_dyn_valid || d.front != s_dyn.front)
        /* NV2A winding is as seen on screen, rows top-first -- Vulkan's
         * framebuffer orientation, so CW is CW. nv2a_gl swaps because its
         * window y runs the other way. Swapped here too, every culled draw
         * (29 a frame in the main menu: headlight glass, grille) lost its
         * front faces and kept its back ones. */
        p_front_face(s_cb, d.front == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    if (!s_dyn_valid || d.topo != s_dyn.topo)
        p_topology(s_cb, topo);
    if (!s_dyn_valid || d.dtest != s_dyn.dtest) p_depth_test(s_cb, d.dtest);
    if (!s_dyn_valid || d.dwrite != s_dyn.dwrite) p_depth_write(s_cb, d.dwrite);
    if (!s_dyn_valid || d.dop != s_dyn.dop) p_depth_op(s_cb, cmp_op(d.dop, 0x203));
    if (!s_dyn_valid || d.stest != s_dyn.stest) p_stencil_test(s_cb, d.stest);
    if (!s_dyn_valid || memcmp(&d.sfail, &s_dyn.sfail, 7 * sizeof(uint32_t))) {
        p_stencil_op(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_op(d.sfail), stencil_op(d.spass),
                     stencil_op(d.szfail), cmp_op(d.sop, 0x207));
        vkCmdSetStencilCompareMask(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.smask);
        vkCmdSetStencilWriteMask(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.swrite);
        vkCmdSetStencilReference(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sref);
    }
    if (!s_dyn_valid || d.bcolor != s_dyn.bcolor) {
        float bc[4];
        argb_vec4(d.bcolor, bc);
        vkCmdSetBlendConstants(s_cb, bc);
    }
    s_dyn = d;
    s_dyn_valid = 1;
}

static void psh_key(const uint32_t *r, Nv2aPshKey *k)
{
    int i;
    memset(k, 0, sizeof *k);
    for (i = 0; i < 8; i++) {
        k->color_icw[i] = r[0xAC0 / 4 + i];
        k->color_ocw[i] = r[0x1E40 / 4 + i];
        k->alpha_icw[i] = r[0x260 / 4 + i];
        k->alpha_ocw[i] = r[0xAA0 / 4 + i];
    }
    k->control = r[0x1E60 / 4];
    k->final0 = r[0x288 / 4];
    k->final1 = r[0x28C / 4];
    k->shader_program = r[0x1E70 / 4];
    k->other_input = r[0x1E78 / 4];
}

static uint32_t zmax_of(const uint32_t *r)
{
    return (((r[0x208 / 4] >> 4) & 0xF) == 1) ? 0xFFFFu : 0xFFFFFFu;
}

/* NV097 primitive -> Vulkan topology and (possibly rewritten) indices. */
#ifdef __ANDROID__
static int index_fuse_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_INDEX_FUSE");
        if (!value && __system_property_get("debug.nfsu.index_fuse", property) > 0)
            value = property;
        enabled = !value || !*value || !strcmp(value, "1");
        NFS_LOG_INFO("graphics", "[VKIDX] fused=%d (startup only)\n", enabled);
    }
    return enabled;
}

static int index_stats_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_INDEX_STATS");
        if (!value && __system_property_get("debug.nfsu.index_stats", property) > 0)
            value = property;
        enabled = value && !strcmp(value, "1");
    }
    return enabled;
}
static struct {
    uint64_t uploads16, uploads32, source_indices, written_indices, upload_bytes;
    uint64_t nonzero_base_indices, expansion_bytes_avoided;
} s_index_stats;
#include "nv2a_vk_indices.h"
#endif

static uint32_t *s_prim_idx;
static size_t    s_prim_cap;

static int prim_indices(const Nv2aRawBatch *b, const uint32_t **idx, uint32_t *n,
                        VkPrimitiveTopology *topo, uint32_t *cls)
{
    uint32_t i, m = 0;
    *idx = b->indices;
    *n = b->index_count;
    switch (b->prim) {
    case 1: *topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return 1;
    case 2: *topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return 1;
    case 4: *topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return 1;
    case 5: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return 1;
    case 6: case 9: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return 1;
    case 7: case 10: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; *cls = 2; return 1;
    case 3:                                      /* LINE_LOOP: strip + first */
    case 8: {                                    /* QUADS -> triangles */
        size_t need = b->prim == 3 ? (size_t)b->index_count + 1 : (size_t)b->index_count / 4 * 6;
        if (need > s_prim_cap) {
            free(s_prim_idx);
            s_prim_cap = need + 1024;
            s_prim_idx = (uint32_t *)malloc(s_prim_cap * 4);
        }
        if (!s_prim_idx) { *n = 0; return 0; }
        if (b->prim == 3) {
            if (!b->index_count) { *n = 0; return 0; }
            memcpy(s_prim_idx, b->indices, (size_t)b->index_count * 4);
            s_prim_idx[b->index_count] = b->indices[0];
            m = b->index_count + 1;
            *topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1;
        } else {
            for (i = 0; i + 3 < b->index_count; i += 4) {
                const uint32_t *q = b->indices + i;
                s_prim_idx[m++] = q[0]; s_prim_idx[m++] = q[1]; s_prim_idx[m++] = q[2];
                s_prim_idx[m++] = q[0]; s_prim_idx[m++] = q[2]; s_prim_idx[m++] = q[3];
            }
            *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2;
        }
        *idx = s_prim_idx;
        *n = m;
        return 1;
    }
    default:
        *n = 0;
        return 0;
    }
}

/* ── Vertices ─────────────────────────────────────────────────────── */

#ifdef __ANDROID__
/* Startup-only: 0 original, 1 reuse, 2 measure reuse opportunities while
 * retaining every original upload/bind. Reuse is enabled by default. */
static int vertex_cache_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        char property[PROP_VALUE_MAX] = {0};
        const char *value = getenv("RECOMP_VK_VERTEX_CACHE");
        if (!value && __system_property_get("debug.nfsu.vertex_cache", property) > 0)
            value = property;
        mode = !value || !*value || !strcmp(value, "1") ? 1 : !strcmp(value, "2") ? 2 : 0;
        NFS_LOG_INFO("graphics", "[VKVTX] mode=%d (0 original, 1 reuse, 2 measure; startup only)\n", mode);
    }
    return mode;
}
#include "nv2a_vk_vertex_cache.h"
#endif

typedef struct { const uint8_t *lo, *hi; VkDeviceSize at; } VRun;

static uint32_t elem_bytes(uint32_t type, uint32_t size)
{
    switch (type) {
    case 0: return 4;
    case 2: return 4 * size;
    case 4: return size;
    default: return 2 * size;
    }
}

static uint32_t vertex_runs(const Nv2aRawBatch *b, uint16_t direct, VRun *run, int *of_run)
{
    uint32_t nv = b->vertex_count, nrun = 0, a, i;
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        const uint8_t *lo, *hi;
        if (!(direct & (1u << a)))
            continue;
        lo = (const uint8_t *)((uintptr_t)b->direct[a].ptr & ~(uintptr_t)3);
        hi = b->direct[a].ptr + (size_t)(nv - 1) * b->direct[a].stride
           + elem_bytes(b->direct[a].type, b->direct[a].size);
        for (i = 0; i < nrun; i++)
            if (lo <= run[i].hi && run[i].lo <= hi)
                break;
        if (i == nrun) {
            run[nrun].lo = lo;
            run[nrun].hi = hi;
            nrun++;
        } else {
            if (lo < run[i].lo) run[i].lo = lo;
            if (hi > run[i].hi) run[i].hi = hi;
        }
        of_run[a] = (int)i;
    }
    for (i = 0; i + 1 < nrun; ) {
        uint32_t j;
        for (j = i + 1; j < nrun; j++)
            if (run[j].lo <= run[i].hi && run[i].lo <= run[j].hi)
                break;
        if (j == nrun) { i++; continue; }
        if (run[j].lo < run[i].lo) run[i].lo = run[j].lo;
        if (run[j].hi > run[i].hi) run[i].hi = run[j].hi;
        for (a = 0; a < NV2A_RAW_ATTRS; a++) {
            if (!(direct & (1u << a)))
                continue;
            if (of_run[a] == (int)j) of_run[a] = (int)i;
            else if (of_run[a] == (int)(nrun - 1)) of_run[a] = (int)j;
        }
        run[j] = run[nrun - 1];
        nrun--;
    }
    return nrun;
}

/* The Vulkan vertex format of a direct attribute, or UNDEFINED when the
 * device cannot fetch it (then it is converted to float4 here). */
static VkFormat s_vfmt_cache[8][5];
static int      s_vfmt_known[8][5];

static VkFormat vertex_format(uint32_t type, uint32_t size)
{
    static const VkFormat f_float[5] = { 0, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
                                         VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
    static const VkFormat f_snorm16[5] = { 0, VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM,
                                           VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM };
    static const VkFormat f_unorm8[5] = { 0, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM,
                                          VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
    static const VkFormat f_sscaled16[5] = { 0, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED,
                                             VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED };
    VkFormat f;
    if (size < 1 || size > 4 || type > 7)
        return VK_FORMAT_UNDEFINED;
    if (s_vfmt_known[type][size])
        return s_vfmt_cache[type][size];
    switch (type) {
    case 0: f = VK_FORMAT_B8G8R8A8_UNORM; break;
    case 1: f = f_snorm16[size]; break;
    case 2: f = f_float[size]; break;
    case 4: f = f_unorm8[size]; break;
    case 5: f = f_sscaled16[size]; break;
    default: f = VK_FORMAT_UNDEFINED; break;
    }
    if (f != VK_FORMAT_UNDEFINED) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_pd, f, &fp);
        if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            if (s_trace)
                NFS_LOG_DEBUG("graphics", "  [VK] " "vertex format %d (type %u size %u) not supported: converted\n", f, type, size);
            f = VK_FORMAT_UNDEFINED;
        }
    }
    s_vfmt_known[type][size] = 1;
    s_vfmt_cache[type][size] = f;
    return f;
}

/* One attribute of vertex v, as the NV2A reads it, into float4. */
static void attr_to_float4(const Nv2aRawBatch *b, uint32_t a, uint32_t v, float out[4])
{
    const uint8_t *p = b->direct[a].ptr + (size_t)v * b->direct[a].stride;
    uint32_t size = b->direct[a].size, c;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (b->direct[a].type) {
    case 0:                                          /* D3DCOLOR: B,G,R,A */
        out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f;
        break;
    case 1:
        for (c = 0; c < size && c < 4; c++) {
            int16_t s; memcpy(&s, p + 2 * c, 2);
            out[c] = s / 32767.0f < -1.0f ? -1.0f : s / 32767.0f;
        }
        break;
    case 2:
        for (c = 0; c < size && c < 4; c++) memcpy(&out[c], p + 4 * c, 4);
        break;
    case 4:
        for (c = 0; c < size && c < 4; c++) out[c] = p[c] / 255.0f;
        break;
    default:
        for (c = 0; c < size && c < 4; c++) { int16_t s; memcpy(&s, p + 2 * c, 2); out[c] = (float)s; }
        break;
    }
}

static int upload_vertices(const Nv2aRawBatch *b)
{
    VRun run[NV2A_RAW_ATTRS];
    int of_run[NV2A_RAW_ATTRS];
    uint32_t slot[NV2A_RAW_ATTRS], np = 0, nrun, a, i, v;
    uint32_t nv = b->vertex_count;
    uint16_t direct = 0, conv, cdirect = 0;
    VkDeviceSize bytes = 0, pack_at, const_at, at;
    VkFormat fmt[NV2A_RAW_ATTRS];
    uint8_t *dst;
#ifndef __ANDROID__
    VkVertexInputBindingDescription2EXT bind[NV2A_RAW_ATTRS];
    VkVertexInputAttributeDescription2EXT attr[NV2A_RAW_ATTRS];
#endif
    VkBuffer bufs[NV2A_RAW_ATTRS];
    VkDeviceSize offs[NV2A_RAW_ATTRS];
    void *map;
#ifdef __ANDROID__
    VkVertexUploadLookup lookup;
    int cache_mode, cache_eligible;
#endif

    if (!nv)
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        fmt[a] = VK_FORMAT_UNDEFINED;
        if (!(b->attr_direct & (1u << a)))
            continue;
        fmt[a] = vertex_format(b->direct[a].type, b->direct[a].size);
        if (fmt[a] != VK_FORMAT_UNDEFINED)
            direct |= (uint16_t)(1u << a);
        else
            cdirect |= (uint16_t)(1u << a);          /* direct data, converted here */
    }
    conv = b->attr_present & (uint16_t)~direct;
    nrun = vertex_runs(b, direct, run, of_run);
    for (i = 0; i < nrun; i++) {
        run[i].at = bytes;
        bytes += ((VkDeviceSize)(run[i].hi - run[i].lo) + 15) & ~(VkDeviceSize)15;
    }
#ifdef __ANDROID__
    cache_mode = vertex_cache_mode();
    cache_eligible = vertex_cache_lookup(b, direct, conv, bytes, cache_mode, &lookup);
    if (s_draw_audit) {
        s_draw_audit_copied = 0;
        s_draw_audit_vertices = 0;
        s_draw_audit_direct_only = !conv;
        for (i = 0; i < nrun; i++)
            s_draw_audit_copied += (size_t)(run[i].hi - run[i].lo);
        if (nrun) {
            const uint32_t shape[] = { nv, direct };
            uint64_t hash = draw_audit_hash(14695981039346656037ull, shape, sizeof shape);
            for (i = 0; i < nrun; i++)
                hash = draw_audit_hash(hash, run[i].lo, (size_t)(run[i].hi - run[i].lo));
            for (a = 0; a < NV2A_RAW_ATTRS; a++) {
                if (!(direct & (1u << a))) continue;
                const uint64_t attr[] = {
                    (uint32_t)of_run[a], b->direct[a].ptr - run[of_run[a]].lo,
                    b->direct[a].stride, fmt[a]
                };
                hash = draw_audit_hash(hash, attr, sizeof attr);
            }
            s_draw_audit_vertices = hash;
        }
    }
    if (cache_eligible && lookup.hit && cache_mode == 1) {
        if (s_draw_audit) s_draw_audit_copied = 0;
        vertex_cache_reuse(&lookup);
        return 1;
    }
#endif
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if (conv & (1u << a))
            slot[np++] = a;
    pack_at = bytes;
    bytes += (VkDeviceSize)nv * np * 16;
    const_at = bytes;
    bytes += NV2A_RAW_ATTRS * 16;
    at = ring_alloc(bytes, 16, &map);
    dst = (uint8_t *)map;
    if (!dst)
        return 0;
    for (i = 0; i < nrun; i++)
        memcpy(dst + run[i].at, run[i].lo, (size_t)(run[i].hi - run[i].lo));
    if (np) {
        float *out = (float *)(dst + pack_at);
        for (v = 0; v < nv; v++)
            for (i = 0; i < np; i++) {
                float *o = out + ((size_t)v * np + i) * 4;
                if (cdirect & (1u << slot[i]))
                    attr_to_float4(b, slot[i], v, o);
                else
                    memcpy(o, b->attrs + ((size_t)v * NV2A_RAW_ATTRS + slot[i]) * 4, 16);
            }
    }
    memcpy(dst + const_at, b->attr_const, NV2A_RAW_ATTRS * 16);

    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        uint32_t stride;
        VkFormat format;
#ifndef __ANDROID__
        memset(&bind[a], 0, sizeof bind[a]);
        memset(&attr[a], 0, sizeof attr[a]);
        bind[a].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
        bind[a].binding = a;
        bind[a].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bind[a].divisor = 1;
        attr[a].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
        attr[a].location = a;
        attr[a].binding = a;
#endif
        bufs[a] = s_f->ring;
        if (direct & (1u << a)) {
            stride = b->direct[a].stride;
            format = fmt[a];
            offs[a] = at + run[of_run[a]].at + (VkDeviceSize)(b->direct[a].ptr - run[of_run[a]].lo);
        } else if (conv & (1u << a)) {
            for (i = 0; i < np && slot[i] != a; i++) { }
            stride = np * 16;
            format = VK_FORMAT_R32G32B32A32_SFLOAT;
            offs[a] = at + pack_at + i * 16;
        } else {
            /* Absent: the title's SET_VERTEX_DATA* value, stride 0. */
            stride = 0;
            format = VK_FORMAT_R32G32B32A32_SFLOAT;
            offs[a] = at + const_at + a * 16;
        }
#ifdef __ANDROID__
        android_vertex_strides[a] = stride;
        android_vertex_formats[a] = format;
#else
        bind[a].stride = stride;
        attr[a].format = format;
#endif
    }
#ifndef __ANDROID__
    {
        /* Vertex input is dynamic state: re-send it only when it changed
         * (or the command buffer is new) -- consecutive draws of a mesh type
         * repeat it, and NVK re-validates all 16 bindings each time. */
        static VkVertexInputBindingDescription2EXT last_bind[NV2A_RAW_ATTRS];
        static VkVertexInputAttributeDescription2EXT last_attr[NV2A_RAW_ATTRS];
        static uint32_t last_gen;
        if (last_gen != s_cb_gen || memcmp(bind, last_bind, sizeof bind)
            || memcmp(attr, last_attr, sizeof attr)) {
            p_vertex_input(s_cb, NV2A_RAW_ATTRS, bind, NV2A_RAW_ATTRS, attr);
            memcpy(last_bind, bind, sizeof bind);
            memcpy(last_attr, attr, sizeof attr);
            last_gen = s_cb_gen;
        }
    }
#endif
#ifdef __ANDROID__
    /* Mali accepts all bindings in one call. This ordinary upload has new
     * offsets; cache hits above may retain the preceding vertex bindings. */
    vkCmdBindVertexBuffers(s_cb, 0, NV2A_RAW_ATTRS, bufs, offs);
    if (cache_mode) {
        VkDeviceSize copied = (VkDeviceSize)nv * np * 16 + NV2A_RAW_ATTRS * 16;
        for (i = 0; i < nrun; i++) copied += (VkDeviceSize)(run[i].hi - run[i].lo);
        vertex_cache_record(b, cache_mode, cache_eligible, &lookup, offs, copied);
    }
#else
    /* Eight at a time: Mesa's common entry point copies the arrays through
     * STACK_ARRAY, which mallocs above 8 elements (~3.6% of the executor
     * on the console in malloc/free). */
    vkCmdBindVertexBuffers(s_cb, 0, NV2A_RAW_ATTRS / 2, bufs, offs);
    vkCmdBindVertexBuffers(s_cb, NV2A_RAW_ATTRS / 2, NV2A_RAW_ATTRS - NV2A_RAW_ATTRS / 2,
                           bufs + NV2A_RAW_ATTRS / 2, offs + NV2A_RAW_ATTRS / 2);
#endif
    return 1;
}

/* ── Back end entry points ────────────────────────────────────────── */

/* std140 blocks (gl_vsh.c / gl_psh.c, Vulkan dialect). */
typedef struct {
    float surf[4];
    float m[16];
    float vpoff[4];
    float aa[2];
    int32_t xform;
    float snap_y;              /* nv2a_snap's offset for y; surf[3] is x's */
} VsBlock;

typedef struct {
    float tscale[4][4];          /* vec2 array: 16-byte elements */
    float c0[8][4], c1[8][4];
    float fc0[4], fc1[4];
    float fog[4];
    int32_t afunc;
    float aref;
    float pad[2];
} FsBlock;

#include "nv2a_vk_uniforms.h"

/* ── Instancing ───────────────────────────────────────────────────────
 *
 * A quarter of a race frame's draws repeat the previous draw with only the
 * transform constants changed (NFSU2's drag start line: ~480 of ~1870) --
 * the same mesh at another matrix. Such a run becomes one instanced draw:
 * the first draw is recorded up to its vkCmdDrawIndexed, which is held
 * back (s_pend); every repeat only appends its 192 constants right behind
 * the previous set in the ring (binding 6, which the vertex shader indexes
 * by gl_InstanceIndex * 192); anything else -- another draw, a clear, a
 * flip -- first issues the held draw with the instance count. Instances
 * are drawn in order, so blending and depth come out as separate draws.
 *
 * "Repeat" means: no register changed since the held draw except the
 * constant and program upload windows and the per-draw methods (executor
 * dirty blocks, compared to a copy), the same program, vertex pointers,
 * formats and count, the same indices, absent-attribute values and
 * texture addresses, and no semaphore release or trap in between
 * (vtx_epoch: vertex bytes the title could have rewritten). Only vertex
 * programs (xform 2) whose attributes are all uploaded as stored.
 * RECOMP_VK_INSTANCE=0 turns it off. */
#define VK_INST_MAX   16                    /* gl_vsh.c: c[192 * 16] */
#define VK_CONST_SIZE (192 * 16)

extern uint8_t *nv2a_pb_reg_dirty(void);
static uint32_t s_regs_seen[0x2000 / 4];    /* registers as of the last draw */

static uint32_t s_st_reg_scans;
/* Did a register a draw depends on change since the last draw? */
static int regs_changed(const uint32_t *r)
{
    /* NOP, BEGIN_END, draw data, semaphore and load slots. */
#define REG_WORD_BIT(method) (1u << (((method) % 64u) / 4u))
    static const uint16_t ignored_words[0x2000 / 64] = {
        [0x0100 / 64] = REG_WORD_BIT(0x0100),
        [0x17FC / 64] = REG_WORD_BIT(0x17FC),
        [0x1800 / 64] = 0x00FFu,
        [0x1D6C / 64] = REG_WORD_BIT(0x1D6C) | REG_WORD_BIT(0x1D70),
        [0x1E9C / 64] = REG_WORD_BIT(0x1E9C) | REG_WORD_BIT(0x1EA4),
    };
#undef REG_WORD_BIT
    uint8_t *dirty = nv2a_pb_reg_dirty();
    int changed = 0;
    s_st_reg_scans++;

    for (uint32_t first = 0; first < sizeof ignored_words / sizeof ignored_words[0]; first += 8) {
        uint64_t group;
        memcpy(&group, dirty + first, sizeof group);
        if (!group) continue;

        for (uint32_t blk = first; blk < first + 8; blk++) {
            if (!dirty[blk]) continue;
            dirty[blk] = 0;
            if (blk >= 0xB00 / 64 && blk < 0xC00 / 64)
                continue;                       /* program / constant uploads */

            const uint32_t *current = r + blk * 16;
            uint32_t *previous = s_regs_seen + blk * 16;
            if (!changed) {
                uint16_t ignored = ignored_words[blk];
                if (!ignored) {
                    changed = memcmp(current, previous, 64) != 0;
                } else {
                    for (uint32_t w = 0; w < 16; w++) {
                        if (!(ignored & (1u << w)) && current[w] != previous[w]) {
                            changed = 1;
                            break;
                        }
                    }
                }
            }
            /* Refresh every dirty block even after finding a difference. */
            memcpy(previous, current, 64);
        }
    }
    return changed;
}

static struct {
    int          on;                        /* a draw is held */
    uint32_t     n, count, max;             /* index count, instances so far, room */
    int          compact_eligible, compact_selected;
    VkDeviceSize cat;                       /* first instance's constants */
    uint32_t     cb_gen;
    uint32_t     prim, vertex_count, index_count, index_base;
    uint16_t     attr_present, attr_direct;
    uint32_t     vp_prog_gen, attr_const_gen, vtx_epoch, color_va, zeta_va;
    uint32_t     tex_va[4], pal_va[4];
    float        aa_sx, aa_sy;
    Nv2aSurface  surface;
#ifdef __ANDROID__
    unsigned     scene_scope;
    uint32_t     scene_ring_gen, scene_fp_mode;
    float        scene_composite[16], scene_vp_offset[4];
#endif
    struct { const uint8_t *ptr; uint32_t type, size, stride; } direct[NV2A_RAW_ATTRS];
    uint32_t    *idx;
    size_t       idx_cap;
} s_pend;
static int s_inst_on = -1, s_inst_alt;
static uint32_t s_st_draws, s_st_calls, s_st_inst, s_st_creuse;

#ifdef __ANDROID__
enum { INSTANCE_REFLECTION = 1, INSTANCE_MAIN };
static struct {
    uint64_t draws, appended, indices;
} s_scene_instances[INSTANCE_MAIN + 1];

static int reflection_instance_face(const Nv2aRawBatch *b)
{
    if (!nv2a_vk_cube_maps || b->surface.clip_x || b->surface.clip_y)
        return 0;
    for (unsigned i = 0; i < VK_MAX_CUBE; i++) {
        const VkCube *c = &s_cube[i];
        if (!c->image || !c->sampled || s_frame - c->sampled_frame > 1 ||
            !c->face || b->color_va < c->va ||
            b->surface.width != c->w || b->surface.height != c->h)
            continue;
        uint32_t delta = b->color_va - c->va;
        if (delta / c->face < 6 && delta % c->face == 0)
            return 1;
    }
    return 0;
}

static int main_instance_surface(const Nv2aRawBatch *b)
{
    /* Both alternating color buffers become recent flip sources. Only batch
     * depth-tested vertex-program draws outside the native UI. */
    if (b->xform != 2 || !b->zeta_va || !b->regs[0x30C / 4] || s_native_ui_phase)
        return 0;
    const VkSurf *s = s_rt && s_rt->va == b->color_va ? s_rt : surf_find(b->color_va);
    return s && s->screen_seen && s_frame - s->screen_frame <= 4u
        && !s_native_ui[s - s_surf].active;
}

static void scene_instance_report(unsigned scope, const char *tag, const char *name, int *mode)
{
    if (*mode) {
        NFS_LOG_INFO("performance", "[%s] frame=%u mode=%d draws=%llu calls=%llu appended=%llu indices=%llu\n",
            tag, s_frame, *mode, (unsigned long long)s_scene_instances[scope].draws,
            (unsigned long long)(s_scene_instances[scope].draws - s_scene_instances[scope].appended),
            (unsigned long long)s_scene_instances[scope].appended,
            (unsigned long long)s_scene_instances[scope].indices);
        memset(&s_scene_instances[scope], 0, sizeof s_scene_instances[scope]);
    }
    char property[PROP_VALUE_MAX] = {0};
    __system_property_get(name, property);
    /* Empty restores the per-scope default. Mode 2 counts unbatched draws. */
    int next = !*property ? (scope == INSTANCE_MAIN)
             : !strcmp(property, "1") ? 1 : !strcmp(property, "2") ? 2 : 0;
    if (!s_frame || next != *mode) {
        *mode = next;
        NFS_LOG_INFO("graphics", "[%s] next_mode=%d frame=%u\n", tag, next, s_frame);
    }
}

static void scene_instance_poll(void)
{
    if (s_frame % 120)
        return;
    scene_instance_report(INSTANCE_REFLECTION, "VKREFLINST", "debug.nfsu.reflection_instancing",
                          &s_reflection_instance_mode);
    scene_instance_report(INSTANCE_MAIN, "VKMAININST", "debug.nfsu.main_instancing",
                          &s_main_instance_mode);
}
#endif

static void gpu_count_draw(uint32_t indices, uint32_t instances, int eligible, int selected)
{
    if (!s_f->gpu_queries) return;
    s_f->gpu_draws++;
    s_f->gpu_indices += (uint64_t)indices * instances;
    if (s_f->gpu_active_pass < 0) return;
    unsigned slot = (unsigned)s_f->gpu_active_pass;
    s_f->gpu_targets[slot].draws++;
    s_f->gpu_targets[slot].compact_eligible += eligible;
    s_f->gpu_targets[slot].compact_selected += selected;
    s_f->gpu_targets[slot].indices += (uint64_t)indices * instances;
}

static void pend_flush(void)
{
    if (!s_pend.on)
        return;
    s_pend.on = 0;
    if (s_pend.cb_gen != s_cb_gen)
        return;                                 /* cannot happen: flushes go first */
    gpu_count_draw(s_pend.n, s_pend.count, s_pend.compact_eligible, s_pend.compact_selected);
    vkCmdDrawIndexed(s_cb, s_pend.n, s_pend.count, 0, 0, 0);
    s_st_calls++;
}

static int pend_matches(const Nv2aRawBatch *b)
{
    uint32_t a;
    if (b->xform != 2 || b->prim != s_pend.prim || b->vertex_count != s_pend.vertex_count
     || b->index_count != s_pend.index_count || b->index_base != s_pend.index_base
     || b->attr_present != s_pend.attr_present
     || b->attr_direct != s_pend.attr_direct || b->vp_prog_gen != s_pend.vp_prog_gen
     || b->attr_const_gen != s_pend.attr_const_gen || b->vtx_epoch != s_pend.vtx_epoch
     || b->color_va != s_pend.color_va || b->zeta_va != s_pend.zeta_va
     || b->aa_sx != s_pend.aa_sx || b->aa_sy != s_pend.aa_sy
     || memcmp(b->tex_va, s_pend.tex_va, sizeof s_pend.tex_va)
     || memcmp(b->pal_va, s_pend.pal_va, sizeof s_pend.pal_va)
     || memcmp(&b->surface, &s_pend.surface, sizeof s_pend.surface))
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if ((b->attr_direct & (1u << a))
         && (b->direct[a].ptr != s_pend.direct[a].ptr || b->direct[a].type != s_pend.direct[a].type
          || b->direct[a].size != s_pend.direct[a].size || b->direct[a].stride != s_pend.direct[a].stride))
            return 0;
    return !memcmp(b->indices, s_pend.idx, (size_t)b->index_count * 4);
}

/* Can b be held as the first instance of a run? */
static int pend_eligible(const Nv2aRawBatch *b, int enabled)
{
    uint32_t a;
    if (!enabled || b->xform != 2 || (b->attr_present & ~b->attr_direct))
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if ((b->attr_direct & (1u << a))
         && vertex_format(b->direct[a].type, b->direct[a].size) == VK_FORMAT_UNDEFINED)
            return 0;
    return 1;
}

static void pend_hold(const Nv2aRawBatch *b, uint32_t n, VkDeviceSize cat, uint32_t max,
                      int compact_eligible, int compact_selected, unsigned scene_scope)
{
    uint32_t a;
    s_pend.on = 1;
    s_pend.compact_eligible = compact_eligible;
    s_pend.compact_selected = compact_selected;
    s_pend.n = n;
    s_pend.count = 1;
    s_pend.max = max;
    s_pend.cat = cat;
    s_pend.cb_gen = s_cb_gen;
    s_pend.prim = b->prim;
    s_pend.vertex_count = b->vertex_count;
    s_pend.index_count = b->index_count;
    s_pend.index_base = b->index_base;
    s_pend.attr_present = b->attr_present;
    s_pend.attr_direct = b->attr_direct;
    s_pend.vp_prog_gen = b->vp_prog_gen;
    s_pend.attr_const_gen = b->attr_const_gen;
    s_pend.vtx_epoch = b->vtx_epoch;
    s_pend.color_va = b->color_va;
    s_pend.zeta_va = b->zeta_va;
    s_pend.aa_sx = b->aa_sx;
    s_pend.aa_sy = b->aa_sy;
    s_pend.surface = b->surface;
#ifdef __ANDROID__
    s_pend.scene_scope = scene_scope;
    if (scene_scope) {
        s_pend.scene_ring_gen = s_ring_gen;
        s_pend.scene_fp_mode = uniform_fp_mode();
        memcpy(s_pend.scene_composite, b->composite, sizeof b->composite);
        memcpy(s_pend.scene_vp_offset, b->vp_offset, sizeof b->vp_offset);
    }
#else
    (void)scene_scope;
#endif
    memcpy(s_pend.tex_va, b->tex_va, sizeof s_pend.tex_va);
    memcpy(s_pend.pal_va, b->pal_va, sizeof s_pend.pal_va);
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        s_pend.direct[a].ptr = b->direct[a].ptr;
        s_pend.direct[a].type = b->direct[a].type;
        s_pend.direct[a].size = b->direct[a].size;
        s_pend.direct[a].stride = b->direct[a].stride;
    }
    if (b->index_count > s_pend.idx_cap) {
        free(s_pend.idx);
        s_pend.idx_cap = b->index_count + 1024;
        s_pend.idx = (uint32_t *)malloc(s_pend.idx_cap * 4);
        if (!s_pend.idx) {
            s_pend.idx_cap = 0;
            s_pend.on = 0;
            gpu_count_draw(n, 1, compact_eligible, compact_selected);
            vkCmdDrawIndexed(s_cb, n, 1, 0, 0, 0);
            s_st_calls++;
            return;
        }
    }
    memcpy(s_pend.idx, b->indices, (size_t)b->index_count * 4);
}

/* One more instance of the held draw, when b is one; 0: draw it normally. */
static int pend_append(const Nv2aRawBatch *b, int changed, unsigned scene_scope)
{
    VkDeviceSize at;
    void *map;

    if (!s_pend.on)
        return 0;
    if (changed || s_pend.count >= s_pend.max || s_pend.cb_gen != s_cb_gen || !pend_matches(b))
        return 0;
#ifdef __ANDROID__
    if (s_pend.scene_scope != scene_scope)
        return 0;
    if (scene_scope && (!s_in_render || !s_rt || s_rt->va != b->color_va
        || s_pend.scene_ring_gen != s_ring_gen
        || s_pend.scene_fp_mode != uniform_fp_mode()
        || memcmp(s_pend.scene_composite, b->composite, sizeof b->composite)
        || memcmp(s_pend.scene_vp_offset, b->vp_offset, sizeof b->vp_offset)))
        return 0;
#else
    (void)scene_scope;
#endif
    at = (s_f->ring_off + s_ubo_align - 1) & ~(s_ubo_align - 1);
    if (at != s_pend.cat + (VkDeviceSize)s_pend.count * VK_CONST_SIZE
     || at + VK_CONST_SIZE > RING_BYTES)
        return 0;
    at = ring_alloc(VK_CONST_SIZE, s_ubo_align, &map);
    if (!map)
        return 0;
    memcpy(map, b->vp_consts, VK_CONST_SIZE);
    s_pend.count++;
    s_st_inst++;
#ifdef __ANDROID__
    if (scene_scope) {
        s_rt->gen++;
        s_scene_instances[scene_scope].draws++;
        s_scene_instances[scene_scope].appended++;
        s_scene_instances[scene_scope].indices += s_pend.n;
    }
#endif
    return 1;
}

static void vk_draw_raw_impl(const Nv2aRawBatch *b)
{
    VkSurf *s, *sampled[4];
    VkDepthBuf *d;
    VkProg *p;
    Nv2aPshKey pk;
    const uint32_t *r = b->regs;
    const uint32_t *idx = NULL;
    uint32_t n, i, cls;
    VkPrimitiveTopology topo;
    VkDescriptorImageInfo img[4];
    float tscale[4][2];
    PipeKey key;
    VkPipeline pipe;
    VkDescriptorBufferInfo ub[3];
    VkWriteDescriptorSet wr[7];
    uint32_t inst_room = 0;
    int compact_eligible = 0, compact_selected = 0;
    void *map;
    static VkPipeline cur_pipe;
    static uint32_t cur_pipe_gen;
#ifdef __ANDROID__
    VkIndexUpload index_upload;
    int fuse_indices = index_fuse_enabled();
#endif

    if (!ready())
        return;
    s_regs = r;
    s_batch = b;
    if (s_inst_on < 0) {
        const char *e = getenv("RECOMP_VK_INSTANCE");
        s_inst_on = !(e && *e == '0') && s_ubo_range >= VK_CONST_SIZE
                 && VK_CONST_SIZE % s_ubo_align == 0;
        if (s_inst_on && e && *e == '2')
            s_inst_alt = 1;                     /* debug: every other frame */
        NFS_LOG_DEBUG("graphics", "  [VK] instancing %s (uniform range %u, alignment %u)\n",
                s_inst_on ? "on" : "off", s_ubo_range, (unsigned)s_ubo_align);
    }
    s_st_draws++;
    unsigned scene_scope = 0;
    int instance = s_inst_on;
#ifdef __ANDROID__
    unsigned measured_scope = 0;
    int mode = 0;
    if (!instance && !s_inst_alt) {
        if (s_reflection_instance_mode && reflection_instance_face(b)) {
            measured_scope = INSTANCE_REFLECTION;
            mode = s_reflection_instance_mode;
        } else if (s_main_instance_mode && main_instance_surface(b)) {
            measured_scope = INSTANCE_MAIN;
            mode = s_main_instance_mode;
        }
    }
    if (mode == 1 && s_ubo_range >= 2 * VK_CONST_SIZE && VK_CONST_SIZE % s_ubo_align == 0) {
        scene_scope = measured_scope;
        instance = 1;
    }
#endif
    /* The register shadow is used only to validate an instanced append.
     * With instancing disabled no consumer needs it. Dirty bits accumulate;
     * the next enabled draw refreshes the shadow before it can hold a run.
     * This also preserves the every-other-frame diagnostic mode. */
    if (instance) {
        int changed = regs_changed(r);
        if (pend_append(b, changed, scene_scope))
            return;
    }
    pend_flush();
#ifdef __ANDROID__
    if (fuse_indices) {
        if (!index_upload_plan(b, &index_upload) || !index_upload.count) return;
        n = index_upload.count;
        topo = index_upload.topology;
        cls = index_upload.primitive_class;
    } else
#endif
    {
        if (!prim_indices(b, &idx, &n, &topo, &cls) || !n) return;
    }
    VT("draw: prim %u idx %u verts %u attrs %04X direct %04X xform %u surf %08X zeta %08X\n", b->prim, n,
       b->vertex_count, b->attr_present, b->attr_direct, b->xform, b->surface.color_va, b->zeta_va);
    s = target(&b->surface, b->zeta_va, &d, native_ui_color_only(r), 0);
    if (!s)
        return;
    s_drew_any = 1;
    psh_key(r, &pk);
    {
        uint32_t made = s_prog_made;
        uint64_t t0 = s_hitch_timing ? hz_now() : 0;
        p = prog_get(b, &pk);
        if (t0 && s_prog_made != made) {
            s_hz_progs += s_prog_made - made;
            s_hz_prog_ns += hz_now() - t0;
        }
    }
    if (!p)
        return;
    s_hz_draws++;
    if (s_native_ui[s - s_surf].active) s_native_ui_draws++;

    /* Assemble known reflections at the face -> scene boundary, before the
     * scene begins. First use and partial/late updates retain the lazy path. */
    cube_prepare_transition(s);

    /* Textures first: uploads end the rendering pass. */
    for (i = 0; i < 4; i++)
        bind_stage(r, (int)i, tscale[i], &img[i], &sampled[i]);
#ifdef __ANDROID__
    /* Keep draws that sample rendered surfaces or cube maps on the original
     * path. Those bindings can inspect surface generations and end a pass. */
    if (scene_scope)
        for (i = 0; i < 4; i++)
            if (sampled[i] || ((r[0x1E70 / 4] >> (5 * i)) & 0x1F) == 3) {
                instance = 0;
                break;
            }
#endif
    for (i = 0; i < 4; i++)
        if (sampled[i] && sampled[i]->dirty && sampled[i] != s) {
            end_rendering();                 /* next begin_rendering barriers */
            break;
        }

    memset(&key, 0, sizeof key);
    key.prog = (int)(p - s_prog);
    if (r[0x304 / 4]) {
        key.blend = 1; key.bsrc = r[0x344 / 4]; key.bdst = r[0x348 / 4]; key.beq = r[0x350 / 4];
    }
    {
        uint32_t cm = r[0x358 / 4], m = 0;
        if (cm & 0x00010000u) m |= VK_COLOR_COMPONENT_R_BIT;
        if (cm & 0x00000100u) m |= VK_COLOR_COMPONENT_G_BIT;
        if (cm & 0x00000001u) m |= VK_COLOR_COMPONENT_B_BIT;
        if (cm & 0x01000000u) m |= VK_COLOR_COMPONENT_A_BIT;
        key.cmask = m;
    }
    key.depth = d != NULL;
    key.topo = cls;
#ifndef __ANDROID__
    pipe = pipe_get(&key);
    if (!pipe)
        return;
#endif

    /* Submit before this draw uploads/binds vertices. Android's vertex
     * bindings would otherwise be lost if begin_rendering switched buffers. */
#ifdef __ANDROID__
    int omit_unused_depth = unused_depth_enabled();
    VkDepthBuf *kick_depth = draw_depth_attachment(s, d, r, omit_unused_depth);
#else
    VkDepthBuf *kick_depth = d;
#endif
    if (kick_due(s_in_render && s_rt == s && s_rt_depth == kick_depth))
        kick_submit();
    s_kick_draws++;

    {
        /* Everything this draw puts in the ring, reserved now: a flush
         * later in the draw would reuse the ring under its own uniforms. */
        VkDeviceSize need = 2 * 4096 + sizeof(VsBlock) + sizeof(FsBlock) + VK_CONST_SIZE + (VkDeviceSize)n * 4
                          + NV2A_RAW_ATTRS * 16 + 16 * 16;
        uint32_t a;
        for (a = 0; a < NV2A_RAW_ATTRS; a++)
            if (b->attr_present & (1u << a)) {
                uint32_t st = (b->attr_direct & (1u << a)) ? b->direct[a].stride : 0;
                need += (VkDeviceSize)b->vertex_count * (st > 16 ? st : 16) + 16;
            }
        if (s_f->ring_off + need > RING_BYTES) {
            void *tmp;
            if (need > RING_BYTES) return;
            ring_alloc(RING_BYTES, 16, &tmp);       /* forces the flush */
            s_f->ring_off = 0;
            s_ring_gen++;
        }
    }
#ifdef __ANDROID__
    /* Ring overflow or an early submit may have ended the old pass. Select
     * again against the actual pass that will receive this draw. PipeKey and
     * begin_rendering must agree about the presence of depth/stencil. */
    d = draw_depth_attachment(s, d, r, omit_unused_depth);
    key.depth = d != NULL;
    if (!upload_vertices(b)) return;
    static const uint32_t offsets[11] = {0x308,0x39C,0x3A0,0x30C,0x35C,0x354,0x32C,0x370,0x374,0x378,0x364};
    key.topo = topo;
    {
        VkShaderSpecialization mode = android_shader_specialization();
        compact_eligible = nv2a_gl_psh_compact_eligible(&p->pkey);
        key.compact = mode.compact && compact_eligible;
        key.zero_source = mode.zero_source && zero_source_safe(r[0x304/4], r[0x344/4],
            r[0x348/4], r[0x350/4], r[0x300/4], r[0x33C/4], p->pkey.shader_program);
        /* Preserve the existing uniform test unless this draw unconditionally
         * passes. CLIP_PLANE discards remain independent of this constant. */
        key.alpha_test = !mode.alpha || (r[0x300 / 4] && r[0x33C / 4] != 0x207);
    }
    for (i = 0; i < 11; i++) key.state[i] = r[offsets[i] / 4];
    for (i = 0; i < 16; i++) {
        key.strides[i] = android_vertex_strides[i];
        key.formats[i] = android_vertex_formats[i];
    }
    pipe = pipe_get(&key);
    if (!pipe) return;
    compact_selected = key.compact && p->fs_compact != VK_NULL_HANDLE;
#endif
    begin_rendering(s, d);
    s->dirty = 1;
    s->gen++;
    if (pipe != cur_pipe || cur_pipe_gen != s_cb_gen) {
        vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        cur_pipe = pipe;
        cur_pipe_gen = s_cb_gen;
    }
    apply_dynamic(r, d != NULL, topo);
    set_surface_scissor(r, s);

    /* Ordinary std140 blocks, with immutable ring-range reuse on Android. */
    if (!uniform_upload(b, s, r, tscale, ub)) return;
#ifndef __ANDROID__
    if (!upload_vertices(b))
        return;
#endif
#ifdef __ANDROID__
    if (fuse_indices) {
        if (!upload_fused_indices(b, &index_upload)) return;
    } else
#endif
    {
        VkDeviceSize iat;
        if (b->vertex_count <= 65536) {
            uint16_t *o;
            iat = ring_alloc((VkDeviceSize)n * 2, 4, &map);
            o = (uint16_t *)map;
            if (!o) return;
            for (i = 0; i < n; i++)
                o[i] = (uint16_t)idx[i];
            vkCmdBindIndexBuffer(s_cb, s_f->ring, iat, VK_INDEX_TYPE_UINT16);
        } else {
            iat = ring_alloc((VkDeviceSize)n * 4, 4, &map);
            if (!map) return;
            memcpy(map, idx, (size_t)n * 4);
            vkCmdBindIndexBuffer(s_cb, s_f->ring, iat, VK_INDEX_TYPE_UINT32);
        }
    }
#ifdef __ANDROID__
    if (index_stats_enabled()) {
        if (b->vertex_count <= 65536) s_index_stats.uploads16++;
        else s_index_stats.uploads32++;
        s_index_stats.source_indices += b->index_count;
        s_index_stats.written_indices += n;
        s_index_stats.upload_bytes += (uint64_t)n * (b->vertex_count <= 65536 ? 2 : 4);
        if (fuse_indices) {
            if (b->index_base) s_index_stats.nonzero_base_indices += b->index_count;
            if (b->prim == 3 || b->prim == 8)
                s_index_stats.expansion_bytes_avoided += (uint64_t)n * 4;
        }
    }
#endif
    int eligible = pend_eligible(b, instance);
    {
        /* Constants last: repeats append theirs right behind (pend_append).
         * A draw that cannot start an instanced run, with the constants of
         * the last set uploaded (same generation, still in this ring),
         * points at that set instead of copying 3 KB again: HUD and 2D
         * passes draw many quads under one matrix. RECOMP_VK_CONST_REUSE=0
         * off. */
        static int reuse_on = -1;
        static VkDeviceSize last_at;
        static uint32_t last_gen, last_ring_gen;
        VkDeviceSize cat, range;
        if (reuse_on < 0) {
            const char *e = getenv("RECOMP_VK_CONST_REUSE");
            reuse_on = !(e && *e == '0');
        }
        if (reuse_on && !eligible && b->vp_const_gen && b->vp_const_gen == last_gen
         && last_ring_gen == s_ring_gen && last_at + VK_CONST_SIZE <= s_f->ring_off) {
            cat = last_at;
            s_st_creuse++;
        } else {
            cat = ring_alloc(VK_CONST_SIZE, s_ubo_align, &map);
            if (!map) return;
            memcpy(map, b->vp_consts, VK_CONST_SIZE);
            last_at = cat;
            last_gen = b->vp_const_gen;
            last_ring_gen = s_ring_gen;
        }
        range = (VkDeviceSize)VK_CONST_SIZE * VK_INST_MAX;
        if (range > s_ubo_range) range = s_ubo_range;
        if (cat + range > RING_BYTES) range = RING_BYTES - cat;
        range = range / VK_CONST_SIZE * VK_CONST_SIZE;
        inst_room = (uint32_t)(range / VK_CONST_SIZE);
        ub[2].buffer = s_f->ring;
        ub[2].offset = cat;
        ub[2].range = range;
    }
    memset(wr, 0, sizeof wr);
    for (i = 0; i < 7; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
        if (i < 2 || i == 6) {
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            wr[i].pBufferInfo = &ub[i == 6 ? 2 : i];
        } else {
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &img[i - 2];
        }
    }
    p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_layout, 0, 7, wr);

    VT("  vkCmdDrawIndexed %u\n", n);
#ifdef __ANDROID__
    if (measured_scope) {
        s_scene_instances[measured_scope].draws++;
        s_scene_instances[measured_scope].indices += n;
    }
#endif
    /* The constants were the ring's last allocation, so a repeat's set
     * lands right behind them (pend_append). */
    if (eligible && inst_room > 1) {
        pend_hold(b, n, ub[2].offset, inst_room, compact_eligible, compact_selected, scene_scope);
    } else {
#ifdef __ANDROID__
        if (s_draw_audit) draw_audit_record(b, s, pipe, img, ub, n);
#endif
        gpu_count_draw(n, 1, compact_eligible, compact_selected);
        vkCmdDrawIndexed(s_cb, n, 1, 0, 0, 0);
        s_st_calls++;
    }
    if (s_vtrace > 0)
        s_vtrace--;
}

static void vk_draw_raw(const Nv2aRawBatch *b)
{
    uint64_t start = nfsu_perf_begin();
    vk_draw_raw_impl(b);
    nfsu_perf_end(NFSU_PERF_VK_DRAW, start);
}

static void vk_clear(const Nv2aSurface *sf, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    VkSurf *s;
    VkDepthBuf *d;
    VkClearAttachment ca[2];
    VkClearRect rect;
    uint32_t nca = 0;

    if (!ready())
        return;
    pend_flush();
    s = target(sf, rs ? rs->zeta_va : 0, &d, 0, flags);
    if (!s)
        return;
    memset(&rect, 0, sizeof rect);
    rect.layerCount = 1;
    rect.rect.extent.width = s->pw;
    rect.rect.extent.height = s->ph;
    if (s_regs) {
        uint32_t hz = s_regs[0x1D98 / 4], vt = s_regs[0x1D9C / 4];
        uint32_t x0 = (hz & 0xFFFF) * s->aa_sx, x1 = ((hz >> 16) + 1) * s->aa_sx;
        uint32_t y0 = (vt & 0xFFFF) * s->aa_sy, y1 = ((vt >> 16) + 1) * s->aa_sy;
        if (x1 > s->w) x1 = s->w;
        if (y1 > s->h) y1 = s->h;
        if (x1 > x0 && y1 > y0) {
            uint32_t px0 = to_stored(x0, s->pw, s->w), py0 = to_stored(y0, s->ph, s->h);
            rect.rect.offset.x = (int32_t)px0;
            rect.rect.offset.y = (int32_t)py0;
            rect.rect.extent.width = to_stored(x1, s->pw, s->w) - px0;
            rect.rect.extent.height = to_stored(y1, s->ph, s->h) - py0;
        }
    }
    if (d && rect.rect.extent.width > d->pw - (uint32_t)rect.rect.offset.x)
        rect.rect.extent.width = d->pw - (uint32_t)rect.rect.offset.x;
    if (d && rect.rect.extent.height > d->ph - (uint32_t)rect.rect.offset.y)
        rect.rect.extent.height = d->ph - (uint32_t)rect.rect.offset.y;
    memset(ca, 0, sizeof ca);
    if ((flags & 0xF0) == 0xF0) {
        ca[nca].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca[nca].colorAttachment = 0;
        argb_vec4(argb, ca[nca].clearValue.color.float32);
        nca++;
    } else if (flags & 0xF0) {
        static int warned;
        if (!warned++)
            NFS_LOG_DEBUG("graphics", "  [VK] " "clear with a partial colour mask (0x%X) not done yet\n", flags & 0xF0);
    }
    if (d && (flags & 0x3)) {
        uint32_t zmax = s_regs ? zmax_of(s_regs) : 0xFFFFFFu;
        uint32_t z = zmax == 0xFFFFu ? (zstencil & 0xFFFF) : (zstencil >> 8);
        ca[nca].aspectMask = ((flags & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                             ((flags & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca[nca].clearValue.depthStencil.depth = (float)((double)z / (double)zmax);
        ca[nca].clearValue.depthStencil.stencil = zstencil & 0xFF;
        nca++;
    }
    if (!nca)
        return;
    if (lazy_clears_enabled() && defer_full_clear(s, d, &rect, nca, ca)) {
        s->dirty = 1;
        s->gen++;
        return;
    }
    VT("clear %08X %ux%u flags %X rect %d,%d %ux%u depth %p\n", s->va, s->pw, s->ph, flags,
       rect.rect.offset.x, rect.rect.offset.y, rect.rect.extent.width, rect.rect.extent.height, (void *)d);
    begin_rendering(s, d);
#ifdef __ANDROID__
    if (s_draw_audit) s_draw_audit_span++;
#endif
    vkCmdClearAttachments(s_cb, nca, ca, 1, &rect);
    if (s_f->gpu_queries && s_f->gpu_active_pass >= 0)
        s_f->gpu_targets[s_f->gpu_active_pass].clears++;
    VT("  cleared\n");
    s->dirty = 1;
    s->gen++;
}

static void dump_bmp(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t row = w * 3, pad = (4 - (row & 3)) & 3, size = 54 + (row + pad) * h, y, x;
    if (!f)
        return;
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    for (y = h; y-- > 0; ) {
        const uint8_t *p = bgra + (size_t)y * w * 4;
        for (x = 0; x < w; x++)
            fwrite(p + x * 4, 1, 3, f);
        fwrite("\0\0\0", 1, pad, f);
    }
    fclose(f);
}

/* RECOMP_GL_DUMP: read the surface back (waits for the GPU). */
static void dump_surface(VkSurf *s, const char *path)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkBuffer buf;
    VkDeviceMemory mem;
    VkMemoryRequirements rq;
    VkBufferImageCopy rg;
    void *ptr;

    color_ready(s);
    bci.size = (VkDeviceSize)s->pw * s->ph * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(s_dev, &bci, NULL, &buf) != VK_SUCCESS)
        return;
    vkGetBufferMemoryRequirements(s_dev, buf, &rq);
    mem = alloc_mem(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!mem) { vkDestroyBuffer(s_dev, buf, NULL); return; }
    vkBindBufferMemory(s_dev, buf, mem, 0);
    end_rendering();
    barrier_all();
    memset(&rg, 0, sizeof rg);
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = s->pw;
    rg.imageExtent.height = s->ph;
    rg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &rg);
    flush_frame_wait();
    if (vkMapMemory(s_dev, mem, 0, bci.size, 0, &ptr) == VK_SUCCESS) {
        dump_bmp(path, (const uint8_t *)ptr, s->pw, s->ph);
        vkUnmapMemory(s_dev, mem);
    }
    vkDestroyBuffer(s_dev, buf, NULL);
    vkFreeMemory(s_dev, mem, NULL);
}

/* ── Present pass (FXAA) ──────────────────────────────────────────────
 * RECOMP_VK_FXAA=0: the presented surface is blitted to the swapchain as
 * before. Otherwise one full-screen draw scales it with FXAA 3.11 (quality
 * preset, 8 search steps) worked out in the surface's texels: a fixed GPU
 * cost per frame, no draws or CPU work added. */
static int s_fxaa = -1;
/* RECOMP_VK_FXAA_SUBPIX: FXAA's sub-pixel smoothing, 0..1. FXAA's own 0.75
 * blurred text (HUD, number plates); 0.25 keeps it and still smooths
 * edges. */
static float s_fxaa_subpix = 0.25f;
#ifndef __ANDROID__
static VkDescriptorSetLayout s_pp_dsl;
#endif
static VkPipelineLayout      s_pp_layout;
static VkSampler             s_pp_sampler;
static struct { VkFormat fmt; VkPipeline pipe; } s_pp[2];

static const char s_pp_vs[] =
    "#version 450\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char s_pp_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 rcp; vec2 extent; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    PRESENT_LOGICAL_COORD_GLSL
    "float L(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "float Lat(vec2 uv) { return L(textureLod(src, uv, 0.0).rgb); }\n"
    "#define LO(x, y) L(textureLodOffset(src, uv, 0.0, ivec2(x, y)).rgb)\n"
    "const float Q[8] = float[](1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 4.0, 8.0);\n"
    "void main() {\n"
    "    int flags = int(pc.rcp.w);\n"
    "    vec2 pos = logical_coord(gl_FragCoord.xy, pc.extent, flags & 3);\n"
    "    vec2 uv = (pos - pc.rect.xy) / pc.rect.zw;\n"
    "    vec2 r = pc.rcp.xy;\n"
    "    vec4 cM = textureLod(src, uv, 0.0);\n"
    "    if ((flags & 4) != 0) { o = vec4(cM.rgb, 1.0); return; }\n"
    "    float lM = L(cM.rgb), lD = LO(0, 1), lU = LO(0, -1), lL = LO(-1, 0), lR = LO(1, 0);\n"
    "    float mx = max(lM, max(max(lD, lU), max(lL, lR)));\n"
    "    float mn = min(lM, min(min(lD, lU), min(lL, lR)));\n"
    "    float range = mx - mn;\n"
    "    if (range < max(0.0312, mx * 0.125)) { o = vec4(cM.rgb, 1.0); return; }\n"
    "    float lDL = LO(-1, 1), lUR = LO(1, -1), lUL = LO(-1, -1), lDR = LO(1, 1);\n"
    "    float lDU = lD + lU, lLR = lL + lR;\n"
    "    float lLc = lDL + lUL, lDc = lDL + lDR, lRc = lDR + lUR, lUc = lUR + lUL;\n"
    "    float eH = abs(-2.0 * lL + lLc) + abs(-2.0 * lM + lDU) * 2.0 + abs(-2.0 * lR + lRc);\n"
    "    float eV = abs(-2.0 * lU + lUc) + abs(-2.0 * lM + lLR) * 2.0 + abs(-2.0 * lD + lDc);\n"
    "    bool hor = eH >= eV;\n"
    "    float l1 = hor ? lU : lL, l2 = hor ? lD : lR;\n"
    "    float g1 = l1 - lM, g2 = l2 - lM;\n"
    "    bool steep1 = abs(g1) >= abs(g2);\n"
    "    float gs = 0.25 * max(abs(g1), abs(g2));\n"
    "    float step = hor ? r.y : r.x, avg;\n"
    "    if (steep1) { step = -step; avg = 0.5 * (l1 + lM); } else avg = 0.5 * (l2 + lM);\n"
    "    vec2 cur = uv;\n"
    "    if (hor) cur.y += step * 0.5; else cur.x += step * 0.5;\n"
    "    vec2 off = hor ? vec2(r.x, 0.0) : vec2(0.0, r.y);\n"
    "    vec2 uv1 = cur - off, uv2 = cur + off;\n"
    "    float e1 = Lat(uv1) - avg, e2 = Lat(uv2) - avg;\n"
    "    bool r1 = abs(e1) >= gs, r2 = abs(e2) >= gs;\n"
    "    if (!r1) uv1 -= off;\n"
    "    if (!r2) uv2 += off;\n"
    "    for (int i = 2; i < 8 && !(r1 && r2); i++) {\n"
    "        if (!r1) e1 = Lat(uv1) - avg;\n"
    "        if (!r2) e2 = Lat(uv2) - avg;\n"
    "        r1 = abs(e1) >= gs; r2 = abs(e2) >= gs;\n"
    "        if (!r1) uv1 -= off * Q[i];\n"
    "        if (!r2) uv2 += off * Q[i];\n"
    "    }\n"
    "    float d1 = hor ? uv.x - uv1.x : uv.y - uv1.y;\n"
    "    float d2 = hor ? uv2.x - uv.x : uv2.y - uv.y;\n"
    "    bool dir1 = d1 < d2;\n"
    "    float px = -min(d1, d2) / (d1 + d2) + 0.5;\n"
    "    bool ok = ((dir1 ? e1 : e2) < 0.0) != (lM < avg);\n"
    "    float fin = ok ? px : 0.0;\n"
    "    float la = (1.0 / 12.0) * (2.0 * (lDU + lLR) + lLc + lRc);\n"
    "    float s1 = clamp(abs(la - lM) / range, 0.0, 1.0);\n"
    "    float s2 = (-2.0 * s1 + 3.0) * s1 * s1;\n"
    "    fin = max(fin, s2 * s2 * pc.rcp.z);\n"
    "    if (hor) uv.y += fin * step; else uv.x += fin * step;\n"
    "    o = vec4(textureLod(src, uv, 0.0).rgb, 1.0);\n"
    "}\n";

static int fxaa_on(void)
{
    if (s_fxaa < 0) {
        const char *e = getenv("RECOMP_VK_FXAA");
        s_fxaa = !(e && *e == '0');
        e = getenv("RECOMP_VK_FXAA_SUBPIX");
        if (e)
            s_fxaa_subpix = (float)atof(e);
        if (!(s_fxaa_subpix >= 0.0f)) s_fxaa_subpix = 0.0f;
        if (s_fxaa_subpix > 1.0f) s_fxaa_subpix = 1.0f;
    }
    return s_fxaa && nv2a_vk_fxaa;
}

static VkPipeline pp_pipe(VkFormat fmt)
{
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkShaderModule vs, fs;
    VkPipeline pipe = VK_NULL_HANDLE;
    int i;

    for (i = 0; i < 2; i++)
        if (s_pp[i].pipe && s_pp[i].fmt == fmt)
            return s_pp[i].pipe;
    if (!s_pp_layout) {
        VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
#ifdef __ANDROID__
        lci.flags = android_descriptor_layout_flags();
#else
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
#endif
        lci.bindingCount = 1;
        lci.pBindings = &b;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_pp_dsl) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_pp_dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(s_dev, &pli, NULL, &s_pp_layout) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(s_dev, &sci, NULL, &s_pp_sampler) != VK_SUCCESS)
            return VK_NULL_HANDLE;
    }
    vs = compile(GLSLANG_STAGE_VERTEX, s_pp_vs);
    fs = compile(GLSLANG_STAGE_FRAGMENT, s_pp_fs);
    if (vs && fs) {
        memset(st, 0, sizeof st);
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        vp.viewportCount = vp.scissorCount = 1;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&ba, 0, sizeof ba);
        ba.colorWriteMask = 0xF;
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &fmt;
#ifdef __ANDROID__
        ci.renderPass = android_render_pass(fmt, 0, 1, 1);
#else
        ci.pNext = &rci;
#endif
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = s_pp_layout;
        if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &pipe) != VK_SUCCESS)
            pipe = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs) vkDestroyShaderModule(s_dev, fs, NULL);
    if (!pipe) {
        NFS_LOG_ERROR("graphics", "  [VK] " "FXAA pipeline failed; presenting with a blit\n");
        s_fxaa = 0;
        return VK_NULL_HANDLE;
    }
    i = s_pp[0].pipe ? 1 : 0;
    if (s_pp[i].pipe)
        vkDestroyPipeline(s_dev, s_pp[i].pipe, NULL);   /* a third format: never in practice */
    s_pp[i].fmt = fmt;
    s_pp[i].pipe = pipe;
    return pipe;
}

/* Surface s, FXAA'd and scaled into the rectangle (dx, dy, dw, dh) of dst
 * (cleared to black around it), left in layout `final`. Recorded outside
 * rendering; 0 = not recorded (use the blit). */
static int present_fxaa(VkSurf *s, VkImage dst, VkImageView dview, VkFormat fmt, VkExtent2D ext,
                        int dx, int dy, int dw, int dh, VkImageLayout final,
                        VkPipelineStageFlags final_stage, VkExtent2D logical, uint32_t rotation, int antialias)
{
    VkPipeline pipe = pp_pipe(fmt);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkRect2D sc = { { dx, dy }, { (uint32_t)dw, (uint32_t)dh } };
    sc = present_physical_rect(logical, sc, rotation);
    VkViewport vp = { (float)sc.offset.x, (float)sc.offset.y,
        (float)sc.extent.width, (float)sc.extent.height, 0.0f, 1.0f };
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    float pc[10];

    if (!pipe || !dview)
        return 0;
    color_ready(s);
    end_rendering();
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    ca.imageView = dview;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[3] = 1.0f;
    ri.renderArea.extent = ext;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (s_f->gpu_queries) s_f->gpu_passes++;
    p_begin_rendering(s_cb, &ri);
    vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdSetViewport(s_cb, 0, 1, &vp);
    vkCmdSetScissor(s_cb, 0, 1, &sc);
    ii.sampler = s_pp_sampler;
    ii.imageView = s->view;
    ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    wr.dstBinding = 0;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pp_layout, 0, 1, &wr);
    pc[0] = (float)dx; pc[1] = (float)dy; pc[2] = (float)dw; pc[3] = (float)dh;
    pc[4] = 1.0f / (float)s->pw; pc[5] = 1.0f / (float)s->ph;
    pc[6] = s_fxaa_subpix; pc[7] = (float)(rotation | (antialias ? 0u : 4u));
    pc[8] = (float)logical.width; pc[9] = (float)logical.height;
    vkCmdPushConstants(s_cb, s_pp_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(s_cb, 3, 1, 0, 0);
    p_end_rendering(s_cb);
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = final == VK_IMAGE_LAYOUT_GENERAL ? VK_ACCESS_MEMORY_READ_BIT : 0;
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = final;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, final_stage,
                         0, 0, NULL, 0, NULL, 1, &b);
    s_dyn_valid = 0;
    return 1;
}

/* RECOMP_GL_DUMP while headless: the FXAA'd frame too, at the surface's
 * size (<prefix>NNNNN_fxaa.bmp), to check the pass without a window. */
static void dump_fxaa(VkSurf *s, const char *path)
{
    static VkSurf t;
    if (t.image && (t.pw != s->pw || t.ph != s->ph)) {
        garbage_add(t.image, t.view, t.mem);
        memset(&t, 0, sizeof t);
    }
    if (!t.image) {
        t.pw = s->pw; t.ph = s->ph;
        if (!make_image(t.pw, t.ph, VK_FORMAT_B8G8R8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, &t.image, &t.view, &t.mem)) {
            memset(&t, 0, sizeof t);
            return;
        }
    }
    {
        VkExtent2D ext = { t.pw, t.ph };
        if (present_fxaa(s, t.image, t.view, VK_FORMAT_B8G8R8A8_UNORM, ext, 0, 0,
                         (int)t.pw, (int)t.ph, VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, ext, 0, 1))
            dump_surface(&t, path);
    }
}

static void vk_flip_impl(void)
{
    static int dump_every = -1;
    static char dump_prefix[256];
    VkSurf *s = s_last;
    uint32_t idx = 0;
    int have_image = 0;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT |
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

    if (!ready())
        return;
    pend_flush();
    s_native_ui_phase = 0; /* also recover from a skipped closing marker */
    s_frame++;
#ifdef __ANDROID__
    scene_instance_poll();
    draw_audit_flip(s_frame, s_inst_on || s_reflection_instance_mode == 1 || s_main_instance_mode == 1);
#endif
    if (s_frame % 300 == 0) {
        pool_report();
#ifdef __ANDROID__
        if (indexed_tiles_enabled()) {
            NFS_LOG_INFO("performance", "[VKP8] frame=%u calls=%llu tiled=%llu scalar=%llu invalid=%llu tiled_pixels=%llu scalar_pixels=%llu (since report)\n",
                s_frame, (unsigned long long)s_indexed_stats.calls,
                (unsigned long long)s_indexed_stats.tiled,
                (unsigned long long)s_indexed_stats.scalar,
                (unsigned long long)s_indexed_stats.invalid,
                (unsigned long long)s_indexed_stats.tiled_pixels,
                (unsigned long long)s_indexed_stats.scalar_pixels);
            memset(&s_indexed_stats, 0, sizeof s_indexed_stats);
        }
        if (uniform_cache_mode()) {
            NFS_LOG_INFO("performance", "[VKUBO] frame=%u vs_requests=%llu vs_hits=%llu fs_requests=%llu fs_hits=%llu vs_skipped=%llu fs_skipped=%llu uploaded_bytes=%llu reused_bytes=%llu (since report)\n",
                s_frame, (unsigned long long)s_uniform_stats.vs_requests,
                (unsigned long long)s_uniform_stats.vs_hits,
                (unsigned long long)s_uniform_stats.fs_requests,
                (unsigned long long)s_uniform_stats.fs_hits,
                (unsigned long long)s_uniform_stats.vs_skipped,
                (unsigned long long)s_uniform_stats.fs_skipped,
                (unsigned long long)s_uniform_stats.uploaded_bytes,
                (unsigned long long)s_uniform_stats.reused_bytes);
            memset(&s_uniform_stats, 0, sizeof s_uniform_stats);
        }
        if (s_texture_snapshot_mode == 1) {
            NFS_LOG_INFO("performance", "[VKTEXS] frame=%u checks=%llu hits=%llu captures=%llu allocations=%llu oom=%llu skipped=%llu live=%u live_bytes=%zu (since report)\n",
                s_frame, (unsigned long long)s_texture_snapshot_stats.checks,
                (unsigned long long)s_texture_snapshot_stats.hits,
                (unsigned long long)s_texture_snapshot_stats.captures,
                (unsigned long long)s_texture_snapshot_stats.allocations,
                (unsigned long long)s_texture_snapshot_stats.oom,
                (unsigned long long)s_texture_snapshot_stats.skipped,
                s_texture_snapshot_live, (size_t)s_texture_snapshot_live * sizeof(VkTextureHashSnapshot));
            memset(&s_texture_snapshot_stats, 0, sizeof s_texture_snapshot_stats);
        }
        if (index_stats_enabled()) {
            NFS_LOG_INFO("graphics", "[VKIDX] frame=%u fused=%d uploads16=%llu uploads32=%llu source_indices=%llu written_indices=%llu upload_bytes=%llu nonzero_base_indices=%llu expansion_bytes_avoided=%llu (since report)\n",
                s_frame, index_fuse_enabled(), (unsigned long long)s_index_stats.uploads16,
                (unsigned long long)s_index_stats.uploads32, (unsigned long long)s_index_stats.source_indices,
                (unsigned long long)s_index_stats.written_indices, (unsigned long long)s_index_stats.upload_bytes,
                (unsigned long long)s_index_stats.nonzero_base_indices,
                (unsigned long long)s_index_stats.expansion_bytes_avoided);
            memset(&s_index_stats, 0, sizeof s_index_stats);
        }
        if (vertex_cache_mode()) {
            NFS_LOG_INFO("graphics", "[VKVTX] frame=%u mode=%d draws=%llu eligible=%llu hits=%llu copied_bytes=%llu reusable_bytes=%llu reused_bytes=%llu binds=%llu skipped_binds=%llu (since report)\n",
                s_frame, vertex_cache_mode(),
                (unsigned long long)s_vertex_stats.draws, (unsigned long long)s_vertex_stats.eligible,
                (unsigned long long)s_vertex_stats.hits, (unsigned long long)s_vertex_stats.copied_bytes,
                (unsigned long long)s_vertex_stats.reusable_bytes, (unsigned long long)s_vertex_stats.reused_bytes,
                (unsigned long long)s_vertex_stats.binds, (unsigned long long)s_vertex_stats.skipped_binds);
            memset(&s_vertex_stats, 0, sizeof s_vertex_stats);
        }
#endif
        if (native_ui_enabled())
            NFS_LOG_INFO("graphics", "[VKUI] frame=%u switches=%llu restores=%llu preserve_copies=%llu ui_draws=%llu markers=%llu/%llu\n",
                s_frame, (unsigned long long)s_native_ui_switches,
                (unsigned long long)s_native_ui_restores, (unsigned long long)s_native_ui_preserves,
                (unsigned long long)s_native_ui_draws,
                (unsigned long long)s_native_ui_begins, (unsigned long long)s_native_ui_ends);
        if (cube_early_enabled())
            NFS_LOG_INFO("graphics", "[VKCUBE] frame=%u early=%u lazy=%u early_used=%u same_frame_fallback=%u\n",
                s_frame, s_cube_early_builds, s_cube_lazy_builds,
                s_cube_early_hits, s_cube_early_fallbacks);
        NFS_LOG_DEBUG("graphics", "[vkkick] threshold %d, %u early submits (frame %u)\n",
                s_kick_n, s_st_kicks, s_frame);
    }
    if (s_inst_alt)
        s_inst_on = s_frame & 1;
    {
        static int st = -1;
        static uint32_t st_frame;
        if (st < 0) {
            const char *e = getenv("RECOMP_DRAW_STATS");
            st = e && *e == '1';
#ifdef __ANDROID__
            char property[PROP_VALUE_MAX] = {0};
            if (!e && __system_property_get("debug.nfsu.draw_stats", property) > 0)
                st = !strcmp(property, "1");
#endif
        }
        if (st && s_frame - st_frame >= 300) {
            NFS_LOG_DEBUG("graphics", "[vk] per frame: %u draws -> %u draw calls (%u instances appended, %u constant sets reused, %u register scans)\n",
                    s_st_draws / (s_frame - st_frame), s_st_calls / (s_frame - st_frame),
                    s_st_inst / (s_frame - st_frame), s_st_creuse / (s_frame - st_frame),
                    s_st_reg_scans / (s_frame - st_frame));
            s_st_reg_scans = 0;
            s_st_draws = s_st_calls = s_st_inst = s_st_creuse = 0;
            st_frame = s_frame;
        }
    }
    {
        static uint64_t last_ns, window_ns;
        static int lines;
        uint64_t now = hz_now();
        nfsu_perf_frame(s_frame, now);
        if (last_ns) {
            uint64_t dt = now - last_ns;
            if (now - window_ns > 10000000000ull) { window_ns = now; lines = 0; }
            if (dt > 50000000ull && lines++ < 30) {
                NFS_LOG_DEBUG("graphics", "[hitch] frame %u: %.0f ms -- %u programs compiled (%.0f ms),"
                        " %u textures %.1f MB (%.0f ms), %u draws\n", s_frame, dt / 1e6,
                        s_hz_progs, s_hz_prog_ns / 1e6, s_hz_texs,
                        s_hz_tex_bytes / 1048576.0, s_hz_tex_ns / 1e6, s_hz_draws);
                NFS_LOG_DEBUG("graphics", "[texstage] frame %u: hash=%.2f image=%.2f staging=%.2f decode=%.2f dxt=%.2f upload=%.2f mips=%.2f snapshot=%.2f worker_wait=%.2f worker_cpu=%.2f worker_copy=%.2f ms\n",
                    s_frame, s_hz_tex_stage[0] / 1e6, s_hz_tex_stage[1] / 1e6,
                    s_hz_tex_stage[2] / 1e6, s_hz_tex_stage[3] / 1e6,
                    s_hz_tex_stage[4] / 1e6, s_hz_tex_stage[5] / 1e6,
                    s_hz_tex_stage[6] / 1e6, s_hz_tex_stage[7] / 1e6,
                    s_hz_tex_stage[8] / 1e6, s_hz_tex_stage[9] / 1e6,
                    s_hz_tex_stage[10] / 1e6);
            }
        }
        memset(s_hz_tex_stage, 0, sizeof s_hz_tex_stage);
        last_ns = now;
        s_hz_progs = s_hz_texs = s_hz_draws = 0;
        s_hz_prog_ns = s_hz_tex_ns = s_hz_tex_bytes = 0;
    }
    {
        static int on = -1;
        static uint32_t last_frame;
        static struct timespec last;
        struct timespec now;
        if (on < 0) {
            const char *e = getenv("RECOMP_FPS_LOG");
            on = e && *e == '1';
            clock_gettime(CLOCK_MONOTONIC, &last);
        }
        if (on) {
            double dt;
            clock_gettime(CLOCK_MONOTONIC, &now);
            dt = (double)(now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9;
            if (dt >= 10.0) {
                extern void xbox_vblank_report(double, char *, size_t);
                char vb[128];
                xbox_vblank_report(dt, vb, sizeof vb);
                NFS_LOG_DEBUG("graphics", "[fps] %.1f fps (frame %u), %s\n",
                        (s_frame - last_frame) / dt, s_frame, vb);
                last_frame = s_frame;
                last = now;
            }
        }
    }
    if (dump_every < 0) {
        const char *dd = getenv("RECOMP_GL_DUMP");
        dump_every = 0;
        if (dd && *dd) {
            const char *comma = strchr(dd, ',');
            size_t nn = comma ? (size_t)(comma - dd) : strlen(dd);
            if (nn >= sizeof dump_prefix) nn = sizeof dump_prefix - 1;
            memcpy(dump_prefix, dd, nn);
            dump_prefix[nn] = 0;
            dump_every = comma ? atoi(comma + 1) : 60;
            if (dump_every <= 0) dump_every = 60;
        }
    }
    end_rendering();
    s_rt = NULL;
    s_rt_depth = NULL;
#ifdef __ANDROID__
    if (s && s_drew_any) mark_screen_target(s);
    /* One completed guest command sequence per nonzero request token.
     * This frame's logging is excluded from benchmarks. */
    {
        static char traced_request[PROP_VALUE_MAX];
        if (s_frame % 300 == 0) {
            char property[PROP_VALUE_MAX] = {0};
            __system_property_get("debug.nfsu.trace_target", property);
            if (*property && strcmp(property, "0") && strcmp(property, traced_request)) {
                snprintf(traced_request, sizeof traced_request, "%s", property);
                NFS_LOG_INFO("graphics", "[PASSSEQ] request=%s frame=%u passes=%u timestamps=%d\n",
                    property, s_frame, s_f->gpu_pass_count, s_f->gpu_queries != VK_NULL_HANDLE);
                for (uint32_t i = 0; i < s_f->gpu_pass_count; i++)
                    NFS_LOG_INFO("graphics", "[PASSSEQ] frame=%u pass=%u target=%08X size=%ux%u"
                        " clears=%u draws=%llu indices=%llu end=%s depth=%u\n",
                        s_frame, i, s_f->gpu_targets[i].target,
                        s_f->gpu_targets[i].width, s_f->gpu_targets[i].height,
                        s_f->gpu_targets[i].clears,
                        (unsigned long long)s_f->gpu_targets[i].draws,
                        (unsigned long long)s_f->gpu_targets[i].indices,
                        s_f->gpu_targets[i].end_reason ? s_f->gpu_targets[i].end_reason : "unknown",
                        s_f->gpu_targets[i].depth);
            }
        }
    }
#endif
    {
        int pct = nv2a_vk_scale_pct;
        double k = pct < 50 ? 0.0 : pct > 400 ? 4.0 : pct / 100.0;
        int sq = s_square_env && nv2a_vk_square;
        if (!(k > 0.0))
            k = s_scale;
        if (k != s_scale || sq != s_square) {
            s_square = sq;
            rescale_surfaces(k);
        }
    }
#ifdef __ANDROID__
    /* One-shot developer snapshot. Readback deliberately stalls; never use
     * this frame/window as a performance sample. No guest state is changed. */
    {
        static int targets_dumped;
        if (!targets_dumped && s_frame % 300 == 0) {
            char property[PROP_VALUE_MAX] = {0};
            __system_property_get("debug.nfsu.dump_targets", property);
            if (strcmp(property, "1") == 0) {
                targets_dumped = 1;
                for (unsigned i = 0; i < VK_MAX_SURF; i++) {
                    VkSurf *target = &s_surf[i];
                    if (!target->image || s_frame - target->used > 1) continue;
                    char path[160];
                    snprintf(path, sizeof path, "logs/target-%08X-%ux%u.bmp",
                        target->va, target->pw, target->ph);
                    NFS_LOG_INFO("graphics", "[TARGETDUMP] %s guest=%ux%u aa=%ux%u\n",
                        path, target->w, target->h, target->aa_sx, target->aa_sy);
                    barrier_all();
                    dump_surface(target, path);
                }
                NFS_LOG_INFO("graphics", "[TARGETDUMP] complete frame=%u\n", s_frame);
            }
        }
    }
#endif
    if (s && s_drew_any && dump_every && ((s_frame % (uint32_t)dump_every) == 0
                                          || (s_inst_alt && s_frame % (uint32_t)dump_every == 1))) {
        char path[320];
        snprintf(path, sizeof path, "%s%05u.bmp", dump_prefix, s_frame);
        dump_surface(s, path);
        if (s_headless && fxaa_on()) {
            snprintf(path, sizeof path, "%s%05u_fxaa.bmp", dump_prefix, s_frame);
            barrier_all();
            dump_fxaa(s, path);
        }
    }
    color_ready(s);
    barrier_all();

    if (s_f->gpu_queries)
        vkCmdWriteTimestamp(s_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_f->gpu_queries, 1);
    VT("flip %u: surface %08X drew %d, acquiring\n", s_frame, s ? s->va : 0, s_drew_any);
#ifdef __ANDROID__
    if (!s_headless) android_prepare_presentation();
#endif
    if (!s_headless && s_swapchain) {
        uint64_t perf_acquire = nfsu_perf_begin();
        VkResult rr = vkAcquireNextImageKHR(s_dev, s_swapchain,
#ifdef __ANDROID__
                                            /* Pause can race the event drain above. Bound the
                                             * wait so the next flip can service that event. */
                                            100000000ull,
#else
                                            UINT64_MAX,
#endif
                                            s_f->acquired, VK_NULL_HANDLE, &idx);
        nfsu_perf_end(NFSU_PERF_VK_ACQUIRE, perf_acquire);
        if (rr == VK_ERROR_OUT_OF_DATE_KHR || rr == VK_ERROR_SURFACE_LOST_KHR) {
#ifdef __ANDROID__
            NFS_LOG_DEBUG("graphics", "  [VK] " "Android acquire requires presentation rebuild: %d\n", rr);
            s_android_present = rr == VK_ERROR_SURFACE_LOST_KHR
                ? ANDROID_REBUILD_SURFACE : ANDROID_REBUILD_SWAPCHAIN;
#else
            vkDeviceWaitIdle(s_dev);
            create_swapchain();
#endif
        } else if (rr == VK_SUCCESS || rr == VK_SUBOPTIMAL_KHR) {
            VkImage dst = s_sc_images[idx];
            VT("flip %u: acquired image %u\n", s_frame, idx);
            VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkClearColorValue black = { { 0, 0, 0, 1 } };
            int dw = 0, dh = 0, dx = 0, dy = 0;
            have_image = 1;
            if (s && s_drew_any) {
                VkRect2D output = native_ui_output_rect(s);
                dw = (int)output.extent.width; dh = (int)output.extent.height;
                dx = output.offset.x; dy = output.offset.y;
            }
            int antialias = fxaa_on();
            if (dw > 0 && dh > 0 && (antialias || s_sc_rotation)
                && present_fxaa(s, dst, s_sc_views[idx], s_sc_format, s_sc_extent, dx, dy, dw, dh,
                                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_sc_logical_extent, s_sc_rotation, antialias))
                goto presented;
#ifdef __ANDROID__
            if (s_sc_rotation && dw > 0 && dh > 0) {
                /* A missing pipeline/view cannot safely use an unrotated
                 * transfer blit into a rotated swapchain. Clear this frame
                 * and rebuild with the legacy path on the next flip. */
                NFS_LOG_ERROR("graphics", "[VKROT] final draw unavailable; restoring legacy presentation\n");
                s_android_prerotate_failed = 1;
                s_android_present = ANDROID_REBUILD_SWAPCHAIN;
                dw = dh = 0;
            }
#endif
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dst;
            b.subresourceRange = rg;
            vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b);
            vkCmdClearColorImage(s_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
            if (dw > 0 && dh > 0) {
                VkImageBlit bl;
                VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 1, &mb, 0, NULL, 0, NULL);
                memset(&bl, 0, sizeof bl);
                bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                bl.srcSubresource.layerCount = 1;
                bl.srcOffsets[1].x = (int32_t)s->pw;
                bl.srcOffsets[1].y = (int32_t)s->ph;
                bl.srcOffsets[1].z = 1;
                bl.dstSubresource = bl.srcSubresource;
                bl.dstOffsets[0].x = dx;
                bl.dstOffsets[0].y = dy;
                bl.dstOffsets[1].x = dx + dw;
                bl.dstOffsets[1].y = dy + dh;
                bl.dstOffsets[1].z = 1;
                if (s_f->gpu_queries) s_f->gpu_blits++;
                vkCmdBlitImage(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, dst,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
            }
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = 0;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        presented:;
        }
    }
    if (s_f->gpu_queries)
        vkCmdWriteTimestamp(s_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_f->gpu_queries, 2);
    VT("flip %u: submit (image %d)\n", s_frame, have_image);
    vkEndCommandBuffer(s_cb);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cb;
    if (have_image) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &s_f->acquired;
        si.pWaitDstStageMask = &ws;
        si.signalSemaphoreCount = 1;
#ifdef __ANDROID__
        si.pSignalSemaphores = &s_sc_rendered[idx];
#else
        si.pSignalSemaphores = &s_f->rendered;
#endif
    }
    uint64_t perf_submit = nfsu_perf_begin();
    if (vkQueueSubmit(s_queue, 1, &si, s_f->fence) != VK_SUCCESS)
        NFS_LOG_ERROR("graphics", "  [VK] " "vkQueueSubmit failed\n");
    nfsu_perf_end(NFSU_PERF_VK_SUBMIT, perf_submit);
    s_f->submitted = 1;
    if (have_image) {
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        VkResult pr;
        pi.waitSemaphoreCount = 1;
#ifdef __ANDROID__
        pi.pWaitSemaphores = &s_sc_rendered[idx];
#else
        pi.pWaitSemaphores = &s_f->rendered;
#endif
        pi.swapchainCount = 1;
        pi.pSwapchains = &s_swapchain;
        pi.pImageIndices = &idx;
        VT("flip %u: vkQueuePresentKHR\n", s_frame);
        uint64_t perf_present = nfsu_perf_begin();
        pr = vkQueuePresentKHR(s_queue, &pi);
        nfsu_perf_end(NFSU_PERF_VK_PRESENT, perf_present);
#ifdef __ANDROID__
        if (pr == VK_SUBOPTIMAL_KHR && s_sc_rotation) {
            static uint32_t checked;
            if (s_frame - checked >= 30) {
                VkSurfaceCapabilitiesKHR caps;
                checked = s_frame;
                if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pd, s_surface, &caps) == VK_SUCCESS
                    && (present_rotation(caps.currentTransform) != s_sc_rotation
                        || caps.currentExtent.width != s_sc_logical_extent.width
                        || caps.currentExtent.height != s_sc_logical_extent.height))
                    s_android_present = ANDROID_REBUILD_SWAPCHAIN;
            }
        }
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR) {
            NFS_LOG_DEBUG("graphics", "  [VK] " "Android present requires presentation rebuild: %d\n", pr);
            s_android_present = pr == VK_ERROR_SURFACE_LOST_KHR
                ? ANDROID_REBUILD_SURFACE : ANDROID_REBUILD_SWAPCHAIN;
        }
#else
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) {
            vkDeviceWaitIdle(s_dev);
            create_swapchain();
        }
#endif
    }
    {
        static uint64_t last_save;
        uint64_t now = hz_now();
        if (s_pipes_unsaved && now - last_save > 20000000000ull) {
            last_save = now;
            pcache_save();
        }
    }
    VT("flip %u: presented, waiting for frame slot\n", s_frame);
    s_fi = (s_fi + 1) % VK_FRAMES;
    frame_begin();
    VT("flip %u: next frame recording\n", s_frame);
    s_dyn_valid = 0;
#if !defined(__SWITCH__) && !defined(__ANDROID__)
    if (s_win) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) { }
    }
#endif
}

static void vk_flip(void)
{
    uint64_t start = nfsu_perf_begin();
    vk_flip_impl();
    nfsu_perf_end(NFSU_PERF_VK_FLIP, start);
    nfsu_perf_poll();
}

static void vk_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    (void)s; (void)b;                        /* draw_raw handles every batch */
}

static Nv2aBackend s_backend = {
    vk_clear,
    vk_draw,
    vk_flip,
    vk_draw_raw,
    NV2A_BACKEND_RAW_DIRECT,
    native_ui_phase,
};

void nv2a_vk_install(void)
{
#ifdef __ANDROID__
    if (index_fuse_enabled()) s_backend.flags |= NV2A_BACKEND_INDEX_BASE;
#endif
    nv2a_backend_register(&s_backend);
    NFS_LOG_INFO("graphics", "[BOOT] NV2A Vulkan renderer registered\n");
}
