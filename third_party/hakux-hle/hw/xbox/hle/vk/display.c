/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle/vk/display.c), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. Transplant patches: v25 persistent readback
 * (hle_disp_read_front_into) + hle_disp_invalidate; v27 front reads
 * wait the slot's timeline value before copying (the slot reaches
 * FRONT before its blit is submitted, so an unwaited copy on the
 * same queue could run first and read stale/black contents) +
 * swap_no_blit counter; v29 presenter synchronisation
 * (hle_disp_wait_front with condvar broadcasts at every FRONT /
 * dropped / generation change, FRONT never regresses, superseded
 * slots freed when a newer want is recorded, dropped watermark).
 * Otherwise unmodified except this header. */
/*
 * hakuX HLE GPU — the display images (display.h): device-local RGBA8 images
 * the render thread writes at its swaps (top row first) and the window's
 * presenter (vk/swapchain.c) samples.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/back_int.h"

#define T (g_hvk.t)

enum { SLOT_FREE = 0, SLOT_PENDING, SLOT_READY, SLOT_FRONT };

typedef struct HleDispSlot {
    VkImage img;
    VkImageView view;
    VkDeviceMemory mem;
    int state;
    bool held;
    uint32_t swap_id;
    uint64_t value;
} HleDispSlot;

static struct {
    HleMutex lock;
    HleCond cond;
    HleMutex use;               /* hle_disp_use_begin/end */
    bool inited;
    uint32_t w, h, gen;
    HleDispSlot s[HLE_DISP_SLOTS];
    HleDispStats st;
    bool present_late;          /* hle_disp_present_late */
    uint32_t want;              /* ... the latest swap presented before it was written */
    uint32_t front_gen;         /* v29: gen the FRONT slot was promoted in */
} g_disp;

/* v29, under the lock: the FRONT slot's swap id, 0 when none in the
 * current generation (a held slot from before an invalidate/mode
 * change carries a restarted id space: it is not this session's
 * front, and comparing it against new targets would lie). */
static uint32_t front_swap_locked(void)
{
    if (g_disp.front_gen != g_disp.gen) {
        return 0;
    }
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (g_disp.s[i].state == SLOT_FRONT && g_disp.s[i].img) {
            return g_disp.s[i].swap_id;
        }
    }
    return 0;
}

/* v29, under the lock: swap_id will never reach FRONT. */
static void note_dropped_locked(uint32_t swap_id)
{
    if (swap_id > g_disp.st.dropped_up_to) {
        g_disp.st.dropped_up_to = swap_id;
    }
}

static void slot_free_vk(HleDispSlot *s)
{
    if (s->view) {
        T.vkDestroyImageView(g_hvk.dev, s->view, NULL);
    }
    if (s->img) {
        T.vkDestroyImage(g_hvk.dev, s->img, NULL);
    }
    if (s->mem) {
        T.vkFreeMemory(g_hvk.dev, s->mem, NULL);
    }
    memset(s, 0, sizeof(*s));
}

static bool slot_create(HleDispSlot *s, uint32_t w, uint32_t h)
{
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &s->img) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr;
    T.vkGetImageMemoryRequirements(g_hvk.dev, s->img, &mr);
    int mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (mt < 0) {
        mt = hle_vk_memtype(mr.memoryTypeBits, 0, 0);
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &s->mem) != VK_SUCCESS ||
        T.vkBindImageMemory(g_hvk.dev, s->img, s->mem, 0) != VK_SUCCESS) {
        return false;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    return T.vkCreateImageView(g_hvk.dev, &vci, NULL, &s->view) == VK_SUCCESS;
}

void hle_disp_setup(void)
{
    if (!g_disp.inited) {
        hle_mutex_init(&g_disp.lock);
        hle_cond_init(&g_disp.cond);
        hle_mutex_init(&g_disp.use);
        hle_smp_wmb();
        hle_atomic_set(&g_disp.inited, true);
    }
}

