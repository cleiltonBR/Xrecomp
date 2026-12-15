/**
 * GPU render back end for the pushbuffer executor: Vulkan, phase 1
 * (Android only). The GLES back end (nv2a_gl.c) is the mature one; this is
 * the same contract (nv2a_backend.h) on Vulkan so that a custom driver the
 * player supplied -- a Mesa Turnip build, opened through libxba_vkdriver.so
 * exactly as the N64 Vulkan RDP opens it (consoles/n64/runtime/
 * n64_vk_driver.c) -- can draw Xbox titles, which the GLES renderer cannot
 * use at all.
 *
 * Selected with RECOMP_GPU=vulkan (or "vk"), nv2a_vk_install_from_env,
 * called by the presenter before the GL install: a probe creates the
 * instance (custom driver first when RECOMP_VK_DRIVER_* selects one, the
 * system driver when that fails or none is selected) and a device with a
 * graphics queue, and those are the objects the back end keeps. A failed
 * probe logs why, rewrites RECOMP_GPU to "gles" and returns 0, so the
 * presenter falls back to the GLES back end instead of the CPU rasteriser.
 *
 * Phase 1 scope: no NV2A_BACKEND_CAP_PIXEL / CAP_PROGRAM, so the executor
 * hands over surface-pixel triangles with diffuse colour, texel-space UVs
 * and the stage-0 texture, and the fragment shader is texel * diffuse with
 * the alpha test. Blend, depth, stencil, cull, colour mask and polygon
 * offset are pipeline state, cached by key; viewport, scissor, blend
 * constants, stencil masks/reference and depth bias are dynamic.
 * NV2A_BACKEND_CAP_CULL is set (and only that): without it triangle strips
 * arrive as (i, i+1, i+2) with alternating winding and culling would drop
 * every second triangle of a strip (nv2a_backend.h, CAP_CULL).
 *
 * Render targets are RGBA8 images keyed by colour-surface address (the
 * guest layout -- pitch, swizzle, 16-bit formats -- is converted on seed
 * and read-back, as nv2a_gl.c does), depth/stencil a D24S8 (or D32S8)
 * image per zeta address. There is no swapchain: present submits, waits,
 * reads the target back, writes it into guest memory in the surface's own
 * format and hands the window the same pixels as host_px
 * (NV2A_HOST_FORMAT_RGBX8888); a sync present leaves ready == now with the
 * pixels in guest memory. One command buffer accumulates draws (a render
 * pass stays open across consecutive draws into one target) and is
 * submitted and waited on at present, at a read-back a sampled texture
 * needs, and whenever a cache must drop objects the buffer references.
 *
 * Async shader compilation (RECOMP_GPU_ASYNC_SHADERS, Settings > Graphics,
 * on unless =0, the same switch as the GLES back end): a new pipeline key
 * is queued to a worker thread that calls vkCreateGraphicsPipelines off
 * the draw path (deduplicated by key); a draw/clear whose pipeline is
 * still compiling is skipped (counted, [SHADER] in the ~10 s heartbeat)
 * and draws normally once ready, instead of stalling the frame. =0
 * compiles at the draw, as phase 1 did. Either way pipelines go through
 * a VkPipelineCache persisted under <save>/shadercache/<title>/
 * vk-pipelines.bin (header-validated against this device/driver), so
 * later starts compile less. The small "SHADERS: COMPILING..." badge
 * (host_shader_progress) reports compiles during gameplay; it never
 * blocks drawing.
 *
 * Not yet (phase 2): register combiners and the other texture stages
 * (CAP_PIXEL), vertex programs (CAP_PROGRAM), mip levels and cube/volume
 * textures (level 0 / first face or slice is sampled), border colours
 * (clamp-to-edge instead), MSAA / anti-aliased surfaces at more than the
 * guest size, an internal resolution scale, visibility (zpass) counts,
 * and a D3D8 HLE path. Guest CPU writes into a target are merged at bind
 * and present (a snapshot compare, as nv2a_gl.c), not per draw.
 *
 * No -lvulkan: libvulkan.so (or the custom driver's handle) is dlopened
 * and every entry point comes from vkGetInstanceProcAddr /
 * vkGetDeviceProcAddr. Off Android the file is a stub that declines.
 */
#include "nv2a_vk.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int env_is_vulkan(const char *e)
{
    char buf[16];
    size_t i, n;

    if (!e)
        return 0;
    n = strlen(e);
    if (n >= sizeof buf)
        return 0;
    for (i = 0; i < n; i++)
        buf[i] = (char)tolower((unsigned char)e[i]);
    buf[n] = 0;
    return strcmp(buf, "vulkan") == 0 || strcmp(buf, "vk") == 0;
}

#if !defined(__ANDROID__)

int nv2a_vk_install_from_env(void)
{
    if (!env_is_vulkan(getenv("RECOMP_GPU")))
        return 0;
    fprintf(stderr, "  [DRIVER] api=Vulkan selected=system applied=no"
                    " driverName=unknown driverInfo=unknown device=none"
                    " (Vulkan back end is Android-only for now)\n");
    fprintf(stderr, "  [GPUVK] Vulkan unavailable on this platform;"
                    " falling back to GLES\n");
    setenv("RECOMP_GPU", "gles", 1);
    return 0;
}

#else /* __ANDROID__ */

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform/host_shader_progress.h"   /* the shader badge (XBA-314) */

#include "nv2a_backend.h"
#include "nv2a_vk_shaders.h"
#include "d3d/d3d8_swizzle.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

static uint8_t *guest(uint32_t va)
{
    return (uint8_t *)xbox_GetMemoryOffset() + va;
}

/* 64-bit hash of guest bytes, eight at a time (nv2a_gl.c's hash_bytes):
 * a texture is re-uploaded when this changes. */