int hle_disp_init(uint32_t w, uint32_t h)
{
    hle_disp_setup();
    if (g_disp.w == w && g_disp.h == h && g_disp.s[0].img) {
        return 0;
    }
    /* the presenter's reads of the old images submitted (use), then done */
    hle_mutex_lock(&g_disp.use);
    hle_vk_queue_lock();
    const VkResult r = T.vkDeviceWaitIdle(g_hvk.dev);
    hle_vk_queue_unlock();
    hle_vk_check(r, "vkDeviceWaitIdle (display)");
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        slot_free_vk(&g_disp.s[i]);
    }
    g_disp.w = w;
    g_disp.h = h;
    g_disp.gen++;
    g_disp.want = 0;                    /* v29: ids restart with the mode */
    g_disp.st.dropped_up_to = 0;
    int ok = 0;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (!slot_create(&g_disp.s[i], w, h)) {
            hle_log("hakuX-hle-back", "display slot %d %ux%u failed", i, w, h);
            ok = -1;
        }
    }
    if (ok) {
        /* No partial display: with no slot image, begin_write returns -1 at
         * once and SWAP skips the blit (logged), instead of looping. */
        for (int i = 0; i < HLE_DISP_SLOTS; i++) {
            slot_free_vk(&g_disp.s[i]);
        }
        hle_log("hakuX-hle-back", "display disabled: slot creation failed");
    }
    hle_cond_broadcast(&g_disp.cond);   /* v29: wake front waiters (gen) */
    hle_mutex_unlock(&g_disp.lock);
    hle_mutex_unlock(&g_disp.use);
    hle_log("hakuX-hle-back", "display %ux%u gen %u (%d slots)", w, h, g_disp.gen, HLE_DISP_SLOTS);
    return ok;
}

void hle_disp_use_begin(void)
{
    hle_mutex_lock(&g_disp.use);
}

uint32_t hle_disp_gen(void)
{
    return g_disp.gen;
}

void hle_disp_use_end(void)
{
    hle_mutex_unlock(&g_disp.use);
}

void hle_disp_size(uint32_t *w, uint32_t *h)
{
    *w = g_disp.w;
    *h = g_disp.h;
}

VkImage hle_disp_image(int slot)
{
    return g_disp.s[slot].img;
}

/* Slot i (holding swap_id) becomes the front image; the front one before
 * and older frames not shown are let go. Under the lock.
 * v29: FRONT never regresses to an older swap in the same generation
 * (a late dispatch/present of a superseded swap must not bring the
 * old frame back); refused promotions join the dropped watermark.
 * Every FRONT change broadcasts, for hle_disp_wait_front. */
static bool to_front(int i, uint32_t swap_id)
{
    if (!hle_disp_front_may_promote(swap_id, front_swap_locked(),
                                    g_disp.front_gen == g_disp.gen)) {
        g_disp.st.regress_refused++;
        note_dropped_locked(swap_id);
        hle_cond_broadcast(&g_disp.cond);
        return false;
    }
    for (int j = 0; j < HLE_DISP_SLOTS; j++) {
        HleDispSlot *o = &g_disp.s[j];
        if (j != i && (o->state == SLOT_FRONT ||
                       (o->state != SLOT_FREE && o->swap_id < swap_id))) {
            if (o->state != SLOT_FRONT) {
                g_disp.st.dropped++;
                note_dropped_locked(o->swap_id);
            }
            o->state = SLOT_FREE;
        }
    }
    g_disp.s[i].state = SLOT_FRONT;
    g_disp.front_gen = g_disp.gen;
    g_disp.st.presented++;
    hle_hitch_frame(swap_id, HLE_FR_FRONT);
    hle_cond_broadcast(&g_disp.cond);   /* v29: FRONT moved */
    return true;
}

int hle_disp_begin_write(uint32_t swap_id, uint64_t value)
{
    static unsigned s_none;
    hle_mutex_lock(&g_disp.lock);
    int pick = -1;
    bool any = false;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        any |= g_disp.s[i].img != VK_NULL_HANDLE;
    }
    if (!any) {                       /* display disabled (init failed) */
        hle_mutex_unlock(&g_disp.lock);
        return -1;
    }
    /* bounded: ~300 ms, then give up on this frame rather than hang the
     * render thread (all slots held or in flight). The bounds are time: the
     * condition is signalled at every UI release (60 Hz) and present, and
     * counting wakeups dropped the next frame due on screen after two UI
     * frames, which the vblank then could not present (frames skipped,
     * runs of them under load). */
    int64_t t0 = g_get_monotonic_time();
    for (;;) {
        /* a free slot: one the presenter let go of is written after its
         * reads (the one queue orders them: the blit's barrier) */
        for (int i = 0; i < HLE_DISP_SLOTS && pick < 0; i++) {
            const HleDispSlot *s = &g_disp.s[i];
            if (s->img && s->state == SLOT_FREE && !s->held) {
                pick = i;
            }
        }
        int64_t waited = g_get_monotonic_time() - t0;
        if (pick >= 0 || waited >= 300000) {
            break;
        }
        if (waited >= 100000) {
            /* nothing presented for 100 ms (guest paused?): drop the oldest
             * unpresented frame instead of stalling the render thread */
            uint32_t oldest = UINT32_MAX;
            for (int i = 0; i < HLE_DISP_SLOTS; i++) {
                HleDispSlot *s = &g_disp.s[i];
                if ((s->state == SLOT_PENDING || s->state == SLOT_READY) && !s->held &&
                    s->swap_id < oldest) {
                    oldest = s->swap_id;
                    pick = i;
                }
            }
            if (pick >= 0) {
                g_disp.st.dropped++;
                break;
            }
        }
        g_disp.st.write_waits++;
        uint32_t pa = hle_hitch_enter(HLE_ACT_DISPLAY);
        hle_cond_timedwait(&g_disp.cond, &g_disp.lock, 50);
        hle_hitch_leave(pa);
    }
    if (pick >= 0) {
        HleDispSlot *s = &g_disp.s[pick];
        s->state = SLOT_PENDING;          /* reserved: nobody else picks it */
        s->swap_id = swap_id;
        hle_hitch_frame(swap_id, HLE_FR_WRITE);
        s->value = value;
        g_disp.st.written++;
        if (g_disp.front_gen == g_disp.gen &&
            swap_id < front_swap_locked()) {
            /* v29: dispatched after a newer swap already reached
             * FRONT (superseded while queued): its blit still lands
             * in the slot image (the caller records it now, on the
             * one queue, so a later reuse is ordered after it), but
             * the slot is free at once and FRONT does not regress. */
            s->state = SLOT_FREE;
            g_disp.st.dropped++;
            g_disp.st.regress_refused++;
            note_dropped_locked(swap_id);
            hle_cond_broadcast(&g_disp.cond);
        } else if (g_disp.present_late && swap_id <= g_disp.want) {
            to_front(pick, swap_id);      /* presented already */
        }
    } else if (s_none++ < 8) {
        hle_log("hakuX-hle-back", "display: no free slot for swap %u (frame skipped)",
                swap_id);
    }
    hle_mutex_unlock(&g_disp.lock);
    return pick;
}

void hle_disp_on_complete(uint64_t completed)
{
    if (!g_disp.inited) {
        return;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (g_disp.s[i].state == SLOT_PENDING && g_disp.s[i].value <= completed) {
            g_disp.s[i].state = SLOT_READY;
            hle_hitch_frame(g_disp.s[i].swap_id, HLE_FR_READY);
        }
    }
    hle_mutex_unlock(&g_disp.lock);
}

void hle_disp_present_late(bool on)
{
    hle_mutex_lock(&g_disp.lock);
    g_disp.present_late = on;
    g_disp.want = 0;
    hle_cond_broadcast(&g_disp.cond);   /* v29: wake front waiters */
    hle_mutex_unlock(&g_disp.lock);
}