static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n, w;
    size_t i;

    for (i = 0; i + 8 <= n; i += 8) {
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    for (; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static const char *env_or_null(const char *k)
{
    const char *v = getenv(k);
    return v && *v ? v : NULL;
}

/* ---- entry points -------------------------------------------------------- */

typedef struct {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkResetFences ResetFences;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkUnmapMemory UnmapMemory;
    PFN_vkFlushMappedMemoryRanges FlushMappedMemoryRanges;
    PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCreateSampler CreateSampler;
    PFN_vkDestroySampler DestroySampler;
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkDestroyRenderPass DestroyRenderPass;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkDestroyFramebuffer DestroyFramebuffer;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkCreatePipelineCache CreatePipelineCache;
    PFN_vkDestroyPipelineCache DestroyPipelineCache;
    PFN_vkGetPipelineCacheData GetPipelineCacheData;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
    PFN_vkCreateDescriptorPool CreateDescriptorPool;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
    PFN_vkResetDescriptorPool ResetDescriptorPool;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
    PFN_vkCmdSetViewport CmdSetViewport;
    PFN_vkCmdSetScissor CmdSetScissor;
    PFN_vkCmdSetBlendConstants CmdSetBlendConstants;
    PFN_vkCmdSetStencilCompareMask CmdSetStencilCompareMask;
    PFN_vkCmdSetStencilWriteMask CmdSetStencilWriteMask;
    PFN_vkCmdSetStencilReference CmdSetStencilReference;
    PFN_vkCmdSetDepthBias CmdSetDepthBias;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDraw CmdDraw;
    PFN_vkCmdClearAttachments CmdClearAttachments;
} VkApi;

static VkApi A;

/* ---- custom driver (the N64 pattern, n64_vk_driver.c) -------------------- */
/* The trial marker is honoured and written the same way: a driver that
 * crashed the last start is skipped for the system one until the player
 * picks it again, and last_start / <id>.status tell the app the outcome. */

#define VKD_PATH_MAX 1024

static struct {
    char dir[VKD_PATH_MAX];   /* RECOMP_VK_DRIVER_DIR, trailing '/' */
    char state[VKD_PATH_MAX]; /* its parent, when that is vk_drivers */
    char id[128];
    int has_state;
    int open;                 /* marker written, done() not called yet */
} vkd;

static int custom_selected(void)
{
    const char *force = env_or_null("RECOMP_VK_DRIVER");
    if (force && strcmp(force, "system") == 0)
        return 0;
    return env_or_null("RECOMP_VK_DRIVER_DIR") != NULL;
}

static void vkd_write_file(const char *name, const char *text)
{
    char path[VKD_PATH_MAX + 192];
    FILE *f;

    if (!vkd.has_state)
        return;
    snprintf(path, sizeof path, "%s/%s", vkd.state, name);
    f = fopen(path, "w");
    if (!f)
        return;
    fputs(text, f);
    fclose(f);
}

static int vkd_id_is_file_name(const char *id)
{
    const char *p;

    if (!*id)
        return 0;
    for (p = id; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
              || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            return 0;
    return 1;
}

static void vkd_last_start(const char *status)
{
    char line[200], name[160];

    snprintf(line, sizeof line, "%s %s\n", vkd.id, status);
    vkd_write_file("last_start", line);
    if (vkd_id_is_file_name(vkd.id)) {
        snprintf(name, sizeof name, "%s.status", vkd.id);
        snprintf(line, sizeof line, "%s\n", status);
        vkd_write_file(name, line);
    }
}

static void vkd_done(const char *status)
{
    char path[VKD_PATH_MAX + 32];

    if (!vkd.open)
        return;
    vkd.open = 0;
    if (vkd.has_state) {
        snprintf(path, sizeof path, "%s/trying", vkd.state);
        remove(path);
    }
    vkd_last_start(status);
}

/* The directory this code was loaded from (Android: the native library
 * directory, where adrenotools' hook libraries live). */
static int own_dir(char *out, size_t n)
{
    Dl_info info;
    char *slash;

    if (!dladdr((void *)&own_dir, &info) || !info.dli_fname
        || info.dli_fname[0] != '/')
        return 0;
    snprintf(out, n, "%s", info.dli_fname);
    slash = strrchr(out, '/');
    if (!slash)
        return 0;
    *slash = 0;
    return 1;
}

/* The selected custom driver's vkGetInstanceProcAddr, or NULL (none
 * selected, forced system, skipped by the trial marker, or the open
 * failed -- each logged). On success the marker is written and the caller
 * must vkd_done() with the outcome. */
static PFN_vkGetInstanceProcAddr custom_driver_open(void)
{
    const char *dir, *lib;
    char hooks[VKD_PATH_MAX], path[VKD_PATH_MAX + 256], marker[200];
    void *wrapper, *handle;
    typedef void *(*open_fn)(const char *, const char *, const char *);
    typedef const char *(*error_fn)(void);
    open_fn xopen;
    error_fn xerror;
    size_t dl, sl;
    char *slash;
    const char *base, *parent;

    vkd.open = 0;
    vkd.id[0] = 0;
    vkd.has_state = 0;
    if (!custom_selected())
        return NULL;
    dir = env_or_null("RECOMP_VK_DRIVER_DIR");
    lib = env_or_null("RECOMP_VK_DRIVER_LIB");
    dl = strlen(dir);
    snprintf(vkd.dir, sizeof vkd.dir, "%s%s", dir,
             dir[dl - 1] == '/' ? "" : "/");
    snprintf(vkd.state, sizeof vkd.state, "%s", vkd.dir);
    sl = strlen(vkd.state);
    while (sl > 1 && vkd.state[sl - 1] == '/')
        vkd.state[--sl] = 0;
    slash = strrchr(vkd.state, '/');
    base = slash ? slash + 1 : vkd.state;
    snprintf(vkd.id, sizeof vkd.id, "%s",
             env_or_null("RECOMP_VK_DRIVER_ID")
                 ? env_or_null("RECOMP_VK_DRIVER_ID") : base);
    vkd.id[strcspn(vkd.id, " \t\r\n")] = 0;
    if (slash && slash != vkd.state)
        *slash = 0;
    else
        snprintf(vkd.state, sizeof vkd.state, ".");
    parent = strrchr(vkd.state, '/');
    vkd.has_state = strcmp(parent ? parent + 1 : vkd.state, "vk_drivers") == 0;

    if (vkd.dir[0] != '/' || !lib || strchr(lib, '/')) {
        fprintf(stderr, "  [GPUVK] custom driver %s: RECOMP_VK_DRIVER_DIR"
                        " must be absolute and RECOMP_VK_DRIVER_LIB a file"
                        " name (%s, %s); system driver\n",
                vkd.id, vkd.dir, lib ? lib : "unset");
        vkd_last_start("open_failed");
        return NULL;
    }
    if (vkd.has_state) {
        char line[160] = "";
        FILE *f;

        snprintf(path, sizeof path, "%s/trying", vkd.state);
        f = fopen(path, "r");
        if (f) {
            if (!fgets(line, sizeof line, f))
                line[0] = 0;
            fclose(f);
        }
        line[strcspn(line, "\r\n")] = 0;
        if (strcmp(line, vkd.id) == 0) {
            fprintf(stderr, "  [GPUVK] custom driver %s did not survive the"
                            " last start (trial marker); skipped until it"
                            " is picked again, system driver\n", vkd.id);
            vkd_last_start("crashed");
            return NULL;
        }
    }
    snprintf(path, sizeof path, "%s%s", vkd.dir, lib);
    if (access(path, R_OK) != 0) {
        fprintf(stderr, "  [GPUVK] custom driver %s: no file %s;"
                        " system driver\n", vkd.id, path);
        vkd_last_start("open_failed");
        return NULL;
    }
    if (env_or_null("RECOMP_VK_HOOK_DIR"))
        snprintf(hooks, sizeof hooks, "%s", env_or_null("RECOMP_VK_HOOK_DIR"));
    else if (!own_dir(hooks, sizeof hooks))
        hooks[0] = 0;

    snprintf(marker, sizeof marker, "%s\n", vkd.id);
    vkd_write_file("trying", marker);
    vkd.open = 1;

    wrapper = dlopen("libxba_vkdriver.so", RTLD_NOW | RTLD_LOCAL);
    if (!wrapper) {
        const char *e = dlerror();
        fprintf(stderr, "  [GPUVK] custom driver %s: cannot load"
                        " libxba_vkdriver.so (%s); system driver\n",
                vkd.id, e ? e : "?");
        vkd_done("open_failed");
        return NULL;
    }
    xopen = (open_fn)dlsym(wrapper, "xba_vkdriver_open");
    xerror = (error_fn)dlsym(wrapper, "xba_vkdriver_last_error");
    handle = xopen ? xopen(hooks, vkd.dir, lib) : NULL;
    if (!handle) {
        fprintf(stderr, "  [GPUVK] custom driver %s (%s%s, hooks in %s): %s;"
                        " system driver\n", vkd.id, vkd.dir, lib,
                hooks[0] ? hooks : "?",
                xerror && xerror()[0] ? xerror() : "cannot be opened");
        vkd_done("open_failed");
        return NULL;
    }
    {
        PFN_vkGetInstanceProcAddr gipa =
            (PFN_vkGetInstanceProcAddr)dlsym(handle, "vkGetInstanceProcAddr");
        if (!gipa) {
            fprintf(stderr, "  [GPUVK] custom driver %s: no"
                            " vkGetInstanceProcAddr; system driver\n", vkd.id);
            vkd_done("open_failed");
            return NULL;
        }
        fprintf(stderr, "  [GPUVK] custom driver %s opened (%s%s)\n",
                vkd.id, vkd.dir, lib);
        return gipa;
    }
}

static PFN_vkGetInstanceProcAddr system_driver_open(void)
{
    void *lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);

    if (!lib) {
        const char *e = dlerror();
        fprintf(stderr, "  [GPUVK] cannot load libvulkan.so (%s)\n",
                e ? e : "?");
        return NULL;
    }
    return (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
}

/* ---- back-end state ------------------------------------------------------ */

typedef struct {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h;
    VkImageLayout layout;
} VkImg;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceSize cap, off;
    int coherent;
} DynBuf;

#define VK_MAX_RT 32
#define VK_MAX_DEPTH 8
#define VK_MAX_TEX 2048       /* power of two, open addressing */
#define VK_MAX_PIPE 1024
#define VK_MAX_SAMPLER 64
#define VK_MAX_RETIRE 64

typedef struct VkDepth {
    uint32_t va, w, h, bytes, used, gen;
    VkImg img;
    VkFramebuffer fb;         /* depth-only framebuffer */
    uint32_t fb_gen;
} VkDepth;

typedef struct {
    uint32_t va, pitch, bpp, w, h, swz, cfmt, used;
    VkImg img;
    VkFramebuffer fb;
    uint32_t fb_depth_va, fb_depth_gen, fb_w, fb_h;
    int dirty;                /* GPU pixels newer than guest memory */
    int seed;                 /* guest bytes not uploaded yet */
    uint8_t *snap;            /* guest bytes as last agreed (CPU writes) */
    uint32_t snap_len, cpu_frame;
} VkRT;

typedef struct {
    uint32_t offset, color, width, height, pitch, palette;   /* key */
    uint32_t bytes;
    uint64_t hash;
    VkImg img;
    uint32_t checked, used;
    int failed;               /* decode failed: sampled as white */
} VkTex;

typedef struct {
    uint32_t wrap_u, wrap_v, linear;
    VkSampler sampler;
} VkSampEnt;

typedef struct {
    uint32_t blend_enable, blend_src, blend_dst, blend_eq;
    uint32_t depth_test, depth_write, depth_func;
    uint32_t stencil_enable, stencil_func;
    uint32_t stencil_fail, stencil_zfail, stencil_zpass;
    uint32_t cull_mode, front_face, color_mask, poly_offset, has_color;
} PipeKey;

enum { PIPE_READY, PIPE_PENDING, PIPE_FAILED };
typedef struct {
    PipeKey key;
    VkPipeline pipe;          /* valid when state == PIPE_READY */
    int state;                /* atomic: the worker publishes READY/FAILED */
} PipeEnt;

static struct {
    int installed;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    VkPhysicalDeviceMemoryProperties mem_props;
    uint32_t max_dim;
    VkFormat depth_format;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkFence fence;
    int recording;            /* cmd is being recorded */
    int rp_open;              /* a render pass is open in cmd */
    VkRT *rp_rt;              /* its colour target (NULL: depth-only) */
    VkDepth *rp_depth;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkPipelineLayout pipe_layout;
    VkShaderModule vert_mod, frag_mod;
    VkRenderPass rp_color_depth, rp_depth_only;
    DynBuf vbuf;              /* vertices, host-visible */
    DynBuf staging;           /* texture / seed uploads */
    DynBuf readback;          /* target read-back */
    uint8_t *host_px;         /* present pixels (RGBX8888) */
    size_t host_cap;
    struct { VkBuffer buf; VkDeviceMemory mem; } retire[VK_MAX_RETIRE];
    int nretire;
    VkRT rt[VK_MAX_RT];
    VkDepth depth[VK_MAX_DEPTH];
    VkTex tex[VK_MAX_TEX];
    int ntex;
    VkSampEnt samplers[VK_MAX_SAMPLER];
    int nsamplers;
    PipeEnt pipes[VK_MAX_PIPE];
    int npipes;
    VkPipelineCache pipe_cache;
    int pipe_cache_ready;     /* cache object created (lazy, first pipeline) */
    int pipe_cache_dirty;     /* new pipelines since the last save (atomic) */
    char pipe_cache_path[1024];
    uint32_t vendor_id, device_id;
    uint8_t cache_uuid[VK_UUID_SIZE];
    int async_shaders;        /* RECOMP_GPU_ASYNC_SHADERS != 0 */
    pthread_t pipe_worker;
    int pipe_worker_on, pipe_worker_quit;
    pthread_mutex_t pipe_mu;
    pthread_cond_t pipe_cv;   /* queue non-empty / pending drained */
    int pipe_queue[VK_MAX_PIPE];
    int pipe_qhead, pipe_qtail, pipe_qcount;
    int pipe_pending;         /* queued + compiling (atomic) */
    VkImg white;
    int white_ready;
    uint32_t frame;
    int bilinear;             /* RECOMP_TEX_BILINEAR */
    struct {
        uint32_t draws, tris, clears, tex_uploads, pipes_new, readbacks;
        uint32_t flushes, frames, tex_failed;
        uint32_t pipe_queued, pipe_skips;             /* draw thread */
        uint32_t present_ok, present_no_rt, present_seed, present_fail;
        uint32_t present_nonblack, present_black;
        uint32_t pipe_async_done, pipe_sync, pipe_failed;  /* atomic */
        uint32_t pipe_compile_ms, pipe_compile_max_ms;     /* atomic */
    } st;
} S;

static int flush_submit_wait(void);
static void end_render_pass(void);

/* ---- memory, images, buffers --------------------------------------------- */

static int find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags want,
                         uint32_t *out)
{
    uint32_t i;

    for (i = 0; i < S.mem_props.memoryTypeCount; i++)
        if ((type_bits & (1u << i))
            && (S.mem_props.memoryTypes[i].propertyFlags & want) == want) {
            *out = i;
            return 1;
        }
    return 0;
}

static VkDeviceMemory alloc_mem(VkMemoryRequirements *req,
                                VkMemoryPropertyFlags want, int *coherent)
{
    VkMemoryAllocateInfo ai;
    VkDeviceMemory mem;
    uint32_t type;

    if (!find_mem_type(req->memoryTypeBits, want, &type)) {
        /* Host-visible without coherence is usable (flush/invalidate);
         * device-local falling back to anything is the last resort. */
        if ((want & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            && find_mem_type(req->memoryTypeBits,
                             want & ~VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             &type)) {
            if (coherent)
                *coherent = 0;
        } else if (!find_mem_type(req->memoryTypeBits, 0, &type)) {
            return VK_NULL_HANDLE;
        }
    } else if (coherent) {
        *coherent = (want & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req->size;
    ai.memoryTypeIndex = type;
    if (A.AllocateMemory(S.device, &ai, NULL, &mem) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return mem;
}

static void img_destroy(VkImg *img)
{
    if (img->view)
        A.DestroyImageView(S.device, img->view, NULL);
    if (img->image)
        A.DestroyImage(S.device, img->image, NULL);
    if (img->mem)
        A.FreeMemory(S.device, img->mem, NULL);
    memset(img, 0, sizeof *img);
}

static int img_create(VkImg *img, uint32_t w, uint32_t h, VkFormat format,
                      VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    VkImageCreateInfo ci;
    VkImageViewCreateInfo vi;
    VkMemoryRequirements req;

    memset(img, 0, sizeof *img);
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (A.CreateImage(S.device, &ci, NULL, &img->image) != VK_SUCCESS)
        return 0;
    A.GetImageMemoryRequirements(S.device, img->image, &req);
    img->mem = alloc_mem(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (!img->mem
        || A.BindImageMemory(S.device, img->image, img->mem, 0) != VK_SUCCESS) {
        img_destroy(img);
        return 0;
    }
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (A.CreateImageView(S.device, &vi, NULL, &img->view) != VK_SUCCESS) {
        img_destroy(img);
        return 0;
    }
    img->w = w;
    img->h = h;
    img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 1;
}

static int dynbuf_create(DynBuf *db, VkDeviceSize cap, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo ci;
    VkMemoryRequirements req;

    memset(db, 0, sizeof *db);
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = cap;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (A.CreateBuffer(S.device, &ci, NULL, &db->buf) != VK_SUCCESS)
        return 0;
    A.GetBufferMemoryRequirements(S.device, db->buf, &req);
    db->mem = alloc_mem(&req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                  | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        &db->coherent);
    if (!db->mem
        || A.BindBufferMemory(S.device, db->buf, db->mem, 0) != VK_SUCCESS
        || A.MapMemory(S.device, db->mem, 0, cap, 0,
                       (void **)&db->map) != VK_SUCCESS) {
        if (db->buf)
            A.DestroyBuffer(S.device, db->buf, NULL);
        if (db->mem)
            A.FreeMemory(S.device, db->mem, NULL);
        memset(db, 0, sizeof *db);
        return 0;
    }
    db->cap = cap;
    return 1;
}

static void dynbuf_destroy(DynBuf *db)
{
    if (db->map)
        A.UnmapMemory(S.device, db->mem);
    if (db->buf)
        A.DestroyBuffer(S.device, db->buf, NULL);
    if (db->mem)
        A.FreeMemory(S.device, db->mem, NULL);
    memset(db, 0, sizeof *db);
}

/* Room for `size` bytes in a host-visible buffer the pending command
 * buffer may already reference: growing retires the old buffer until the
 * next submit has completed. Returns the offset, or (VkDeviceSize)-1. */
static VkDeviceSize dyn_alloc(DynBuf *db, VkBufferUsageFlags usage,
                              VkDeviceSize size, VkDeviceSize align,
                              uint8_t **ptr)
{
    VkDeviceSize off = (db->off + align - 1) & ~(align - 1);

    if (!db->buf || off + size > db->cap) {
        DynBuf fresh;
        VkDeviceSize cap = db->cap ? db->cap * 2 : (1u << 20);

        while (cap < size)
            cap *= 2;
        if (!dynbuf_create(&fresh, cap, usage))
            return (VkDeviceSize)-1;
        if (db->buf) {
            /* Unmap now; the memory itself is freed after the submit
             * that references it has completed (flush_submit_wait).
             * A full retire list leaks the buffer instead of flushing:
             * callers may hold descriptor sets a flush would reset.
             * The cap doubles each grow, so this is near-unreachable. */
            A.UnmapMemory(S.device, db->mem);
            if (S.nretire < VK_MAX_RETIRE) {
                S.retire[S.nretire].buf = db->buf;
                S.retire[S.nretire].mem = db->mem;
                S.nretire++;
            }
        }
        *db = fresh;
        off = 0;
    }
    db->off = off + size;
    *ptr = db->map + off;
    return off;
}

/* ---- command buffer ------------------------------------------------------ */

static int ensure_cmd(void)
{
    VkCommandBufferBeginInfo bi;

    if (S.recording)
        return 1;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (A.BeginCommandBuffer(S.cmd, &bi) != VK_SUCCESS)
        return 0;
    S.recording = 1;
    return 1;
}

static void end_render_pass(void)
{
    if (!S.rp_open)
        return;
    A.CmdEndRenderPass(S.cmd);
    S.rp_open = 0;
    S.rp_rt = NULL;
    S.rp_depth = NULL;
}

static void dyn_flush_range(DynBuf *db)
{
    VkMappedMemoryRange r;

    if (!db->buf || db->coherent || !db->off)
        return;
    memset(&r, 0, sizeof r);
    r.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    r.memory = db->mem;
    r.offset = 0;
    r.size = VK_WHOLE_SIZE;
    A.FlushMappedMemoryRanges(S.device, 1, &r);
}

/* Submit everything recorded so far and wait for it. The one
 * synchronisation point of phase 1: present, read-backs and cache
 * evictions all come through here, so no object a pending command
 * references is ever destroyed early. */
static int flush_submit_wait(void)
{
    VkSubmitInfo si;
    int i, ok = 1;

    end_render_pass();
    if (S.recording) {
        if (A.EndCommandBuffer(S.cmd) != VK_SUCCESS)
            ok = 0;
        S.recording = 0;
        dyn_flush_range(&S.vbuf);
        dyn_flush_range(&S.staging);
        memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &S.cmd;
        A.ResetFences(S.device, 1, &S.fence);
        if (ok && A.QueueSubmit(S.queue, 1, &si, S.fence) == VK_SUCCESS) {
            if (A.WaitForFences(S.device, 1, &S.fence, VK_TRUE,
                                UINT64_MAX) != VK_SUCCESS)
                ok = 0;
        } else {
            ok = 0;
        }
        A.ResetCommandBuffer(S.cmd, 0);
        S.st.flushes++;
    }
    /* The submit (if any) has completed: per-frame allocations and
     * descriptor sets are free again, retired buffers can go. */
    A.ResetDescriptorPool(S.device, S.desc_pool, 0);
    S.vbuf.off = 0;
    S.staging.off = 0;
    for (i = 0; i < S.nretire; i++) {
        A.DestroyBuffer(S.device, S.retire[i].buf, NULL);
        A.FreeMemory(S.device, S.retire[i].mem, NULL);
    }
    S.nretire = 0;
    return ok;
}

static void barrier(VkImg *img, VkImageAspectFlags aspect,
                    VkImageLayout to, VkPipelineStageFlags src_stage,
                    VkPipelineStageFlags dst_stage, VkAccessFlags src_access,
                    VkAccessFlags dst_access)
{
    VkImageMemoryBarrier b;

    if (!ensure_cmd())
        return;
    end_render_pass();
    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = img->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img->image;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    A.CmdPipelineBarrier(S.cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL,
                         1, &b);
    img->layout = to;
}

/* A conservative transition for seed / read-back / re-upload paths, where
 * the previous use may be anything the pending buffer recorded. */
static void barrier_any(VkImg *img, VkImageAspectFlags aspect,
                        VkImageLayout to)
{
    barrier(img, aspect, to, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

/* ---- guest surface conversion (as nv2a_gl.c) ------------------------------ */

static void argb_to_rgba(uint32_t c, uint8_t *o)
{
    o[0] = (uint8_t)(c >> 16);
    o[1] = (uint8_t)(c >> 8);
    o[2] = (uint8_t)c;
    o[3] = (uint8_t)(c >> 24);
}

static uint32_t rt_guest_len(const VkRT *r)
{
    if (r->swz)
        return r->w * r->h * r->bpp;
    return r->h ? r->pitch * (r->h - 1) + r->w * r->bpp : 0;
}

static size_t rt_px_off(const VkRT *r, uint32_t x, uint32_t y,
                        uint32_t mx, uint32_t my)
{
    return r->swz ? (size_t)(swizzle_deposit(x, mx) | swizzle_deposit(y, my))
                        * r->bpp
                  : (size_t)y * r->pitch + (size_t)x * r->bpp;
}

/* One guest pixel of target r (its own format) as RGBA bytes. */
static void rt_guest_rgba(const VkRT *r, const uint8_t *p, uint8_t *o)
{
    uint32_t t;

    if (r->bpp == 4) {
        memcpy(&t, p, 4);
        argb_to_rgba(t, o);
        return;
    }
    t = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    if (r->cfmt == 0x1 || r->cfmt == 0x2) {   /* X1R5G5B5 */
        o[0] = (uint8_t)((((t >> 10) & 0x1F) * 255u + 15u) / 31u);
        o[1] = (uint8_t)((((t >> 5) & 0x1F) * 255u + 15u) / 31u);
        o[2] = (uint8_t)(((t & 0x1F) * 255u + 15u) / 31u);
    } else {                                  /* R5G6B5 */
        o[0] = (uint8_t)(((t >> 11) & 0x1F) << 3);
        o[1] = (uint8_t)(((t >> 5) & 0x3F) << 2);
        o[2] = (uint8_t)((t & 0x1F) << 3);
    }
    o[3] = 0xFF;
}

/* RGBA bytes (r->w x r->h) -> guest memory, in the surface's own format
 * and layout (8888, 565 or 1555, swizzled when the surface is). */
static void rt_store_guest(const VkRT *r, const uint8_t *rgba)
{
    uint8_t *mem = guest(r->va);
    uint32_t x, y, mx = 0, my = 0;
    int x555 = r->cfmt == 0x1 || r->cfmt == 0x2;
    uint32_t x_bit = r->cfmt == 0x2 ? 0x8000u : 0;

    if (r->swz)
        xbox_swizzle_masks(r->w, r->h, &mx, &my);
    for (y = 0; y < r->h; y++) {
        const uint8_t *row = rgba + (size_t)y * r->w * 4;
        for (x = 0; x < r->w; x++, row += 4) {
            uint8_t *p = mem + rt_px_off(r, x, y, mx, my);
            if (r->bpp == 4) {
                uint32_t c = ((uint32_t)row[3] << 24)
                           | ((uint32_t)row[0] << 16)
                           | ((uint32_t)row[1] << 8) | row[2];
                memcpy(p, &c, 4);
            } else if (x555) {
                uint16_t v = (uint16_t)(x_bit | ((row[0] >> 3) << 10)
                                        | ((row[1] >> 3) << 5) | (row[2] >> 3));
                memcpy(p, &v, 2);
            } else {
                uint16_t v = (uint16_t)(((row[0] >> 3) << 11)
                                        | ((row[1] >> 2) << 5) | (row[2] >> 3));
                memcpy(p, &v, 2);
            }
        }
    }
}

static void snap_take(VkRT *r)
{
    uint32_t len = rt_guest_len(r);

    if (!len) {
        free(r->snap);
        r->snap = NULL;
        r->snap_len = 0;
        return;
    }
    if (len != r->snap_len || !r->snap) {
        uint8_t *p = (uint8_t *)realloc(r->snap, len);
        if (!p) {
            free(r->snap);
            r->snap = NULL;
            r->snap_len = 0;
            return;
        }
        r->snap = p;
        r->snap_len = len;
    }
    memcpy(r->snap, guest(r->va), len);
}

/* The back end itself wrote guest bytes [va, va+len): not a CPU write,
 * for any target whose memory they overlap. */
static void snap_refresh(uint32_t va, uint32_t len)
{
    int i;

    for (i = 0; i < VK_MAX_RT; i++) {
        VkRT *r = &S.rt[i];
        uint32_t lo, hi;
        if (!r->snap)
            continue;
        lo = va > r->va ? va : r->va;
        hi = va + len < r->va + r->snap_len ? va + len : r->va + r->snap_len;
        if (lo < hi)
            memcpy(r->snap + (lo - r->va), guest(lo), hi - lo);
    }
}

/* ---- image upload / read-back -------------------------------------------- */

/* RGBA bytes -> image (w x h of it; a grown target's image can be
 * bigger than the surface), ending in `final` layout. Recorded into
 * the pending command buffer; a later draw in the same buffer samples /
 * draws into it after the barriers recorded here. */
static int upload_rgba(VkImg *img, uint32_t w, uint32_t h,
                       const uint8_t *rgba, VkImageAspectFlags aspect,
                       VkImageLayout final)
{
    VkDeviceSize size = (VkDeviceSize)w * h * 4, off;
    VkBufferImageCopy copy;
    uint8_t *ptr;

    if (!ensure_cmd())
        return 0;
    off = dyn_alloc(&S.staging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, size, 16,
                    &ptr);
    if (off == (VkDeviceSize)-1)
        return 0;
    memcpy(ptr, rgba, (size_t)size);
    barrier_any(img, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&copy, 0, sizeof copy);
    copy.bufferOffset = off;
    copy.imageSubresource.aspectMask = aspect;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent.width = w;
    copy.imageExtent.height = h;
    copy.imageExtent.depth = 1;
    A.CmdCopyBufferToImage(S.cmd, S.staging.buf, img->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(img, aspect, final, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    return 1;
}

/* Target pixels -> S.host_px (RGBA, r->w x r->h), submitting and waiting.
 * NULL on failure. The image ends back in colour-attachment layout. */
static uint8_t *readback_pixels(VkRT *r)
{
    VkDeviceSize size = (VkDeviceSize)r->w * r->h * 4;
    VkBufferImageCopy copy;

    if (size > S.host_cap) {
        uint8_t *p = (uint8_t *)realloc(S.host_px, (size_t)size);
        if (!p)
            return NULL;
        S.host_px = p;
        S.host_cap = (size_t)size;
    }
    if (!S.readback.buf || S.readback.cap < size) {
        /* Nothing pending references the read-back buffer: every use
         * submits and waits before returning. */
        dynbuf_destroy(&S.readback);
        if (!dynbuf_create(&S.readback, size > (1u << 20) ? size : (1u << 20),
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT))
            return NULL;
    }
    if (!ensure_cmd())
        return NULL;
    barrier_any(&r->img, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&copy, 0, sizeof copy);
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent.width = r->w;
    copy.imageExtent.height = r->h;
    copy.imageExtent.depth = 1;
    A.CmdCopyImageToBuffer(S.cmd, r->img.image,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           S.readback.buf, 1, &copy);
    barrier(&r->img, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!flush_submit_wait())
        return NULL;
    if (!S.readback.coherent) {
        VkMappedMemoryRange range;
        memset(&range, 0, sizeof range);
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = S.readback.mem;
        range.size = VK_WHOLE_SIZE;
        A.InvalidateMappedMemoryRanges(S.device, 1, &range);
    }
    memcpy(S.host_px, S.readback.map, (size_t)size);
    S.st.readbacks++;
    return S.host_px;
}

/* GPU pixels -> guest memory, when they are newer than it. */
static void rt_writeback(VkRT *r)
{
    uint8_t *px;

    if (!r->dirty || !r->img.image)
        return;
    px = readback_pixels(r);
    if (!px)
        return;
    rt_store_guest(r, px);
    snap_refresh(r->va, rt_guest_len(r));
    r->dirty = 0;
}

/* Guest bytes -> the target (first use, or a CPU-written picture). */
static void rt_seed(VkRT *r)
{
    uint8_t *buf;
    uint32_t x, y, mx = 0, my = 0;
    const uint8_t *mem;

    if (!r || !r->seed)
        return;
    r->seed = 0;
    buf = (uint8_t *)malloc((size_t)r->w * r->h * 4);
    if (!buf)
        return;
    mem = guest(r->va);
    if (r->swz)
        xbox_swizzle_masks(r->w, r->h, &mx, &my);
    for (y = 0; y < r->h; y++)
        for (x = 0; x < r->w; x++)
            rt_guest_rgba(r, mem + rt_px_off(r, x, y, mx, my),
                          buf + ((size_t)y * r->w + x) * 4);
    upload_rgba(&r->img, r->w, r->h, buf, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    free(buf);
    snap_take(r);
}

/* Guest CPU writes into a target (a movie into the back buffer, a loading
 * bar): merged before the target is drawn into or presented, as in
 * nv2a_gl.c -- a snapshot compare, changed pixels win over GPU pixels. */
static void rt_cpu_check(VkRT *r, int force)
{
    uint32_t len, x, y, mx = 0, my = 0;
    const uint8_t *mem;
    uint8_t *px;

    if (!r || !r->img.image || r->seed)
        return;
    if (!force && r->cpu_frame == S.frame + 1)
        return;
    r->cpu_frame = S.frame + 1;
    len = rt_guest_len(r);
    if (!len)
        return;
    if (!r->snap || r->snap_len != len) {
        snap_take(r);
        return;
    }
    mem = guest(r->va);
    if (memcmp(mem, r->snap, len) == 0)
        return;
    if (!r->dirty) {
        r->seed = 1;
        rt_seed(r);
        return;
    }
    px = readback_pixels(r);          /* GPU pixels, submits and waits */
    if (!px)
        return;
    if (r->swz)
        xbox_swizzle_masks(r->w, r->h, &mx, &my);
    for (y = 0; y < r->h; y++)
        for (x = 0; x < r->w; x++) {
            size_t off = rt_px_off(r, x, y, mx, my);
            if (memcmp(mem + off, r->snap + off, r->bpp) != 0)
                rt_guest_rgba(r, mem + off, px + ((size_t)y * r->w + x) * 4);
        }
    upload_rgba(&r->img, r->w, r->h, px, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    rt_store_guest(r, px);
    snap_refresh(r->va, len);
    r->dirty = 0;
}

/* Before a batch samples guest memory the GPU drew into, put the GPU's
 * pixels there (render to texture through guest memory). */
static void readback_overlapping(uint32_t va, uint32_t bytes)
{
    int i;

    for (i = 0; i < VK_MAX_RT; i++) {
        VkRT *r = &S.rt[i];
        uint32_t span;
        if (!r->img.image || !r->dirty)
            continue;
        span = r->swz ? r->w * r->h * r->bpp : r->pitch * r->h;
        if (va < r->va + span && r->va < va + bytes)
            rt_writeback(r);
    }
}

/* ---- render targets and depth -------------------------------------------- */

static void rt_destroy(VkRT *r)
{
    if (r->fb)
        A.DestroyFramebuffer(S.device, r->fb, NULL);
    img_destroy(&r->img);
    free(r->snap);
    memset(r, 0, sizeof *r);
}

static VkRT *rt_find_va(uint32_t va)
{
    int i;

    for (i = 0; i < VK_MAX_RT; i++)
        if (S.rt[i].img.image && S.rt[i].va == va)
            return &S.rt[i];
    return NULL;
}

static VkRT *rt_get(const Nv2aSurface *s)
{
    uint32_t bpp = s->bytes_per_pixel, w, h, swz = 0, i;
    VkRT *r, *free_slot = NULL, *lru = NULL;

    if (bpp != 2 && bpp != 4)
        return NULL;
    if (((s->format >> 8) & 0xF) == 2) {
        uint32_t lw = (s->format >> 16) & 0xF, lh = (s->format >> 24) & 0xF;
        w = 1u << lw;
        h = 1u << lh;
        swz = 1u | lw << 8 | lh << 16;
    } else {
        if (!s->pitch)
            return NULL;
        w = s->pitch / bpp;
        h = s->clip_y + s->height;
        if (w < s->clip_x + s->width)
            w = s->clip_x + s->width;
    }
    if (!w || !h || w > 4096 || h > 4096 || w > S.max_dim || h > S.max_dim)
        return NULL;
    for (i = 0; i < VK_MAX_RT; i++) {
        r = &S.rt[i];
        if (!r->img.image) {
            if (!free_slot)
                free_slot = r;
            continue;
        }
        if (r->va == s->color_va) {
            if (r->bpp != bpp) {
                /* Same memory, another pixel size: hand the old one
                 * back through guest memory first. */
                rt_writeback(r);
                flush_submit_wait();
                rt_destroy(r);
                if (!free_slot)
                    free_slot = r;
                continue;
            }
            if (w > r->img.w || h > r->img.h) {
                /* Grow through guest memory (phase 1; a GPU copy is a
                 * phase-2 nicety). */
                uint32_t nw = w > r->img.w ? w : r->img.w;
                uint32_t nh = h > r->img.h ? h : r->img.h;
                rt_writeback(r);
                flush_submit_wait();
                if (r->fb)
                    A.DestroyFramebuffer(S.device, r->fb, NULL);
                r->fb = VK_NULL_HANDLE;
                img_destroy(&r->img);
                if (!img_create(&r->img, nw, nh, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                    | VK_IMAGE_USAGE_SAMPLED_BIT
                                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT)) {
                    rt_destroy(r);
                    return NULL;
                }
                barrier_any(&r->img, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                r->seed = 1;
                r->dirty = 0;
                free(r->snap);
                r->snap = NULL;
                r->snap_len = 0;
            }
            /* Layout or size may have changed; the image holds pixels by
             * (x, y) either way, only guest conversion follows the new
             * layout (nv2a_gl.c keeps the target the same way). */
            r->pitch = s->pitch;
            r->swz = swz;
            r->w = w < r->img.w ? w : r->img.w;
            r->h = h < r->img.h ? h : r->img.h;
            r->cfmt = s->format & 0xF;
            r->used = S.frame;
            return r;
        }
        if (!lru || r->used < lru->used)
            lru = r;
    }
    if (!free_slot) {
        rt_writeback(lru);
        flush_submit_wait();
        rt_destroy(lru);
        free_slot = lru;
    }
    r = free_slot;
    memset(r, 0, sizeof *r);
    r->va = s->color_va;
    r->pitch = s->pitch;
    r->bpp = bpp;
    r->w = w;
    r->h = h;
    r->swz = swz;
    r->cfmt = s->format & 0xF;
    r->used = S.frame;
    if (!img_create(&r->img, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                        | VK_IMAGE_USAGE_SAMPLED_BIT
                        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                        | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT)) {
        memset(r, 0, sizeof *r);
        return NULL;
    }
    barrier_any(&r->img, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    r->seed = 1;      /* seeded from guest bytes at first draw/clear */
    return r;
}

static uint32_t zeta_bpp(const Nv2aSurface *s)
{
    return ((s->format >> 4) & 0xF) == 1 ? 2u : 4u;
}

static void depth_destroy(VkDepth *d)
{
    if (d->fb)
        A.DestroyFramebuffer(S.device, d->fb, NULL);
    img_destroy(&d->img);
    memset(d, 0, sizeof *d);
}

/* Framebuffers referencing depth `va` (destroyed after a flush, before
 * the depth image they attach goes). */
static void drop_rt_fbs_for_depth(uint32_t va)
{
    int i;

    for (i = 0; i < VK_MAX_RT; i++)
        if (S.rt[i].fb && S.rt[i].fb_depth_va == va) {
            A.DestroyFramebuffer(S.device, S.rt[i].fb, NULL);
            S.rt[i].fb = VK_NULL_HANDLE;
        }
}

static VkDepth *depth_get(uint32_t va, uint32_t w, uint32_t h, uint32_t zbpp)
{
    int i, slot = -1;
    VkDepth *d;

    if (w > 4096 || h > 4096 || w > S.max_dim || h > S.max_dim)
        return NULL;
    for (i = 0; i < VK_MAX_DEPTH; i++) {
        d = &S.depth[i];
        if (d->img.image && d->va == va) {
            if (d->w >= w && d->h >= h) {
                d->used = S.frame;
                return d;
            }
            flush_submit_wait();      /* pending work may reference it */
            drop_rt_fbs_for_depth(va);
            slot = i;
            break;
        }
        if (!d->img.image && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        uint32_t oldest = UINT32_MAX;
        slot = 0;
        for (i = 0; i < VK_MAX_DEPTH; i++)
            if (S.depth[i].used < oldest) {
                oldest = S.depth[i].used;
                slot = i;
            }
        flush_submit_wait();
        if (S.depth[slot].img.image)
            drop_rt_fbs_for_depth(S.depth[slot].va);
    }
    d = &S.depth[slot];
    {
        uint32_t gen = d->gen + 1;
        depth_destroy(d);
        d->gen = gen;
    }
    d->va = va;
    d->used = S.frame;
    d->w = w < 640 ? 640 : w;
    d->h = h < 480 ? 480 : h;
    d->bytes = d->w * d->h * zbpp;
    if (!img_create(&d->img, d->w, d->h, S.depth_format,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                        | VK_IMAGE_USAGE_SAMPLED_BIT
                        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        memset(d, 0, sizeof *d);
        return NULL;
    }
    barrier_any(&d->img,
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    return d;
}

/* What a draw or clear goes into, as nv2a_gl.c's bind_target: a colour
 * target with its depth, or depth alone for a surface without colour
 * (and for a fully colour-masked batch with no target yet). tw/th: the
 * size surface pixels map against. */
static int bind_target(const Nv2aSurface *s, uint32_t zeta_va,
                       VkRT **rt_out, VkDepth **depth_out,
                       uint32_t *tw, uint32_t *th)
{
    VkRT *r;
    VkDepth *d;

    *rt_out = NULL;
    *depth_out = NULL;
    if (!s->color_valid || (s->color_masked && !rt_find_va(s->color_va))) {
        uint32_t w = s->clip_x + s->width, h = s->clip_y + s->height;
        if (!zeta_va || !w || !h)
            return 0;
        d = depth_get(zeta_va, w, h, zeta_bpp(s));
        if (!d)
            return 0;
        *depth_out = d;
        *tw = d->w;
        *th = d->h;
        return 1;
    }
    r = rt_get(s);
    if (!r)
        return 0;
    rt_cpu_check(r, 0);
    d = depth_get(zeta_va, r->img.w, r->img.h, zeta_bpp(s));
    if (!d)
        return 0;
    r->used = S.frame;
    *rt_out = r;
    *depth_out = d;
    *tw = r->img.w;
    *th = r->img.h;
    return 1;
}

static int ensure_render_pass(VkRT *rt, VkDepth *depth)
{
    VkFramebufferCreateInfo fci;
    VkImageView views[2];
    VkRenderPassBeginInfo bi;
    VkClearValue clears[2];
    VkFramebuffer fb;
    uint32_t fb_w, fb_h;

    if (S.rp_open && S.rp_rt == rt && S.rp_depth == depth)
        return 1;
    end_render_pass();
    if (!ensure_cmd())
        return 0;
    fb_w = rt ? rt->img.w : depth->w;
    fb_h = rt ? rt->img.h : depth->h;
    if (rt) {
        if (rt->fb && (rt->fb_depth_va != depth->va
                       || rt->fb_depth_gen != depth->gen
                       || rt->fb_w != fb_w || rt->fb_h != fb_h)) {
            flush_submit_wait();      /* pending work may reference it */
            A.DestroyFramebuffer(S.device, rt->fb, NULL);
            rt->fb = VK_NULL_HANDLE;
        }
        fb = rt->fb;
    } else {
        if (depth->fb && depth->fb_gen != depth->gen) {
            flush_submit_wait();
            A.DestroyFramebuffer(S.device, depth->fb, NULL);
            depth->fb = VK_NULL_HANDLE;
        }
        fb = depth->fb;
    }
    if (!fb) {
        memset(&fci, 0, sizeof fci);
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = rt ? S.rp_color_depth : S.rp_depth_only;
        views[0] = rt ? rt->img.view : depth->img.view;
        views[1] = depth->img.view;
        fci.attachmentCount = rt ? 2 : 1;
        fci.pAttachments = views;
        fci.width = fb_w;
        fci.height = fb_h;
        fci.layers = 1;
        if (A.CreateFramebuffer(S.device, &fci, NULL, &fb) != VK_SUCCESS)
            return 0;
        if (rt) {
            rt->fb = fb;
            rt->fb_depth_va = depth->va;
            rt->fb_depth_gen = depth->gen;
            rt->fb_w = fb_w;
            rt->fb_h = fb_h;
        } else {
            depth->fb = fb;
            depth->fb_gen = depth->gen;
        }
    }
    memset(clears, 0, sizeof clears);
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = rt ? S.rp_color_depth : S.rp_depth_only;
    bi.framebuffer = fb;
    bi.renderArea.extent.width = fb_w;
    bi.renderArea.extent.height = fb_h;
    bi.clearValueCount = rt ? 2 : 1;
    bi.pClearValues = clears;
    A.CmdBeginRenderPass(S.cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    S.rp_open = 1;
    S.rp_rt = rt;
    S.rp_depth = depth;
    return 1;
}

/* ---- textures ------------------------------------------------------------- */

static uint32_t tex_slot_key(uint32_t offset, uint32_t color, uint32_t width,
                             uint32_t height, uint32_t pitch,
                             uint32_t palette)
{
    uint32_t h = (offset >> 7) ^ (offset >> 19) ^ color * 0x9E37u
               ^ width * 31u ^ height * 131u ^ pitch ^ palette * 17u;
    return h & (VK_MAX_TEX - 1);
}

static void tex_drop_entry(VkTex *e)
{
    img_destroy(&e->img);
    memset(e, 0, sizeof *e);
}

/* The table is filling: drop entries not sampled this frame (the caller
 * has flushed, so no pending command references their images). */
static void tex_evict(void)
{
    static VkTex keep[VK_MAX_TEX];
    int i, n = 0;

    for (i = 0; i < VK_MAX_TEX; i++) {
        VkTex *e = &S.tex[i];
        if (!e->bytes)
            continue;
        if (e->used == S.frame)
            keep[n++] = *e;
        else
            tex_drop_entry(e);
    }
    memset(S.tex, 0, sizeof S.tex);
    S.ntex = 0;
    for (i = 0; i < n; i++) {
        uint32_t slot = tex_slot_key(keep[i].offset, keep[i].color,
                                     keep[i].width, keep[i].height,
                                     keep[i].pitch, keep[i].palette);
        while (S.tex[slot].bytes)
            slot = (slot + 1) & (VK_MAX_TEX - 1);
        S.tex[slot] = keep[i];
        S.ntex++;
    }
}

static int tex_upload(VkTex *e, const Nv2aTexture *t)
{
    uint32_t n = t->width * t->height, decode_n = n, i;
    uint32_t *argb;
    uint8_t *rgba;

    /* Cube and volume textures: phase 1 samples the first face / slice
     * (the decoder returns them all; the rest is phase 2). */
    if (t->cube)
        decode_n = n * 6;
    else if (t->depth > 1)
        decode_n = n * t->depth;
    if (decode_n > 64u * 1024 * 1024)
        return 0;
    argb = (uint32_t *)malloc((size_t)decode_n * 4);
    rgba = (uint8_t *)malloc((size_t)n * 4);
    if (!argb || !rgba) {
        free(argb);
        free(rgba);
        return 0;
    }
    if (!nv2a_backend_decode_texture(t, argb)) {
        free(argb);
        free(rgba);
        return 0;
    }
    for (i = 0; i < n; i++)
        argb_to_rgba(argb[i], rgba + (size_t)i * 4);
    free(argb);
    if (!e->img.image
        && !img_create(&e->img, t->width, t->height,
                       VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_SAMPLED_BIT
                           | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT)) {
        free(rgba);
        return 0;
    }
    i = upload_rgba(&e->img, t->width, t->height, rgba,
                    VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    free(rgba);
    if (i)
        S.st.tex_uploads++;
    return i;
}

/* The stage-0 texture, uploaded and current, or NULL for white. */
static VkTex *tex_get(const Nv2aTexture *t)
{
    uint32_t bytes, slot;
    uint64_t hash;
    VkTex *e;

    if (!t->width || !t->height || t->width > 4096 || t->height > 4096
        || t->width > S.max_dim || t->height > S.max_dim)
        return NULL;
    bytes = nv2a_backend_texture_bytes(t);
    if (!bytes)
        return NULL;
    /* A texture over a target the GPU drew into reads the GPU's pixels
     * through guest memory first. */
    readback_overlapping(t->offset, bytes);
    slot = tex_slot_key(t->offset, t->color, t->width, t->height, t->pitch,
                        t->palette);
    while (S.tex[slot].bytes) {
        e = &S.tex[slot];
        if (e->offset == t->offset && e->color == t->color
            && e->width == t->width && e->height == t->height
            && e->pitch == t->pitch && e->palette == t->palette)
            break;
        slot = (slot + 1) & (VK_MAX_TEX - 1);
    }
    e = &S.tex[slot];
    if (e->bytes && e->checked == S.frame + 1) {
        e->used = S.frame;
        return e->failed ? NULL : e;
    }
    hash = hash_bytes(guest(t->offset), bytes);
    if (t->color == 0x0B && t->palette)
        hash ^= hash_bytes(guest(t->palette), 1024) * 31u;
    if (e->bytes && e->hash == hash && !e->failed) {
        e->checked = S.frame + 1;
        e->used = S.frame;
        return e;
    }
    if (!e->bytes) {
        if (S.ntex >= VK_MAX_TEX * 3 / 4) {
            flush_submit_wait();
            tex_evict();
            return tex_get(t);        /* slots moved; look again */
        }
        e->offset = t->offset;
        e->color = t->color;
        e->width = t->width;
        e->height = t->height;
        e->pitch = t->pitch;
        e->palette = t->palette;
        S.ntex++;
    }
    e->bytes = bytes;
    e->hash = hash;
    e->checked = S.frame + 1;
    e->used = S.frame;
    e->failed = !tex_upload(e, t);
    if (e->failed)
        S.st.tex_failed++;
    return e->failed ? NULL : e;
}

static VkSampler sampler_get(uint32_t addr_u, uint32_t addr_v, int linear)
{
    static const VkSamplerAddressMode wrap[] = {
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,      /* 0 */
        VK_SAMPLER_ADDRESS_MODE_REPEAT,             /* 1 wrap */
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,    /* 2 mirror */
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,      /* 3 clamp */
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,      /* 4 border: phase 2 */
    };
    uint32_t wu = addr_u < 5 ? addr_u : 3, wv = addr_v < 5 ? addr_v : 3;
    VkSamplerCreateInfo ci;
    int i;

    for (i = 0; i < S.nsamplers; i++)
        if (S.samplers[i].wrap_u == wu && S.samplers[i].wrap_v == wv
            && S.samplers[i].linear == (uint32_t)linear)
            return S.samplers[i].sampler;
    if (S.nsamplers >= VK_MAX_SAMPLER)
        return S.samplers[0].sampler;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = ci.magFilter;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;   /* level 0, phase 1 */
    ci.addressModeU = wrap[wu];
    ci.addressModeV = wrap[wv];
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.maxLod = 0.0f;
    if (A.CreateSampler(S.device, &ci, NULL,
                        &S.samplers[S.nsamplers].sampler) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    S.samplers[S.nsamplers].wrap_u = wu;
    S.samplers[S.nsamplers].wrap_v = wv;
    S.samplers[S.nsamplers].linear = (uint32_t)linear;
    return S.samplers[S.nsamplers++].sampler;
}

static VkImg *white_img(void)
{
    static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };

    if (!S.white.image
        && !img_create(&S.white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_SAMPLED_BIT
                           | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return NULL;
    if (!S.white_ready) {
        if (!upload_rgba(&S.white, 1, 1, white, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
            return NULL;
        S.white_ready = 1;
    }
    return &S.white;
}

/* ---- pipelines ------------------------------------------------------------ */

/* NV2A render state arrives in GL enum values (nv2a_backend.h). */
static VkBlendFactor blend_factor_vk(uint32_t f, int src, int alpha)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: /* SRC_ALPHA_SATURATE: source colour only */
        return src && !alpha ? VK_BLEND_FACTOR_SRC_ALPHA_SATURATE
                             : VK_BLEND_FACTOR_ONE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return f ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
    }
}

static VkBlendOp blend_op_vk(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_vk(uint32_t f)
{
    return f >= 0x200 && f <= 0x207 ? (VkCompareOp)(f - 0x200)
                                    : VK_COMPARE_OP_ALWAYS;
}

static VkStencilOp stencil_op_vk(uint32_t op)
{
    switch (op) {
    case 0:      return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

static void pipe_key(const Nv2aRenderState *rs, uint32_t bpp, int has_color,
                     PipeKey *k)
{
    uint32_t cm = rs->color_mask;

    memset(k, 0, sizeof *k);
    k->has_color = (uint32_t)has_color;
    k->blend_enable = rs->blend_enable
                   && !(rs->blend_src == 1 && rs->blend_dst == 0);
    if (k->blend_enable) {
        k->blend_src = rs->blend_src;
        k->blend_dst = rs->blend_dst;
        k->blend_eq = rs->blend_eq;
    }
    if (rs->depth_test_enable || rs->depth_write) {
        k->depth_test = 1;
        /* Depth writes need the test on in Vulkan too: ALWAYS stands in
         * for "off", as in nv2a_gl.c. */
        k->depth_func = rs->depth_test_enable ? rs->depth_func : 0x207;
        k->depth_write = rs->depth_write != 0;
    }
    k->stencil_enable = rs->stencil_enable != 0;
    if (k->stencil_enable) {
        k->stencil_func = rs->stencil_func;
        k->stencil_fail = rs->stencil_fail;
        k->stencil_zfail = rs->stencil_zfail;
        k->stencil_zpass = rs->stencil_zpass;
    }
    if (rs->cull_enable
        && (rs->cull_face == 0x404 || rs->cull_face == 0x405
            || rs->cull_face == 0x408)) {
        k->cull_mode = rs->cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
                     : rs->cull_face == 0x405 ? VK_CULL_MODE_BACK_BIT
                                              : VK_CULL_MODE_FRONT_AND_BACK;
        /* The title's front face is in surface coordinates (y down);
         * Vulkan's signed area in framebuffer coordinates flips it, as
         * GL's window coordinates do (nv2a_gl.c glFrontFace(ff) with ff
         * inverted). Without the flip every culled triangle is dropped
         * and the picture is the clear colour: black (v17 device test). */
        k->front_face = rs->front_face == 0x901
                            ? VK_FRONT_FACE_CLOCKWISE
                            : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }
    k->color_mask = ((cm & 0x00010000u) ? VK_COLOR_COMPONENT_R_BIT : 0)
                  | ((cm & 0x00000100u) ? VK_COLOR_COMPONENT_G_BIT : 0)
                  | ((cm & 0x00000001u) ? VK_COLOR_COMPONENT_B_BIT : 0)
                  | (bpp == 4 && (cm & 0x01000000u)
                         ? VK_COLOR_COMPONENT_A_BIT : 0);
    k->poly_offset = rs->poly_offset_fill != 0;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* Create the pipeline for key k (either thread; the fixed objects it
 * reads are immutable after install). NULL on failure. */
static VkPipeline pipeline_create(const PipeKey *k)
{
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputBindingDescription binding;
    VkVertexInputAttributeDescription attrs[3];
    VkPipelineVertexInputStateCreateInfo vin;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rast;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState blend_att;
    VkPipelineColorBlendStateCreateInfo blend;
    VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
    };
    VkPipelineDynamicStateCreateInfo dyn_ci;
    VkGraphicsPipelineCreateInfo ci;
    VkPipeline pipe;
    uint32_t t0 = now_ms(), elapsed;

    memset(stages, 0, sizeof stages);
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = S.vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = S.frag_mod;
    stages[1].pName = "main";
    memset(&binding, 0, sizeof binding);
    binding.binding = 0;
    binding.stride = 28;              /* vec4 pos, diffuse, vec2 uv */
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    memset(attrs, 0, sizeof attrs);
    attrs[0].location = 0;
    attrs[0].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrs[0].offset = 0;
    attrs[1].location = 1;
    attrs[1].format = VK_FORMAT_B8G8R8A8_UNORM;  /* guest 0xAARRGGBB */
    attrs[1].offset = 16;
    attrs[2].location = 2;
    attrs[2].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[2].offset = 20;
    memset(&vin, 0, sizeof vin);
    vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vin.vertexBindingDescriptionCount = 1;
    vin.pVertexBindingDescriptions = &binding;
    vin.vertexAttributeDescriptionCount = 3;
    vin.pVertexAttributeDescriptions = attrs;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rast, 0, sizeof rast);
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = (VkCullModeFlags)k->cull_mode;
    rast.frontFace = (VkFrontFace)k->front_face;
    rast.depthBiasEnable = k->poly_offset ? VK_TRUE : VK_FALSE;
    rast.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = k->depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = k->depth_write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = compare_vk(k->depth_func);
    ds.stencilTestEnable = k->stencil_enable ? VK_TRUE : VK_FALSE;
    ds.front.failOp = stencil_op_vk(k->stencil_fail);
    ds.front.passOp = stencil_op_vk(k->stencil_zpass);
    ds.front.depthFailOp = stencil_op_vk(k->stencil_zfail);
    ds.front.compareOp = compare_vk(k->stencil_func);
    ds.back = ds.front;
    memset(&blend_att, 0, sizeof blend_att);
    blend_att.blendEnable = k->blend_enable ? VK_TRUE : VK_FALSE;
    blend_att.srcColorBlendFactor = blend_factor_vk(k->blend_src, 1, 0);
    blend_att.dstColorBlendFactor = blend_factor_vk(k->blend_dst, 0, 0);
    blend_att.colorBlendOp = blend_op_vk(k->blend_eq);
    blend_att.srcAlphaBlendFactor = blend_factor_vk(k->blend_src, 1, 1);
    blend_att.dstAlphaBlendFactor = blend_factor_vk(k->blend_dst, 0, 1);
    blend_att.alphaBlendOp = blend_op_vk(k->blend_eq);
    blend_att.colorWriteMask = (VkColorComponentFlags)k->color_mask;
    memset(&blend, 0, sizeof blend);
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = k->has_color ? 1 : 0;
    blend.pAttachments = k->has_color ? &blend_att : NULL;
    memset(&dyn_ci, 0, sizeof dyn_ci);
    dyn_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn_ci.dynamicStateCount = sizeof dyn / sizeof dyn[0];
    dyn_ci.pDynamicStates = dyn;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vin;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rast;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &blend;
    ci.pDynamicState = &dyn_ci;
    ci.layout = S.pipe_layout;
    ci.renderPass = k->has_color ? S.rp_color_depth : S.rp_depth_only;
    ci.subpass = 0;
    if (A.CreateGraphicsPipelines(S.device, S.pipe_cache, 1, &ci, NULL,
                                  &pipe) != VK_SUCCESS) {
        __atomic_fetch_add(&S.st.pipe_failed, 1, __ATOMIC_RELAXED);
        return VK_NULL_HANDLE;
    }
    elapsed = now_ms() - t0;
    __atomic_fetch_add(&S.st.pipe_compile_ms, elapsed, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t cur = __atomic_load_n(&S.st.pipe_compile_max_ms,
                                       __ATOMIC_RELAXED);
        if (elapsed <= cur || __atomic_compare_exchange_n(
                &S.st.pipe_compile_max_ms, &cur, elapsed, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    __atomic_store_n(&S.pipe_cache_dirty, 1, __ATOMIC_RELAXED);
    host_shader_progress_live();    /* the badge: "COMPILING... (n)" */
    return pipe;
}


/* ---- pipeline cache on disk + async compilation ------------------------- */

extern const char *xbox_path_save_dir_utf8(void);

static uint32_t vk_title_id(void)
{
    uint32_t cert = 0, id = 0;
    memcpy(&cert, guest(0x00010118u), 4);
    if (cert < 0x00010000u || cert >= 0x04000000u)
        return 0;
    memcpy(&id, guest(cert + 8), 4);
    return id;
}

static void mkdir_p(char *path)
{
    char *c;
    for (c = path + 1; *c; c++)
        if (*c == '/') {
            *c = 0;
            mkdir(path, 0777);
            *c = '/';
        }
    mkdir(path, 0777);
}

/* The VkPipelineCache, created on the first pipeline (the title id and
 * save dir are known by then): seeded from vk-pipelines.bin when its
 * header matches this device/driver, empty otherwise. Draw thread only. */
static void pipe_cache_init(void)
{
    VkPipelineCacheCreateInfo ci;
    const char *save;
    void *data = NULL;
    size_t size = 0;
    FILE *f;

    if (S.pipe_cache_ready)
        return;
    S.pipe_cache_ready = 1;
    save = xbox_path_save_dir_utf8();
    if (save && save[0]) {
        char dir[1024];
        snprintf(dir, sizeof dir, "%s/shadercache/%08X", save,
                 vk_title_id());
        mkdir_p(dir);
        snprintf(S.pipe_cache_path, sizeof S.pipe_cache_path,
                 "%s/vk-pipelines.bin", dir);
        f = fopen(S.pipe_cache_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n >= 32 && n <= (64L << 20)
                && (data = malloc((size_t)n)) != NULL
                && fread(data, 1, (size_t)n, f) == (size_t)n) {
                const uint32_t *h = (const uint32_t *)data;
                /* VkPipelineCacheHeaderVersionOne: size, version,
                 * vendorID, deviceID, pipelineCacheUUID. */
                if (h[0] == 32 && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE
                    && h[2] == S.vendor_id && h[3] == S.device_id
                    && memcmp((const uint8_t *)data + 16, S.cache_uuid,
                              VK_UUID_SIZE) == 0)
                    size = (size_t)n;
                else
                    fprintf(stderr, "  [SHADER] vk pipeline cache %s:"
                                    " another device/driver, ignored\n",
                            S.pipe_cache_path);
            }
            fclose(f);
            if (!size) {
                free(data);
                data = NULL;
            }
        }
    }
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = size;
    ci.pInitialData = data;
    if (A.CreatePipelineCache(S.device, &ci, NULL, &S.pipe_cache)
            != VK_SUCCESS)
        S.pipe_cache = VK_NULL_HANDLE;
    fprintf(stderr, "  [SHADER] vk pipeline cache %s (%zu bytes loaded)\n",
            S.pipe_cache_path[0] ? S.pipe_cache_path : "(memory only)",
            size);
    free(data);
}

/* Persist the cache (worker when its queue drains, the draw thread in
 * sync mode / teardown after the worker joined). */
static void pipe_cache_save(void)
{
    size_t size = 0;
    void *data;
    char tmp[1088];
    FILE *f;

    if (!S.pipe_cache || !S.pipe_cache_path[0]
        || !__atomic_exchange_n(&S.pipe_cache_dirty, 0, __ATOMIC_RELAXED))
        return;
    if (A.GetPipelineCacheData(S.device, S.pipe_cache, &size, NULL)
            != VK_SUCCESS || !size
        || (data = malloc(size)) == NULL)
        return;
    if (A.GetPipelineCacheData(S.device, S.pipe_cache, &size, data)
            == VK_SUCCESS) {
        snprintf(tmp, sizeof tmp, "%s.tmp", S.pipe_cache_path);
        f = fopen(tmp, "wb");
        if (f) {
            int ok = fwrite(data, 1, size, f) == size;
            fclose(f);
            if (ok)
                rename(tmp, S.pipe_cache_path);
            else
                unlink(tmp);
        }
    }
    free(data);
}

static void *pipe_worker(void *arg)
{
    (void)arg;
    for (;;) {
        int idx;
        PipeKey key;
        VkPipeline pipe;
        pthread_mutex_lock(&S.pipe_mu);
        while (!S.pipe_qcount && !S.pipe_worker_quit)
            pthread_cond_wait(&S.pipe_cv, &S.pipe_mu);
        if (S.pipe_worker_quit && !S.pipe_qcount) {
            pthread_mutex_unlock(&S.pipe_mu);
            break;
        }
        idx = S.pipe_queue[S.pipe_qhead];
        S.pipe_qhead = (S.pipe_qhead + 1) % VK_MAX_PIPE;
        S.pipe_qcount--;
        key = S.pipes[idx].key;
        pthread_mutex_unlock(&S.pipe_mu);
        pipe = pipeline_create(&key);
        S.pipes[idx].pipe = pipe;
        __atomic_store_n(&S.pipes[idx].state,
                         pipe ? PIPE_READY : PIPE_FAILED,
                         __ATOMIC_RELEASE);
        if (pipe)
            __atomic_fetch_add(&S.st.pipe_async_done, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&S.pipe_mu);
        if (__atomic_sub_fetch(&S.pipe_pending, 1, __ATOMIC_RELAXED) == 0)
            pthread_cond_broadcast(&S.pipe_cv);
        pthread_mutex_unlock(&S.pipe_mu);
        if (!__atomic_load_n(&S.pipe_pending, __ATOMIC_RELAXED))
            pipe_cache_save();
    }
    return NULL;
}

/* Wait for every queued compile (cache-full drop, teardown). */
static void pipe_drain(void)
{
    if (!S.pipe_worker_on)
        return;
    pthread_mutex_lock(&S.pipe_mu);
    while (__atomic_load_n(&S.pipe_pending, __ATOMIC_RELAXED) > 0)
        pthread_cond_wait(&S.pipe_cv, &S.pipe_mu);
    pthread_mutex_unlock(&S.pipe_mu);
}

static void pipe_worker_stop(void)
{
    if (!S.pipe_worker_on)
        return;
    pipe_drain();
    pthread_mutex_lock(&S.pipe_mu);
    S.pipe_worker_quit = 1;
    pthread_cond_broadcast(&S.pipe_cv);
    pthread_mutex_unlock(&S.pipe_mu);
    pthread_join(S.pipe_worker, NULL);
    S.pipe_worker_on = 0;
}

/* The pipeline for k: ready now, or NULL -- still compiling on the worker
 * (async on: the caller skips this draw/clear, counted) or creation
 * failed. Deduplicated by key: one job per key, however many draws ask. */
static VkPipeline pipeline_get(const PipeKey *k)
{
    int i;

    pipe_cache_init();
    for (i = 0; i < S.npipes; i++)
        if (memcmp(&S.pipes[i].key, k, sizeof *k) == 0) {
            int st = __atomic_load_n(&S.pipes[i].state,
                                     __ATOMIC_ACQUIRE);
            if (st == PIPE_READY)
                return S.pipes[i].pipe;
            if (st == PIPE_PENDING)
                S.st.pipe_skips++;
            return VK_NULL_HANDLE;
        }
    if (S.npipes >= VK_MAX_PIPE) {
        pipe_drain();
        flush_submit_wait();
        for (i = 0; i < S.npipes; i++)
            if (S.pipes[i].pipe)
                A.DestroyPipeline(S.device, S.pipes[i].pipe, NULL);
        S.npipes = 0;
        fprintf(stderr, "  [GPUVK] pipeline cache full: dropped\n");
    }
    i = S.npipes++;
    S.pipes[i].key = *k;
    S.pipes[i].pipe = VK_NULL_HANDLE;
    if (S.async_shaders && S.pipe_worker_on) {
        S.pipes[i].state = PIPE_PENDING;
        pthread_mutex_lock(&S.pipe_mu);
        S.pipe_queue[S.pipe_qtail] = i;
        S.pipe_qtail = (S.pipe_qtail + 1) % VK_MAX_PIPE;
        S.pipe_qcount++;
        __atomic_fetch_add(&S.pipe_pending, 1, __ATOMIC_RELAXED);
        pthread_cond_signal(&S.pipe_cv);
        pthread_mutex_unlock(&S.pipe_mu);
        S.st.pipe_queued++;
        S.st.pipe_skips++;          /* this draw goes without it */
        S.st.pipes_new++;
        return VK_NULL_HANDLE;
    }
    S.pipes[i].pipe = pipeline_create(k);
    S.pipes[i].state = S.pipes[i].pipe ? PIPE_READY : PIPE_FAILED;
    if (S.pipes[i].pipe)
        __atomic_fetch_add(&S.st.pipe_sync, 1, __ATOMIC_RELAXED);
    S.st.pipes_new++;
    return S.pipes[i].pipe;
}

/* ---- the back end ---------------------------------------------------------- */

typedef struct {
    float surf[2], tex[2], zmax_recip;
    uint32_t alpha_func;
    float alpha_ref;
    uint32_t has_tex;   /* a real stage-0 texture (not the white stand-in) */
} PushConst;

static void set_view_scissor(const Nv2aSurface *s, uint32_t tw, uint32_t th)
{
    VkViewport vp;
    VkRect2D sc;

    memset(&vp, 0, sizeof vp);
    vp.width = (float)tw;
    vp.height = (float)th;
    vp.maxDepth = 1.0f;
    memset(&sc, 0, sizeof sc);
    sc.offset.x = (int32_t)s->clip_x;
    sc.offset.y = (int32_t)s->clip_y;
    sc.extent.width = s->width;
    sc.extent.height = s->height;
    if (sc.offset.x + (int32_t)sc.extent.width > (int32_t)tw)
        sc.extent.width = tw > s->clip_x ? tw - s->clip_x : 0;
    if (sc.offset.y + (int32_t)sc.extent.height > (int32_t)th)
        sc.extent.height = th > s->clip_y ? th - s->clip_y : 0;
    A.CmdSetViewport(S.cmd, 0, 1, &vp);
    A.CmdSetScissor(S.cmd, 0, 1, &sc);
}

static VkDescriptorSet descriptor_for(VkImg *img, VkSampler sampler)
{
    VkDescriptorSetAllocateInfo ai;
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet wr;
    VkDescriptorSet set;
    VkResult r;

    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = S.desc_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &S.set_layout;
    r = A.AllocateDescriptorSets(S.device, &ai, &set);
    if (r != VK_SUCCESS) {
        /* A frame with more draws than the pool holds: submit what is
         * recorded (which resets the pool) and try once more. The caller
         * re-opens the render pass after this. */
        flush_submit_wait();
        if (!ensure_cmd())
            return VK_NULL_HANDLE;
        r = A.AllocateDescriptorSets(S.device, &ai, &set);
        if (r != VK_SUCCESS)
            return VK_NULL_HANDLE;
    }
    memset(&ii, 0, sizeof ii);
    ii.sampler = sampler;
    ii.imageView = img->view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = set;
    wr.dstBinding = 0;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    A.UpdateDescriptorSets(S.device, 1, &wr, 0, NULL);
    return set;
}

static void vk_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    VkRT *rt;
    VkDepth *depth;
    uint32_t tw, th;
    VkClearAttachment atts[2];
    VkClearRect rect;
    uint32_t n = 0;
    int color_partial = 0;

    if (!bind_target(s, rs->zeta_va, &rt, &depth, &tw, &th))
        return;
    if (rt) {
        /* A clear of every channel over the whole surface makes the old
         * guest bytes moot: no seed upload (nv2a_gl.c). */
        int whole = s->clip_x == 0 && s->clip_y == 0
                 && s->width >= rt->w && s->height >= rt->h;
        int all = (flags & 0x70) == 0x70 && (rt->bpp == 2 || (flags & 0x80));
        if (whole && all && rt->seed)
            rt->seed = 0;
        rt_seed(rt);
        color_partial = (flags & 0xF0) && !all;
    }
    if (!ensure_render_pass(rt, depth))
        return;
    memset(&rect, 0, sizeof rect);
    rect.rect.offset.x = (int32_t)s->clip_x;
    rect.rect.offset.y = (int32_t)s->clip_y;
    rect.rect.extent.width = s->width;
    rect.rect.extent.height = s->height;
    if (rect.rect.offset.x + (int32_t)rect.rect.extent.width > (int32_t)tw)
        rect.rect.extent.width = tw > s->clip_x ? tw - s->clip_x : 0;
    if (rect.rect.offset.y + (int32_t)rect.rect.extent.height > (int32_t)th)
        rect.rect.extent.height = th > s->clip_y ? th - s->clip_y : 0;
    rect.layerCount = 1;
    if (!rect.rect.extent.width || !rect.rect.extent.height)
        return;
    memset(atts, 0, sizeof atts);
    if ((flags & 0xF0) && rt && !color_partial) {
        atts[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        atts[n].colorAttachment = 0;
        atts[n].clearValue.color.float32[0] = ((argb >> 16) & 0xFF) / 255.0f;
        atts[n].clearValue.color.float32[1] = ((argb >> 8) & 0xFF) / 255.0f;
        atts[n].clearValue.color.float32[2] = (argb & 0xFF) / 255.0f;
        atts[n].clearValue.color.float32[3] = rt->bpp == 2
                                                  ? 1.0f
                                                  : (argb >> 24) / 255.0f;
        n++;
    }
    if (flags & 0x03) {
        atts[n].aspectMask = 0;
        if (flags & 0x01) {
            atts[n].aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
            atts[n].clearValue.depthStencil.depth =
                ((s->format >> 4) & 0xF) == 1
                    ? (float)(zstencil & 0xFFFF) / 65535.0f
                    : (float)(zstencil >> 8) / 16777215.0f;
        }
        if (flags & 0x02) {
            atts[n].aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            atts[n].clearValue.depthStencil.stencil = zstencil & 0xFF;
        }
        n++;
    }
    if (n)
        A.CmdClearAttachments(S.cmd, n, atts, 1, &rect);
    if (color_partial) {
        /* vkCmdClearAttachments has no channel mask: a quad through the
         * draw pipeline, colour mask from the clear flags, everything
         * else off. Vertices are the clip rectangle's corners. */
        Nv2aRenderState qrs;
        PipeKey k;
        VkPipeline pipe;
        VkImg *white = white_img();
        VkDescriptorSet set;
        PushConst pc;
        VkDeviceSize off;
        uint8_t *ptr;
        float x0 = (float)s->clip_x, y0 = (float)s->clip_y;
        float x1 = (float)(s->clip_x + s->width);
        float y1 = (float)(s->clip_y + s->height);
        struct { float x, y, z, rhw; uint32_t diffuse; float u, v; } quad[6];
        int i;
        static const int idx[6] = { 0, 1, 2, 2, 1, 3 };
        float cx[4], cy[4];

        if (!white)
            return;
        memset(&qrs, 0, sizeof qrs);
        qrs.color_mask = ((flags & 0x10) ? 0x00010000u : 0)
                       | ((flags & 0x20) ? 0x00000100u : 0)
                       | ((flags & 0x40) ? 0x00000001u : 0)
                       | ((flags & 0x80) ? 0x01000000u : 0);
        pipe_key(&qrs, rt->bpp, 1, &k);
        pipe = pipeline_get(&k);
        set = descriptor_for(white, sampler_get(3, 3, 0));
        if (!pipe || !set)
            return;
        if (!ensure_render_pass(rt, depth))
            return;
        cx[0] = x0; cy[0] = y0; cx[1] = x1; cy[1] = y0;
        cx[2] = x0; cy[2] = y1; cx[3] = x1; cy[3] = y1;
        for (i = 0; i < 6; i++) {
            quad[i].x = cx[idx[i]];
            quad[i].y = cy[idx[i]];
            quad[i].z = 0.0f;
            quad[i].rhw = 1.0f;
            quad[i].diffuse = rt->bpp == 2 ? (argb | 0xFF000000u) : argb;
            quad[i].u = 0.0f;
            quad[i].v = 0.0f;
        }
        off = dyn_alloc(&S.vbuf, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                        sizeof quad, 16, &ptr);
        if (off == (VkDeviceSize)-1)
            return;
        memcpy(ptr, quad, sizeof quad);
        A.CmdBindPipeline(S.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        A.CmdBindDescriptorSets(S.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                S.pipe_layout, 0, 1, &set, 0, NULL);
        A.CmdBindVertexBuffers(S.cmd, 0, 1, &S.vbuf.buf, &off);
        set_view_scissor(s, tw, th);
        {
            float bc[4] = { 0, 0, 0, 0 };
            A.CmdSetBlendConstants(S.cmd, bc);
        }
        A.CmdSetStencilCompareMask(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                   0xFF);
        A.CmdSetStencilWriteMask(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
        A.CmdSetStencilReference(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        A.CmdSetDepthBias(S.cmd, 0.0f, 0.0f, 0.0f);
        memset(&pc, 0, sizeof pc);
        pc.surf[0] = (float)tw;
        pc.surf[1] = (float)th;
        pc.tex[0] = 1.0f;
        pc.tex[1] = 1.0f;
        pc.zmax_recip = 1.0f / 16777215.0f;
        pc.alpha_func = 0x207;
        A.CmdPushConstants(S.cmd, S.pipe_layout,
                           VK_SHADER_STAGE_VERTEX_BIT
                               | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof pc, &pc);
        A.CmdDraw(S.cmd, 6, 1, 0, 0);
    }
    if ((flags & 0xF0) && rt)
        rt->dirty = 1;
    S.st.clears++;
}

static void vk_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    VkRT *rt;
    VkDepth *depth;
    VkTex *tex = NULL;
    VkImg *img;
    VkSampler sampler;
    VkDescriptorSet set;
    PipeKey k;
    VkPipeline pipe;
    PushConst pc;
    VkDeviceSize off;
    uint8_t *ptr;
    uint32_t tw, th, i;
    int linear = 0;

    if (b->count < 3)
        return;
    if (b->texture) {
        uint32_t mag = (b->texture->filter >> 24) & 0xF;
        uint32_t min = (b->texture->filter >> 16) & 0xFF;
        tex = tex_get(b->texture);
        linear = S.bilinear || mag == 2 || min == 2 || min == 4 || min == 6;
    }
    if (!bind_target(s, rs->zeta_va, &rt, &depth, &tw, &th))
        return;
    rt_seed(rt);
    img = tex ? &tex->img : white_img();
    if (!img)
        return;
    sampler = tex ? sampler_get(b->texture->addr_u, b->texture->addr_v,
                                linear)
                  : sampler_get(3, 3, 0);
    if (!sampler)
        return;
    pipe_key(rs, rt ? rt->bpp : 4, rt != NULL, &k);
    pipe = pipeline_get(&k);
    if (!pipe)
        return;
    if (!ensure_render_pass(rt, depth))
        return;
    set = descriptor_for(img, sampler);
    if (!set)
        return;
    /* descriptor_for may have flushed (pool full), closing the pass. */
    if (!ensure_render_pass(rt, depth))
        return;
    off = dyn_alloc(&S.vbuf, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                    (VkDeviceSize)b->count * 28, 16, &ptr);
    if (off == (VkDeviceSize)-1)
        return;
    for (i = 0; i < b->count; i++) {
        const Nv2aVertex *v = &b->vertices[i];
        uint8_t *o = ptr + (size_t)i * 28;
        memcpy(o, &v->x, 4);
        memcpy(o + 4, &v->y, 4);
        memcpy(o + 8, &v->z, 4);
        memcpy(o + 12, &v->rhw, 4);
        memcpy(o + 16, &v->diffuse, 4);
        memcpy(o + 20, &v->u, 4);
        memcpy(o + 24, &v->v, 4);
    }
    A.CmdBindPipeline(S.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    A.CmdBindDescriptorSets(S.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            S.pipe_layout, 0, 1, &set, 0, NULL);
    A.CmdBindVertexBuffers(S.cmd, 0, 1, &S.vbuf.buf, &off);
    set_view_scissor(s, tw, th);
    {
        float bc[4];
        bc[0] = ((rs->blend_color >> 16) & 0xFF) / 255.0f;
        bc[1] = ((rs->blend_color >> 8) & 0xFF) / 255.0f;
        bc[2] = (rs->blend_color & 0xFF) / 255.0f;
        bc[3] = (rs->blend_color >> 24) / 255.0f;
        A.CmdSetBlendConstants(S.cmd, bc);
    }
    A.CmdSetStencilCompareMask(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                               rs->stencil_func_mask & 0xFF);
    A.CmdSetStencilWriteMask(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                             rs->stencil_write_mask & 0xFF);
    A.CmdSetStencilReference(S.cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                             rs->stencil_ref & 0xFF);
    A.CmdSetDepthBias(S.cmd,
                      rs->poly_offset_units
                          * (((s->format >> 4) & 0xF) == 1 ? 256.0f : 1.0f),
                      0.0f, rs->poly_offset_factor);
    memset(&pc, 0, sizeof pc);
    pc.surf[0] = (float)tw;
    pc.surf[1] = (float)th;
    pc.tex[0] = tex ? (float)tex->width : 1.0f;
    pc.tex[1] = tex ? (float)tex->height : 1.0f;
    pc.zmax_recip = 1.0f / (((s->format >> 4) & 0xF) == 1 ? 65535.0f
                                                           : 16777215.0f);
    pc.alpha_func = rs->alpha_test_enable ? rs->alpha_func : 0x207;
    pc.alpha_ref = (float)(rs->alpha_ref & 0xFF) / 255.0f;
    pc.has_tex = tex != NULL;
    A.CmdPushConstants(S.cmd, S.pipe_layout,
                       VK_SHADER_STAGE_VERTEX_BIT
                           | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof pc, &pc);
    A.CmdDraw(S.cmd, b->count, 1, 0, 0);
    if (rt && (rs->color_mask & 0x01010101u))
        rt->dirty = 1;
    S.st.draws++;
    S.st.tris += b->count / 3;
}

static int vk_present(const Nv2aPresentSurface *now, int sync,
                      Nv2aPresentSurface *ready)
{
    VkRT *rt = rt_find_va(now->va);
    uint8_t *px;

    *ready = *now;
    ready->host_px = NULL;
    ready->host_w = ready->host_h = ready->host_pitch = ready->host_format = 0;
    if (!rt) {
        S.st.present_no_rt++;
        return 1;             /* not a GPU target: guest memory is current */
    }
    rt_cpu_check(rt, 1);
    if (rt->seed) {
        /* Never drawn into: guest memory already holds the frame. */
        S.st.present_seed++;
        return 1;
    }
    px = readback_pixels(rt);         /* submit + fence wait + read-back */
    if (!px) {
        S.st.present_fail++;
        return 1;
    }
    S.st.present_ok++;
    {
        /* Is the read-back itself black? Sampled (every 16th pixel), so
         * the log separates a rendering black (cull/diffuse/depth) from
         * a post-chain black (LSFG/upscale/CAS over good pixels). */
        size_t i, n = (size_t)rt->w * rt->h;
        int any = 0;
        for (i = 0; i < n; i += 16)
            if (px[i * 4] | px[i * 4 + 1] | px[i * 4 + 2]) {
                any = 1;
                break;
            }
        if (any)
            S.st.present_nonblack++;
        else
            S.st.present_black++;
    }
    rt_store_guest(rt, px);
    snap_refresh(rt->va, rt_guest_len(rt));
    rt->dirty = 0;
    if (sync)
        return 1;             /* ready == now, pixels in guest memory */
    if (now->x + now->w <= rt->w && now->y + now->h <= rt->h && now->w
        && now->h) {
        ready->host_px = px + ((size_t)now->y * rt->w + now->x) * 4;
        ready->host_w = now->w;
        ready->host_h = now->h;
        ready->host_pitch = rt->w * 4;
        ready->host_format = NV2A_HOST_FORMAT_RGBX8888;
    }
    return 1;
}

static void vk_flip(void)
{
    S.frame++;
    S.st.frames++;
    if (S.st.frames >= 600) {         /* ~10 s at 60 fps: anti-flood */
        fprintf(stderr, "  [GPUVK] frame %u: %u draws, %u tris, %u clears,"
                        " %u tex uploads (%u failed), %u pipelines"
                        " (%d total), %u readbacks, %u flushes\n",
                S.frame, S.st.draws, S.st.tris, S.st.clears,
                S.st.tex_uploads, S.st.tex_failed, S.st.pipes_new,
                S.npipes, S.st.readbacks, S.st.flushes);
        if (S.st.pipe_queued || S.st.pipe_async_done || S.st.pipe_sync
            || S.st.pipe_skips || S.st.pipe_failed)
            fprintf(stderr, "  [SHADER] api=Vulkan async=%s queued=%u"
                            " compiled_gameplay=%u compiled_warmup=0"
                            " compiled_sync=%u pending=%d draws_skipped=%u"
                            " failed=%u compile_ms=%u compile_max_ms=%u"
                            " (last 600 frames)\n",
                    S.async_shaders && S.pipe_worker_on ? "worker" : "off",
                    S.st.pipe_queued, S.st.pipe_async_done, S.st.pipe_sync,
                    __atomic_load_n(&S.pipe_pending, __ATOMIC_RELAXED),
                    S.st.pipe_skips, S.st.pipe_failed,
                    S.st.pipe_compile_ms, S.st.pipe_compile_max_ms);
        fprintf(stderr, "  [GPUVK] present ok=%u nonblack=%u black=%u"
                        " no_rt=%u seed=%u fail=%u (last 600 frames)\n",
                S.st.present_ok, S.st.present_nonblack, S.st.present_black,
                S.st.present_no_rt, S.st.present_seed, S.st.present_fail);
        if (!S.pipe_worker_on)
            pipe_cache_save();      /* sync mode: persist from here */
        memset(&S.st, 0, sizeof S.st);
    }
}

/* Save states (nv2a_backend.h): flush puts every target in guest memory;
 * drop forgets the caches so they rebuild from restored guest memory. */
static void vk_state(int op)
{
    int i;

    if (op == NV2A_BACKEND_STATE_FLUSH) {
        for (i = 0; i < VK_MAX_RT; i++)
            if (S.rt[i].img.image)
                rt_writeback(&S.rt[i]);
        flush_submit_wait();
    } else if (op == NV2A_BACKEND_STATE_DROP) {
        flush_submit_wait();
        for (i = 0; i < VK_MAX_RT; i++)
            if (S.rt[i].img.image || S.rt[i].snap)
                rt_destroy(&S.rt[i]);
        for (i = 0; i < VK_MAX_DEPTH; i++)
            if (S.depth[i].img.image)
                depth_destroy(&S.depth[i]);
        for (i = 0; i < VK_MAX_TEX; i++)
            if (S.tex[i].bytes)
                tex_drop_entry(&S.tex[i]);
        S.ntex = 0;
    }
}

static Nv2aBackend s_backend = {
    .clear = vk_clear,
    .draw = vk_draw,
    .flip = vk_flip,
    /* No CAP_PIXEL / CAP_PROGRAM in phase 1. CAP_CULL alone, so strips
     * arrive with one winding and culling is correct. */
    .caps = NV2A_BACKEND_CAP_CULL,
    .state = vk_state,
};

/* ---- probe and install ----------------------------------------------------- */

static char s_device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static char s_driver_name[VK_MAX_DRIVER_NAME_SIZE];
static char s_driver_info[VK_MAX_DRIVER_INFO_SIZE];

#define LOAD_INST(name)                                                        \
    do {                                                                       \
        A.name = (PFN_vk##name)A.GetInstanceProcAddr(S.instance, "vk" #name);  \
        if (!A.name) {                                                         \
            if (A.DestroyInstance)                                             \
                A.DestroyInstance(S.instance, NULL);                           \
            S.instance = VK_NULL_HANDLE;                                       \
            return "no vk" #name;                                              \
        }                                                                      \
    } while (0)
#define LOAD_DEV(name)                                                         \
    do {                                                                       \
        A.name = (PFN_vk##name)A.GetDeviceProcAddr(S.device, "vk" #name);      \
        if (!A.name) {                                                         \
            if (A.DestroyDevice)                                               \
                A.DestroyDevice(S.device, NULL);                               \
            S.device = VK_NULL_HANDLE;                                         \
            A.DestroyInstance(S.instance, NULL);                               \
            S.instance = VK_NULL_HANDLE;                                       \
            return "no vk" #name;                                              \
        }                                                                      \
    } while (0)

/* Create instance + device through gipa (the custom driver's, or the
 * system loader's). NULL on success (S holds the objects, to be reused
 * for drawing), else a short reason; partial objects are destroyed. */
static const char *probe_create(PFN_vkGetInstanceProcAddr gipa)
{
    VkApplicationInfo app;
    VkInstanceCreateInfo ici;
    VkPhysicalDevice phys[16];
    uint32_t nphys = 16, i, api = VK_API_VERSION_1_0;
    int best = -1, best_score = -1;
    uint32_t best_family = 0;
    VkFormatProperties fp;
    VkDeviceQueueCreateInfo qci;
    VkDeviceCreateInfo dci;
    float prio = 1.0f;

    memset(&A, 0, sizeof A);
    s_device_name[0] = s_driver_name[0] = s_driver_info[0] = 0;
    A.GetInstanceProcAddr = gipa;
    A.CreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    A.EnumerateInstanceVersion =
        (PFN_vkEnumerateInstanceVersion)gipa(NULL,
                                             "vkEnumerateInstanceVersion");
    if (!A.CreateInstance)
        return "no vkCreateInstance";
    if (A.EnumerateInstanceVersion
        && A.EnumerateInstanceVersion(&api) == VK_SUCCESS
        && api > VK_API_VERSION_1_2)
        api = VK_API_VERSION_1_2;     /* driver properties are 1.2 core */
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "xrecomp";
    app.pEngineName = "nv2a_vk";
    app.apiVersion = api;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    if (A.CreateInstance(&ici, NULL, &S.instance) != VK_SUCCESS)
        return "vkCreateInstance failed";
    LOAD_INST(DestroyInstance);
    LOAD_INST(EnumeratePhysicalDevices);
    LOAD_INST(GetPhysicalDeviceProperties);
    LOAD_INST(GetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(GetPhysicalDeviceMemoryProperties);
    LOAD_INST(GetPhysicalDeviceFormatProperties);
    LOAD_INST(CreateDevice);
    LOAD_INST(GetDeviceProcAddr);
    A.GetPhysicalDeviceProperties2 =
        (PFN_vkGetPhysicalDeviceProperties2)A.GetInstanceProcAddr(
            S.instance, "vkGetPhysicalDeviceProperties2");
    if (!A.GetPhysicalDeviceProperties2)
        A.GetPhysicalDeviceProperties2 =
            (PFN_vkGetPhysicalDeviceProperties2)A.GetInstanceProcAddr(
                S.instance, "vkGetPhysicalDeviceProperties2KHR");

    if (A.EnumeratePhysicalDevices(S.instance, &nphys, phys) != VK_SUCCESS
        || !nphys) {
        A.DestroyInstance(S.instance, NULL);
        S.instance = VK_NULL_HANDLE;
        return "no Vulkan physical device";
    }
    for (i = 0; i < nphys; i++) {
        VkPhysicalDeviceProperties props;
        VkQueueFamilyProperties qf[16];
        uint32_t nqf = 16, j;
        int score = 0, family = -1;

        A.GetPhysicalDeviceProperties(phys[i], &props);
        A.GetPhysicalDeviceQueueFamilyProperties(phys[i], &nqf, qf);
        for (j = 0; j < nqf; j++)
            if (qf[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                family = (int)j;
                break;
            }
        if (family < 0)
            continue;
        A.GetPhysicalDeviceFormatProperties(phys[i],
                                            VK_FORMAT_R8G8B8A8_UNORM, &fp);
        if ((fp.optimalTilingFeatures
             & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            != (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            continue;
        A.GetPhysicalDeviceFormatProperties(phys[i],
                                            VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        if (fp.optimalTilingFeatures
            & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            S.depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
        } else {
            A.GetPhysicalDeviceFormatProperties(
                phys[i], VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
            if (!(fp.optimalTilingFeatures
                  & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
                continue;
            S.depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
        }
        score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
              : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
                  ? 2
                  : 1;
        if (score > best_score) {
            best_score = score;
            best = (int)i;
            best_family = (uint32_t)family;
            S.max_dim = props.limits.maxImageDimension2D;
            S.vendor_id = props.vendorID;
            S.device_id = props.deviceID;
            memcpy(S.cache_uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
            snprintf(s_device_name, sizeof s_device_name, "%s",
                     props.deviceName);
        }
    }
    if (best < 0) {
        A.DestroyInstance(S.instance, NULL);
        S.instance = VK_NULL_HANDLE;
        return "no device with a graphics queue and the formats needed";
    }
    S.phys = phys[best];
    S.queue_family = best_family;
    A.GetPhysicalDeviceMemoryProperties(S.phys, &S.mem_props);
    snprintf(s_driver_name, sizeof s_driver_name, "unknown");
    snprintf(s_driver_info, sizeof s_driver_info, "unknown");
    if (api >= VK_API_VERSION_1_2 && A.GetPhysicalDeviceProperties2) {
        VkPhysicalDeviceDriverProperties drv;
        VkPhysicalDeviceProperties2 props2;
        memset(&drv, 0, sizeof drv);
        drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        memset(&props2, 0, sizeof props2);
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &drv;
        A.GetPhysicalDeviceProperties2(S.phys, &props2);
        if (drv.driverName[0])
            snprintf(s_driver_name, sizeof s_driver_name, "%s",
                     drv.driverName);
        if (drv.driverInfo[0])
            snprintf(s_driver_info, sizeof s_driver_info, "%s",
                     drv.driverInfo);
    }
    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = S.queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (A.CreateDevice(S.phys, &dci, NULL, &S.device) != VK_SUCCESS) {
        A.DestroyInstance(S.instance, NULL);
        S.instance = VK_NULL_HANDLE;
        return "vkCreateDevice failed";
    }
    LOAD_DEV(DestroyDevice);
    LOAD_DEV(GetDeviceQueue);
    LOAD_DEV(DeviceWaitIdle);
    LOAD_DEV(QueueSubmit);
    LOAD_DEV(CreateCommandPool);
    LOAD_DEV(DestroyCommandPool);
    LOAD_DEV(AllocateCommandBuffers);
    LOAD_DEV(ResetCommandBuffer);
    LOAD_DEV(BeginCommandBuffer);
    LOAD_DEV(EndCommandBuffer);
    LOAD_DEV(CreateFence);
    LOAD_DEV(DestroyFence);
    LOAD_DEV(ResetFences);
    LOAD_DEV(WaitForFences);
    LOAD_DEV(CreateBuffer);
    LOAD_DEV(DestroyBuffer);
    LOAD_DEV(GetBufferMemoryRequirements);
    LOAD_DEV(CreateImage);
    LOAD_DEV(DestroyImage);
    LOAD_DEV(GetImageMemoryRequirements);
    LOAD_DEV(AllocateMemory);
    LOAD_DEV(FreeMemory);
    LOAD_DEV(BindBufferMemory);
    LOAD_DEV(BindImageMemory);
    LOAD_DEV(MapMemory);
    LOAD_DEV(UnmapMemory);
    LOAD_DEV(FlushMappedMemoryRanges);
    LOAD_DEV(InvalidateMappedMemoryRanges);
    LOAD_DEV(CreateImageView);
    LOAD_DEV(DestroyImageView);
    LOAD_DEV(CreateSampler);
    LOAD_DEV(DestroySampler);
    LOAD_DEV(CreateRenderPass);
    LOAD_DEV(DestroyRenderPass);
    LOAD_DEV(CreateFramebuffer);
    LOAD_DEV(DestroyFramebuffer);
    LOAD_DEV(CreateShaderModule);
    LOAD_DEV(DestroyShaderModule);
    LOAD_DEV(CreatePipelineLayout);
    LOAD_DEV(DestroyPipelineLayout);
    LOAD_DEV(CreateGraphicsPipelines);
    LOAD_DEV(DestroyPipeline);
    LOAD_DEV(CreatePipelineCache);
    LOAD_DEV(DestroyPipelineCache);
    LOAD_DEV(GetPipelineCacheData);
    LOAD_DEV(CreateDescriptorSetLayout);
    LOAD_DEV(DestroyDescriptorSetLayout);
    LOAD_DEV(CreateDescriptorPool);
    LOAD_DEV(DestroyDescriptorPool);
    LOAD_DEV(ResetDescriptorPool);
    LOAD_DEV(AllocateDescriptorSets);
    LOAD_DEV(UpdateDescriptorSets);
    LOAD_DEV(CmdPipelineBarrier);
    LOAD_DEV(CmdCopyBufferToImage);
    LOAD_DEV(CmdCopyImageToBuffer);
    LOAD_DEV(CmdBeginRenderPass);
    LOAD_DEV(CmdEndRenderPass);
    LOAD_DEV(CmdBindPipeline);
    LOAD_DEV(CmdBindDescriptorSets);
    LOAD_DEV(CmdBindVertexBuffers);
    LOAD_DEV(CmdSetViewport);
    LOAD_DEV(CmdSetScissor);
    LOAD_DEV(CmdSetBlendConstants);
    LOAD_DEV(CmdSetStencilCompareMask);
    LOAD_DEV(CmdSetStencilWriteMask);
    LOAD_DEV(CmdSetStencilReference);
    LOAD_DEV(CmdSetDepthBias);
    LOAD_DEV(CmdPushConstants);
    LOAD_DEV(CmdDraw);
    LOAD_DEV(CmdClearAttachments);
    A.GetDeviceQueue(S.device, S.queue_family, 0, &S.queue);
    return NULL;
}

static void teardown(void)
{
    int i;

    if (!S.device)
        return;
    pipe_worker_stop();
    pipe_cache_save();
    A.DeviceWaitIdle(S.device);
    for (i = 0; i < VK_MAX_RT; i++)
        if (S.rt[i].img.image || S.rt[i].snap)
            rt_destroy(&S.rt[i]);
    for (i = 0; i < VK_MAX_DEPTH; i++)
        if (S.depth[i].img.image)
            depth_destroy(&S.depth[i]);
    for (i = 0; i < VK_MAX_TEX; i++)
        if (S.tex[i].bytes)
            tex_drop_entry(&S.tex[i]);
    for (i = 0; i < S.npipes; i++)
        if (S.pipes[i].pipe)
            A.DestroyPipeline(S.device, S.pipes[i].pipe, NULL);
    if (S.pipe_cache)
        A.DestroyPipelineCache(S.device, S.pipe_cache, NULL);
    for (i = 0; i < S.nsamplers; i++)
        A.DestroySampler(S.device, S.samplers[i].sampler, NULL);
    img_destroy(&S.white);
    dynbuf_destroy(&S.vbuf);
    dynbuf_destroy(&S.staging);
    dynbuf_destroy(&S.readback);
    if (S.rp_color_depth)
        A.DestroyRenderPass(S.device, S.rp_color_depth, NULL);
    if (S.rp_depth_only)
        A.DestroyRenderPass(S.device, S.rp_depth_only, NULL);
    if (S.vert_mod)
        A.DestroyShaderModule(S.device, S.vert_mod, NULL);
    if (S.frag_mod)
        A.DestroyShaderModule(S.device, S.frag_mod, NULL);
    if (S.pipe_layout)
        A.DestroyPipelineLayout(S.device, S.pipe_layout, NULL);
    if (S.desc_pool)
        A.DestroyDescriptorPool(S.device, S.desc_pool, NULL);
    if (S.set_layout)
        A.DestroyDescriptorSetLayout(S.device, S.set_layout, NULL);
    if (S.fence)
        A.DestroyFence(S.device, S.fence, NULL);
    if (S.cmd_pool)
        A.DestroyCommandPool(S.device, S.cmd_pool, NULL);
    A.DestroyDevice(S.device, NULL);
    A.DestroyInstance(S.instance, NULL);
    memset(&S, 0, sizeof S);
}

static VkRenderPass make_render_pass(int has_color)
{
    VkAttachmentDescription atts[2];
    VkAttachmentReference color_ref, depth_ref;
    VkSubpassDescription sub;
    VkSubpassDependency deps[2];
    VkRenderPassCreateInfo ci;
    VkRenderPass rp;

    memset(atts, 0, sizeof atts);
    atts[0].format = has_color ? VK_FORMAT_R8G8B8A8_UNORM : S.depth_format;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = has_color ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                                      : VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[0].stencilStoreOp = has_color ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                       : VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].initialLayout = has_color
                                ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    atts[0].finalLayout = atts[0].initialLayout;
    atts[1] = atts[0];
    atts[1].format = S.depth_format;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    memset(&color_ref, 0, sizeof color_ref);
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    memset(&depth_ref, 0, sizeof depth_ref);
    depth_ref.attachment = has_color ? 1 : 0;
    depth_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = has_color ? 1 : 0;
    sub.pColorAttachments = has_color ? &color_ref : NULL;
    sub.pDepthStencilAttachment = &depth_ref;
    memset(deps, 0, sizeof deps);
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                         | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                         | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                         | VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                         | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                         | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                          | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                          | VK_ACCESS_TRANSFER_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                          | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                          | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                          | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = deps[0].dstStageMask;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = deps[0].dstAccessMask;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT
                          | VK_ACCESS_MEMORY_WRITE_BIT;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = has_color ? 2 : 1;
    ci.pAttachments = atts;
    ci.subpassCount = 1;
    ci.pSubpasses = &sub;
    ci.dependencyCount = 2;
    ci.pDependencies = deps;
    if (A.CreateRenderPass(S.device, &ci, NULL, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return rp;
}

static VkShaderModule make_shader(const uint32_t *spv, size_t words)
{
    VkShaderModuleCreateInfo ci;
    VkShaderModule mod;

    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = words * 4;
    ci.pCode = spv;
    if (A.CreateShaderModule(S.device, &ci, NULL, &mod) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return mod;
}

/* The fixed objects the back end draws with. NULL on success. */
static const char *create_fixed_objects(void)
{
    VkCommandPoolCreateInfo pci;
    VkCommandBufferAllocateInfo cai;
    VkFenceCreateInfo fci;
    VkDescriptorSetLayoutBinding binding;
    VkDescriptorSetLayoutCreateInfo slci;
    VkDescriptorPoolSize pool_size;
    VkDescriptorPoolCreateInfo dpci;
    VkPushConstantRange push;
    VkPipelineLayoutCreateInfo plci;

    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = S.queue_family;
    if (A.CreateCommandPool(S.device, &pci, NULL, &S.cmd_pool) != VK_SUCCESS)
        return "vkCreateCommandPool failed";
    memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = S.cmd_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (A.AllocateCommandBuffers(S.device, &cai, &S.cmd) != VK_SUCCESS)
        return "vkAllocateCommandBuffers failed";
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (A.CreateFence(S.device, &fci, NULL, &S.fence) != VK_SUCCESS)
        return "vkCreateFence failed";
    memset(&binding, 0, sizeof binding);
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    memset(&slci, 0, sizeof slci);
    slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    slci.bindingCount = 1;
    slci.pBindings = &binding;
    if (A.CreateDescriptorSetLayout(S.device, &slci, NULL, &S.set_layout)
        != VK_SUCCESS)
        return "vkCreateDescriptorSetLayout failed";
    pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_size.descriptorCount = 8192;
    memset(&dpci, 0, sizeof dpci);
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 8192;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &pool_size;
    if (A.CreateDescriptorPool(S.device, &dpci, NULL, &S.desc_pool)
        != VK_SUCCESS)
        return "vkCreateDescriptorPool failed";
    push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    push.offset = 0;
    push.size = sizeof(PushConst);
    memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &S.set_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &push;
    if (A.CreatePipelineLayout(S.device, &plci, NULL, &S.pipe_layout)
        != VK_SUCCESS)
        return "vkCreatePipelineLayout failed";
    S.vert_mod = make_shader(nv2a_vk_vert_spv,
                             sizeof nv2a_vk_vert_spv / sizeof(uint32_t));
    S.frag_mod = make_shader(nv2a_vk_frag_spv,
                             sizeof nv2a_vk_frag_spv / sizeof(uint32_t));
    if (!S.vert_mod || !S.frag_mod)
        return "vkCreateShaderModule failed";
    S.rp_color_depth = make_render_pass(1);
    S.rp_depth_only = make_render_pass(0);
    if (!S.rp_color_depth || !S.rp_depth_only)
        return "vkCreateRenderPass failed";
    return NULL;
}

int nv2a_vk_install_from_env(void)
{
    const char *e = getenv("RECOMP_GPU");
    const char *reason = NULL;
    PFN_vkGetInstanceProcAddr gipa;
    char selected[128];
    int applied = 0, custom_was_selected;

    if (!env_is_vulkan(e))
        return 0;
    if (S.installed)
        return 1;
    custom_was_selected = custom_selected();
    snprintf(selected, sizeof selected, "system");
    gipa = custom_driver_open();
    if (custom_was_selected && vkd.id[0])
        snprintf(selected, sizeof selected, "%s", vkd.id);
    if (gipa) {
        reason = probe_create(gipa);
        if (!reason) {
            applied = 1;
        } else {
            fprintf(stderr, "  [GPUVK] custom driver %s unusable (%s);"
                            " system driver\n", selected, reason);
            vkd_done("unsupported");
            gipa = NULL;
        }
    }
    if (!applied) {
        gipa = system_driver_open();
        reason = gipa ? probe_create(gipa) : "libvulkan.so not loadable";
    }
    if (!reason)
        reason = create_fixed_objects();
    if (reason) {
        fprintf(stderr, "  [DRIVER] api=Vulkan selected=%s applied=no"
                        " driverName=%s driverInfo=%s device=%s"
                        " reason=%s\n",
                selected,
                s_driver_name[0] ? s_driver_name : "unknown",
                s_driver_info[0] ? s_driver_info : "unknown",
                s_device_name[0] ? s_device_name : "none", reason);
        fprintf(stderr, "  [GPUVK] Vulkan unavailable (%s);"
                        " falling back to GLES\n", reason);
        if (applied)
            vkd_done("unsupported");
        teardown();
        setenv("RECOMP_GPU", "gles", 1);
        return 0;
    }
    if (applied)
        vkd_done("ok");
    S.bilinear = env_or_null("RECOMP_TEX_BILINEAR")
              && strcmp(getenv("RECOMP_TEX_BILINEAR"), "0") != 0;
    {
        const char *ae = getenv("RECOMP_GPU_ASYNC_SHADERS");
        S.async_shaders = !(ae && strcmp(ae, "0") == 0);
        pthread_mutex_init(&S.pipe_mu, NULL);
        pthread_cond_init(&S.pipe_cv, NULL);
        if (S.async_shaders
            && pthread_create(&S.pipe_worker, NULL, pipe_worker, NULL) == 0)
            S.pipe_worker_on = 1;
        fprintf(stderr, "  [SHADER] async=%s api=Vulkan worker=%s"
                        " (RECOMP_GPU_ASYNC_SHADERS=%s; draws whose pipeline"
                        " is still compiling are skipped, counted in the"
                        " heartbeat)\n",
                S.async_shaders && S.pipe_worker_on ? "on" : "off",
                S.pipe_worker_on ? "on" : "off", ae ? ae : "unset");
    }
    fprintf(stderr, "  [DRIVER] api=Vulkan selected=%s applied=%s"
                    " driverName=%s driverInfo=%s device=%s\n",
            selected, applied ? "yes" : "no", s_driver_name, s_driver_info,
            s_device_name);
    nv2a_backend_register_with_present(&s_backend, vk_present);
    S.installed = 1;
    fprintf(stderr, "  [GPUVK] Vulkan back end selected (RECOMP_GPU=%s);"
                    " phase 1: stage-0 texture * diffuse, no combiners\n",
            e);
    return 1;
}

#endif /* __ANDROID__ */