bool hle_disp_present(uint32_t swap_id)
{
    bool found = false;
    if (!g_disp.inited) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    if (!hle_disp_front_may_promote(swap_id, front_swap_locked(),
                                    g_disp.front_gen == g_disp.gen)) {
        /* v29: an older swap presented after a newer FRONT (a late
         * scanout/flip): never bring the old frame back, and never
         * record it as want (begin_write would promote it). */
        g_disp.st.regress_refused++;
        note_dropped_locked(swap_id);
        hle_cond_broadcast(&g_disp.cond);
        hle_mutex_unlock(&g_disp.lock);
        return false;
    }
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        if (s->state != SLOT_FREE && s->swap_id == swap_id) {
            found = to_front(i, swap_id);
            break;
        }
    }
    if (!found && g_disp.present_late && swap_id > g_disp.want) {
        g_disp.want = swap_id;            /* applies when the frame is written */
        /* v29: older unpresented slots are superseded by this want;
         * freeing them now (unheld only; their blits, if any, are on
         * the one queue ahead of any reuse) keeps begin_write from
         * waiting on frames that will never be shown, and joins
         * them to the dropped watermark. */
        for (int i = 0; i < HLE_DISP_SLOTS; i++) {
            HleDispSlot *s = &g_disp.s[i];
            if ((s->state == SLOT_PENDING || s->state == SLOT_READY) &&
                !s->held && s->swap_id < swap_id) {
                s->state = SLOT_FREE;
                g_disp.st.dropped++;
                note_dropped_locked(s->swap_id);
            }
        }
    }
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
    return found;
}

bool hle_disp_acquire(HleDispFrame *f)
{
    bool found = false;
    uint32_t shown = 0;
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        if (s->state == SLOT_FRONT && s->img) {
            static uint32_t s_last_shown;
            if (s->swap_id != s_last_shown) {
                s_last_shown = s->swap_id;
                shown = s_last_shown;
            }
            s->held = true;
            *f = (HleDispFrame){ i, g_disp.gen, s->swap_id, g_disp.w, g_disp.h, s->value, s->img, s->view };
            found = true;
            break;
        }
    }
    hle_mutex_unlock(&g_disp.lock);
    if (shown) {
        hle_hitch_frame(shown, HLE_FR_SHOWN);   /* a new frame on screen */
    }
    return found;
}

static bool wait_front_value(const HleDispFrame *f); /* v27, below */

uint8_t *hle_disp_read_front(uint32_t *w, uint32_t *h)
{
    HleDispFrame f;
    if (!hle_vk_ready() || !hle_disp_acquire(&f)) {
        return NULL;
    }
    if (!wait_front_value(&f)) {        /* v27: same race as read_front_into */
        hle_disp_release(f.slot);
        return NULL;
    }
    const VkDeviceSize size = (VkDeviceSize)f.w * f.h * 4;
    uint8_t *out = NULL;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    hle_disp_use_begin();
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkMemoryRequirements mr = { 0 };
    int mt = -1;
    if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &buf) == VK_SUCCESS) {
        T.vkGetBufferMemoryRequirements(g_hvk.dev, buf, &mr);
        mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                    .queueFamilyIndex = g_hvk.qfam };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (mt >= 0 && T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &mem) == VK_SUCCESS &&
        T.vkBindBufferMemory(g_hvk.dev, buf, mem, 0) == VK_SUCCESS &&
        T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &pool) == VK_SUCCESS &&
        T.vkCreateFence(g_hvk.dev, &fci, NULL, &fence) == VK_SUCCESS) {
        VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .commandPool = pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                           .commandBufferCount = 1 };
        T.vkAllocateCommandBuffers(g_hvk.dev, &ai, &cb);
    }
    if (cb) {
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        T.vkBeginCommandBuffer(cb, &bi);
        hle_img_barrier(cb, f.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .imageExtent = { f.w, f.h, 1 } };
        T.vkCmdCopyImageToBuffer(cb, f.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &r);
        hle_img_barrier(cb, f.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        T.vkEndCommandBuffer(cb);
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                            .pCommandBuffers = &cb };
        hle_vk_queue_lock();
        VkResult r2 = T.vkQueueSubmit(g_hvk.queue, 1, &si, fence);
        hle_vk_queue_unlock();
        void *p = NULL;
        if (hle_vk_check(r2, "vkQueueSubmit (capture)") && T.vkWaitForFences(g_hvk.dev, 1, &fence, VK_TRUE, 2000000000ull) == VK_SUCCESS &&
            T.vkMapMemory(g_hvk.dev, mem, 0, size, 0, &p) == VK_SUCCESS) {
            out = g_malloc(size);
            memcpy(out, p, size);
            T.vkUnmapMemory(g_hvk.dev, mem);
            *w = f.w;
            *h = f.h;
        }
    }
    hle_disp_use_end();
    if (fence) {
        T.vkDestroyFence(g_hvk.dev, fence, NULL);
    }
    if (pool) {
        T.vkDestroyCommandPool(g_hvk.dev, pool, NULL);
    }
    if (buf) {
        T.vkDestroyBuffer(g_hvk.dev, buf, NULL);
    }
    if (mem) {
        T.vkFreeMemory(g_hvk.dev, mem, NULL);
    }
    hle_disp_release(f.slot);
    return out;
}

void hle_disp_release(int slot)
{
    hle_mutex_lock(&g_disp.lock);
    g_disp.s[slot].held = false;
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
}

HleDispStats hle_disp_stats(void)
{
    return g_disp.st;
}

void hle_disp_note_swap_no_blit(uint32_t swap_id)
{
    hle_mutex_lock(&g_disp.lock);
    g_disp.st.swap_no_blit++;
    note_dropped_locked(swap_id);       /* v29: wake its waiter at once */
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
}

/* v29: see display.h. Broadcasts come from to_front (FRONT moved),
 * note_swap_no_blit / superseded frees / regression refusals
 * (dropped watermark), and invalidate/init/present_late (generation).
 * The timeline value is polled at most every 2 ms while waiting: its
 * completion has no condvar, and it only proves DROPPED. */
int hle_disp_wait_front(uint32_t target, uint64_t value, int timeout_ms,
                        uint32_t *front_out)
{
    if (front_out) {
        *front_out = 0;
    }
    if (!hle_atomic_load_acquire(&g_disp.inited) || !target) {
        return HLE_DISP_WAIT_GEN;
    }
    const int64_t t0 = g_get_monotonic_time();
    hle_mutex_lock(&g_disp.lock);
    const uint32_t gen0 = g_disp.gen;
    int verdict;
    for (;;) {
        const uint32_t front = front_swap_locked();
        const int value_done = value && value <= hle_tl_completed();
        verdict = hle_disp_wait_verdict(target, front,
                                        g_disp.st.dropped_up_to,
                                        g_disp.gen != gen0, value_done);
        if (front_out) {
            *front_out = front;
        }
        if (verdict >= 0) {
            break;
        }
        const int64_t waited_us = g_get_monotonic_time() - t0;
        const int64_t budget_us = (int64_t)timeout_ms * 1000;
        if (waited_us >= budget_us) {
            verdict = HLE_DISP_WAIT_TIMEOUT;
            break;
        }
        int slice_ms = (int)((budget_us - waited_us + 999) / 1000);
        if (value && slice_ms > 2) {
            slice_ms = 2;               /* poll the timeline value */
        }
        hle_cond_timedwait(&g_disp.cond, &g_disp.lock, slice_ms);
    }
    hle_mutex_unlock(&g_disp.lock);
    return verdict;
}

/* v27: the front slot can be promoted before its blit is submitted
 * (begin_write present_late path, hle_disp_present on a PENDING slot),
 * and acquire does not check the value -- so a copy submitted now
 * could execute before the blit and read the slot's old contents
 * (the v26 dark flickering frames: geometry present, HUD/weapon/
 * lighting missing, brightness alternating). Wait the slot's
 * timeline value (signalled by the submit that carries the blit)
 * before copying. Timeout: false, the presenter keeps its previous
 * frame; counted either way. */
static bool wait_front_value(const HleDispFrame *f)
{
    VkSemaphore sem;
    VkResult r;
    if (!f->value) {
        /* v30 fail-closed: a promoted slot with no timeline value has
         * no proof its blit was submitted; keep the previous frame
         * instead of copying whatever the slot holds. */
        hle_mutex_lock(&g_disp.lock);
        g_disp.st.front_wait_timeout++;
        hle_mutex_unlock(&g_disp.lock);
        return false;
    }
    if (f->value <= hle_tl_completed()) {
        return true;
    }
    hle_mutex_lock(&g_disp.lock);
    g_disp.st.front_wait++;
    hle_mutex_unlock(&g_disp.lock);
    sem = hle_tl_sem();
    if (!sem) {
        return false;                   /* v30 fail-closed, as above */
    }
    r = hle_tl_sem_wait(sem, f->value, 100 * 1000 * 1000ull);
    if (r == VK_SUCCESS) {
        return true;
    }
    hle_mutex_lock(&g_disp.lock);
    g_disp.st.front_wait_timeout++;
    hle_mutex_unlock(&g_disp.lock);
    hle_log("hakuX-hle-back", "display front wait timeout 100 ms "
            "(swap %u value %llu completed %llu, %llu timeouts); "
            "keeping previous frame", f->swap_id,
            (unsigned long long)f->value,
            (unsigned long long)hle_tl_completed(),
            (unsigned long long)g_disp.st.front_wait_timeout);
    return false;
}

/* The ramp, written by the render thread alone and read by the consumer: a
 * sequence count, odd while a ramp is being written. */
static struct {
    uint8_t rgb[3][256];
    bool identity;
    uint32_t seq;
    bool by_consumer;
} g_gamma = { .identity = true };

void hle_disp_gamma_by_consumer(bool on)
{
    hle_atomic_set(&g_gamma.by_consumer, on);
}

bool hle_disp_gamma_consumer(void)
{
    return hle_atomic_read(&g_gamma.by_consumer);
}

void hle_disp_set_gamma(const uint8_t rgb[3][256], bool identity)
{
    if (identity && g_gamma.identity) {
        return;
    }
    hle_atomic_set(&g_gamma.seq, g_gamma.seq + 1);
    hle_smp_wmb();
    memcpy(g_gamma.rgb, rgb, sizeof(g_gamma.rgb));
    g_gamma.identity = identity;
    hle_smp_wmb();
    hle_atomic_set(&g_gamma.seq, g_gamma.seq + 1);
}

uint32_t hle_disp_gamma_seq(void)
{
    return hle_atomic_load_acquire(&g_gamma.seq);
}

bool hle_disp_front(uint32_t *gen, uint32_t *swap_id)
{
    bool found = false;
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS && !found; i++) {
        const HleDispSlot *s = &g_disp.s[i];
        if (s->state == SLOT_FRONT && s->img) {
            *gen = g_disp.gen;
            *swap_id = s->swap_id;
            found = true;
        }
    }
    hle_mutex_unlock(&g_disp.lock);
    return found;
}

bool hle_disp_gamma(uint8_t rgb[3][256], bool *identity, uint32_t *gen)
{
    const uint32_t s0 = hle_atomic_load_acquire(&g_gamma.seq);
    if ((s0 & 1) || s0 == *gen) {
        return false;                   /* being written, or unchanged */
    }
    memcpy(rgb, g_gamma.rgb, sizeof(g_gamma.rgb));
    *identity = g_gamma.identity;
    hle_smp_rmb();
    if (hle_atomic_read(&g_gamma.seq) != s0) {
        return false;                   /* rewritten meanwhile: next time */
    }
    *gen = s0;
    return true;
}

/* ---- XRecomp lean presenter (v25; see display.h) ------------------------- */

static struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    uint8_t *map;
    VkDeviceSize cap;
    uint64_t reads, timeouts, recreates;
} g_rb;

static void rb_destroy(void)
{
    if (g_rb.map) {
        T.vkUnmapMemory(g_hvk.dev, g_rb.mem);
    }
    if (g_rb.fence) {
        T.vkDestroyFence(g_hvk.dev, g_rb.fence, NULL);
    }
    if (g_rb.pool) {
        T.vkDestroyCommandPool(g_hvk.dev, g_rb.pool, NULL);
    }
    if (g_rb.buf) {
        T.vkDestroyBuffer(g_hvk.dev, g_rb.buf, NULL);
    }
    if (g_rb.mem) {
        T.vkFreeMemory(g_hvk.dev, g_rb.mem, NULL);
    }
    memset(&g_rb, 0, sizeof(g_rb));
}

static bool rb_ensure(VkDeviceSize size)
{
    if (g_rb.buf && g_rb.cap >= size) {
        return true;
    }
    rb_destroy();
    g_rb.recreates++;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkMemoryRequirements mr = { 0 };
    int mt = -1;
    if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_rb.buf) == VK_SUCCESS) {
        T.vkGetBufferMemoryRequirements(g_hvk.dev, g_rb.buf, &mr);
        mt = hle_vk_memtype(mr.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size,
                                 .memoryTypeIndex = (uint32_t)mt };
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = g_hvk.qfam };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    bool ok = mt >= 0 &&
        T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_rb.mem) == VK_SUCCESS &&
        T.vkBindBufferMemory(g_hvk.dev, g_rb.buf, g_rb.mem, 0) == VK_SUCCESS &&
        T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &g_rb.pool) == VK_SUCCESS &&
        T.vkCreateFence(g_hvk.dev, &fci, NULL, &g_rb.fence) == VK_SUCCESS;
    if (ok) {
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_rb.pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1 };
        ok = T.vkAllocateCommandBuffers(g_hvk.dev, &ai, &g_rb.cb) == VK_SUCCESS &&
             T.vkMapMemory(g_hvk.dev, g_rb.mem, 0, size, 0,
                           (void **)&g_rb.map) == VK_SUCCESS;
    }
    if (!ok) {
        hle_log("hakuX-hle-back", "display readback setup failed (%llu bytes)",
                (unsigned long long)size);
        rb_destroy();
        return false;
    }
    g_rb.cap = size;
    return true;
}

bool hle_disp_read_front_into(uint8_t *dst, uint32_t dst_pitch,
                              uint32_t *w, uint32_t *h, uint32_t *swap_id)
{
    HleDispFrame f;
    if (swap_id) {
        *swap_id = 0;
    }
    if (!dst || !hle_vk_ready() || !hle_disp_acquire(&f)) {
        return false;
    }
    if (!wait_front_value(&f)) {        /* v27: blit not landed yet */
        hle_disp_release(f.slot);
        return false;
    }
    const VkDeviceSize size = (VkDeviceSize)f.w * f.h * 4;
    bool ok = false;
    hle_disp_use_begin();
    if (rb_ensure(size)) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        T.vkResetCommandBuffer(g_rb.cb, 0);
        T.vkBeginCommandBuffer(g_rb.cb, &bi);
        hle_img_barrier(g_rb.cb, f.img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .imageExtent = { f.w, f.h, 1 } };
        T.vkCmdCopyImageToBuffer(g_rb.cb, f.img,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 g_rb.buf, 1, &r);
        hle_img_barrier(g_rb.cb, f.img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        T.vkEndCommandBuffer(g_rb.cb);
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                            .commandBufferCount = 1,
                            .pCommandBuffers = &g_rb.cb };
        hle_vk_queue_lock();
        VkResult r2 = T.vkQueueSubmit(g_hvk.queue, 1, &si, g_rb.fence);
        hle_vk_queue_unlock();
        if (hle_vk_check(r2, "vkQueueSubmit (readback)")) {
            VkResult wr = T.vkWaitForFences(g_hvk.dev, 1, &g_rb.fence,
                                            VK_TRUE, 250000000ull);
            if (wr == VK_TIMEOUT) {
                g_rb.timeouts++;
                hle_log("hakuX-hle-back", "display readback fence timeout "
                        "250 ms (swap %u, %llu timeouts); waiting it out",
                        f.swap_id, (unsigned long long)g_rb.timeouts);
                wr = T.vkWaitForFences(g_hvk.dev, 1, &g_rb.fence,
                                       VK_TRUE, 2000000000ull);
            }
            if (wr == VK_SUCCESS) {
                T.vkResetFences(g_hvk.dev, 1, &g_rb.fence);
                for (uint32_t y = 0; y < f.h; y++) {
                    memcpy(dst + (size_t)y * dst_pitch,
                           g_rb.map + (size_t)y * f.w * 4, (size_t)f.w * 4);
                }
                *w = f.w;
                *h = f.h;
                if (swap_id) {
                    *swap_id = f.swap_id;
                }
                g_rb.reads++;
                ok = true;
            }
        }
    }
    hle_disp_use_end();
    hle_disp_release(f.slot);
    return ok;
}

void hle_disp_invalidate(void)
{
    if (!g_disp.inited) {
        return;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (g_disp.s[i].state == SLOT_FRONT && !g_disp.s[i].held) {
            g_disp.s[i].state = SLOT_FREE;
        }
    }
    g_disp.want = 0;
    g_disp.st.dropped_up_to = 0;        /* v29: swap ids restart */
    g_disp.gen++;
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
}
