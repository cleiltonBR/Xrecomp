/*
 * host.h implementation, XRecomp side (hakuX transplant; interface
 * vendored at third_party/hakux-hle/hw/xbox/hle/host.h, cleiltonBR/
 * hakuX a6183db, GPL-3.0-or-later).
 *
 * v25 draws. The host is real where the executor can back it:
 *  - the Vulkan loader is nv2a_vk.c's shared open (the selected
 *    Turnip driver's GIPA, opened once), never a private dlopen of
 *    libvulkan.so that would silently lose the custom driver;
 *  - vblank is the kernel's real count (xbox_VblankCount);
 *  - the base path is per title (RECOMP_SAVE_DIR/hakux/, created),
 *    so shader caches persist per game across app updates;
 *  - guest memory: two storages name one PA here (RAM at VA=PA, the
 *    contiguous window at VA=0x80000000+PA), where hakuX has one
 *    64 MiB UMA. The resolver below picks per address -- RAM-named
 *    heap page, then allocated contiguous page, then the executor's
 *    own dma_resolve -- and hands out pointers into two fresh host
 *    views (xbox_HostMemoryAliases) outside the guest reservation,
 *    probed to alias the guest bytes. No valid alias (anonymous-
 *    contiguous fallback, devkit RAM): prepare refuses and the
 *    transplant does not draw. Called only from the memory-ready
 *    decision (v26); before the layout exists the aliases answer
 *    NOT READY and no decision is taken on them.
 *  - write tracking WITHOUT page protection (protecting pages the
 *    guest and host share would EFAULT host syscalls and the SMC
 *    chain; that phase is not this one): a 4 KiB page hash table
 *    (XXH3, the vendored pin) with an epoch cache. dirty/open answer
 *    by hash (a landed page adopted clean reads clean, so a GPU
 *    landing is never mistaken for a guest write); test_and_clear rehashes pages
 *    not yet checked this epoch and reports changed bytes/storage;
 *    the epoch advances at flips and fence drains, so a guest write
 *    is seen by the next frame/fence at the latest. set_dirty
 *    invalidates snapshots; landed ADOPTS the landed bytes as the
 *    clean snapshot (v28: invalidating made every writeback landing
 *    read as a guest write, so rt_cpu_sync uploaded guest memory over
 *    the GPU image once a frame -- the dark incomplete frames when
 *    that memory had not landed the finished frame yet). Both bump
 *    the barrier write counts (hle_mem_host_wrote); only set_dirty
 *    unguards. rearm forces a
 *    recheck without adopting the bytes. noaccess is a counted
 *    shadow: no fault is armed, so a guest read of a guarded target
 *    before its landing can still see stale bytes -- mitigated by
 *    the decoder drain + hle_pbd_fence at every executor fence
 *    (semaphore/flip/report), named here rather than hidden.
 *  - GPU registers: reads come from the real aperture
 *    (xbox_Nv2aRegPtr, PRAMIN/RAMHT included -- without them
 *    SET_OBJECT never resolves class 0x97); vendor writes go to a
 *    shadow only (allowlist, filtered counted), never the real file
 *    the executor and guest own (KickOff latch 0x400B10 included).
 *
 * Still named TODO: IRQ line merge (counted), guest hold/pacing.
 */
#include "../../third_party/hakux-hle/hw/xbox/hle/host.h"
#include "../../third_party/hakux-hle/hw/xbox/hle/mem/barrier.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>               /* v32: perf counters */

#include "nv2a_hakux.h"
#include "nv2a_vk.h"
#include "platform/host_cpus.h"  /* v32: renderer threads off the guest cores */

#if defined(XBOXRECOMP_HAKUX_CORE)
#define XXH_INLINE_ALL
#include "xxhash.h"             /* pinned 0.8.3 (hakux_deps.cmake) */
#else
/* No core in this binary: the hash table is never consulted by a
 * drawing renderer, but the host still links. FNV-1a stand-in. */
static uint64_t XXH3_64bits(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern uint32_t xbox_VblankCount(void);
extern uint32_t xbox_ContiguousAllocatedBytes(void);
extern const volatile uint8_t *xbox_ContiguousPageMap(void);
extern int xbox_PhysRamNamedAt(uint32_t pa);
extern int xbox_HostMemoryAliases(void **ram_host, void **contig_host);
extern volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);
extern uint32_t nv2a_dma_resolve_va(uint32_t offset);
extern size_t g_xbox_total_ram;

#define GUEST_RAM_BYTES (64u * 1024u * 1024u)
#define CONTIG_BASE 0x80000000u
#define PAGE_BYTES 4096u
#define RAM_PAGES (GUEST_RAM_BYTES / PAGE_BYTES)

/* ---- guest CPU: native recompiled code has no guest registers/JIT ---- */
HleCpu *hle_host_cpu(void) { return NULL; }     /* diagnostics only */
void hle_host_kick(void) { }                    /* no JIT to kick */
void hle_host_guest_hold(bool on) { (void)on; } /* TODO: pacing phase */
void hle_host_code_changed(void) { }            /* core/probe not vendored */
unsigned hle_host_code_flushes(void) { return 0; }

/* ---- the two storages and the resolver --------------------------------- */

static uint8_t *s_ram_host, *s_contig_host;
static int s_drawing;
static uint64_t s_resolve_named, s_resolve_contig, s_resolve_dma,
                s_resolve_refused;

int nv2a_hakux_host_prepare(void **ram_host, void **contig_host,
                            const char **reason)
{
    void *ram = NULL, *contig = NULL;
    if (g_xbox_total_ram != GUEST_RAM_BYTES) {
        *reason = "total-ram-not-64MiB";
        return 0;
    }
    {
        int aliases = xbox_HostMemoryAliases(&ram, &contig);
        if (aliases < 0) {
            /* v26: layout not built. The decision is deferred until
             * memory-ready, so reaching here is a construction bug,
             * named as such -- never the v25 silent fallback. */
            *reason = "memory-not-ready";
            return 0;
        }
        if (!aliases || !ram || !contig) {
            *reason = "host-aliases-refused";
            return 0;
        }
    }
    s_ram_host = (uint8_t *)ram;
    s_contig_host = (uint8_t *)contig;
    *ram_host = ram;
    *contig_host = contig;
    fprintf(stderr, "  [GPUHAKUX] guest memory: ram_host=%p contig_host=%p"
                    " (two host views; resolver named>contig>dma_resolve)\n",
            ram, contig);
    return 1;
}

void nv2a_hakux_host_set_drawing(int on) { s_drawing = on; }

static int storage_of(uint32_t pa)
{
    const volatile uint8_t *map;
    int named, contig_page;
    uint32_t dma_va = 0;
    named = xbox_PhysRamNamedAt(pa);
    map = xbox_ContiguousPageMap();
    contig_page = map && map[pa / PAGE_BYTES] != 0;
    if (!named && !contig_page)
        dma_va = nv2a_dma_resolve_va(pa);
    if (named)
        s_resolve_named++;
    else if (contig_page)
        s_resolve_contig++;
    else
        s_resolve_dma++;
    return nv2a_hakux_storage_choice(named, contig_page, dma_va);
}

static uint8_t *storage_base(int storage)
{
    return storage == NV2A_HAKUX_STORE_CONTIG ? s_contig_host : s_ram_host;
}

/* guestmem.c's resolver (weak there): PA -> host pointer in the
 * storage that PA names, or NULL outside 64 MiB / before prepare. */
uint8_t *nv2a_hakux_pa_ptr(uint32_t pa, uint32_t n)
{
    uint8_t *base;
    pa &= 0x0FFFFFFFu;
    if (pa >= GUEST_RAM_BYTES || (uint64_t)pa + n > GUEST_RAM_BYTES) {
        s_resolve_refused++;
        return NULL;
    }
    base = storage_base(storage_of(pa));
    if (!base) {
        s_resolve_refused++;
        return NULL;
    }
    return base + pa;
}

/* ---- write tracking: page hashes, no page protection -------------------- */

typedef struct {
    uint64_t hash;
    uint32_t epoch;             /* epoch of the last test_and_clear */
    uint32_t gen;               /* v27: bumped on touch/invalidate */
    uint8_t storage;
    uint8_t valid;
} PageSnap;
static PageSnap s_pages[RAM_PAGES];
static pthread_mutex_t s_pages_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t s_epoch = 1;
static uint8_t s_shadow_noaccess[RAM_PAGES / 8];
static uint64_t s_notify_set_dirty, s_notify_landed, s_notify_va_store,
                s_notify_rearm, s_notify_noaccess, s_query_dirty,
                s_query_test_clear, s_hash_pages, s_hash_cached,
                s_hash_changed, s_invalidations, s_landed_adopted_pages,
                s_landed_edge_pages;   /* v30 */

void nv2a_hakux_host_epoch_advance(int why)
{
    (void)why;
    __atomic_add_fetch(&s_epoch, 1, __ATOMIC_ACQ_REL);
}

/* Pages [pa, pa+len) (PA space): mode 0 invalidate snapshot,
 * 1 force recheck (rearm: keep hash, stale the epoch). */
static void pages_touch(uint32_t pa, uint32_t len, int mode)
{
    uint32_t first, last, p;
    pa &= 0x0FFFFFFFu;
    if (pa >= GUEST_RAM_BYTES || !len)
        return;
    if (len > GUEST_RAM_BYTES - pa)
        len = GUEST_RAM_BYTES - pa;
    first = pa / PAGE_BYTES;
    last = (pa + len - 1) / PAGE_BYTES;
    pthread_mutex_lock(&s_pages_mu);
    for (p = first; p <= last; p++) {
        s_pages[p].gen++;       /* v27: in-flight hash must not adopt */
        if (mode == 0)
            s_pages[p].valid = 0;
        else
            s_pages[p].epoch = 0;
    }
    pthread_mutex_unlock(&s_pages_mu);
}

void nv2a_hakux_host_invalidate_all(int why)
{
    unsigned i;
    (void)why;
    pthread_mutex_lock(&s_pages_mu);
    for (i = 0; i < RAM_PAGES; i++) {   /* v27: keep gen monotonic */
        uint32_t gen = s_pages[i].gen + 1;
        memset(&s_pages[i], 0, sizeof s_pages[i]);
        s_pages[i].gen = gen;
    }
    pthread_mutex_unlock(&s_pages_mu);
    nv2a_hakux_host_epoch_advance(why);
    s_invalidations++;
}

/* Contiguous alloc/claim/free (weak hook): the bytes' meaning changed. */
void nv2a_hakux_mem_invalidated(uint32_t pa, uint32_t len, int why)
{
    pages_touch(pa, len, 0);
    s_invalidations++;
    if (s_drawing) {
        hle_mem_host_wrote(pa & 0x0FFFFFFFu, len);
        if (why == 3)
            hle_barrier_freed(pa & 0x0FFFFFFFu, len);
    }
}

static int va_is_guest_ram(uint32_t va, size_t len)
{
    if (va < GUEST_RAM_BYTES)
        return len <= GUEST_RAM_BYTES - va;
    if (va >= CONTIG_BASE && va < CONTIG_BASE + GUEST_RAM_BYTES)
        return len <= CONTIG_BASE + GUEST_RAM_BYTES - va;
    return 0;
}

int hle_va_rw(uint32_t va, void *buf, size_t len, bool write)
{
    static int said;
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    if (!mem || !va_is_guest_ram(va, len)) {
        if (!said) {
            said = 1;
            fprintf(stderr, "  [GPUHAKUX] hle_va_rw %s va=0x%08x len=%zu"
                            " refused: outside guest RAM/contiguous"
                            " window (no silent physical wrap)\n",
                    write ? "write" : "read", va, len);
        }
        return -1;
    }
    if (write) {
        memcpy(mem + va, buf, len);
        pages_touch(va & (GUEST_RAM_BYTES - 1), (uint32_t)len, 0);
        if (s_drawing)
            hle_mem_host_wrote(va & (GUEST_RAM_BYTES - 1), (uint32_t)len);
    } else {
        memcpy(buf, mem + va, len);
    }
    return 0;
}

void hle_va_store(uint32_t va, uint32_t len)
{
    s_notify_va_store++;
    if (va_is_guest_ram(va, len)) {
        pages_touch(va & (GUEST_RAM_BYTES - 1), len, 0);
        if (s_drawing)
            hle_mem_host_wrote(va & (GUEST_RAM_BYTES - 1), len);
    }
}

/* dirty: by hash (v28). Always-true defeated pbdraw's edge logic
 * (edge_dirty gates the edge-hash compare): a page whose bytes still
 * match its snapshot -- in particular one a landing just adopted --
 * is clean, so a GPU landing never reads as a guest write. No
 * snapshot: dirty. The hash is not adopted here (test_and_clear owns
 * adoption); a guest write after this check is still seen by the
 * edge-hash compare it gates, and by the next test_and_clear. */
/* v31 landing exclusion (see host.h): held across a landing's
 * memcpy into guest RAM + snapshot adoption; hash tests wait. */
static pthread_mutex_t s_land_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t s_land_waits;
/* v32 perf: where the decoder's time goes, in the 10 s log --
 * hash_ns: XXH3 page hashing (dirty + test_and_clear + landed
 * adoption); land_hold_ns: a landing holding the exclusion lock
 * (memcpy + adoption, the decoder's hash tests wait it out);
 * land_wait_ns: hash tests actually waiting for a landing. */
static uint64_t s_perf_hash_ns, s_perf_land_hold_ns, s_perf_land_wait_ns;
static uint64_t perf_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static _Thread_local uint64_t s_land_t0;
void hle_host_mem_land_lock(void)
{
    pthread_mutex_lock(&s_land_mu);
    s_land_t0 = perf_now_ns();
}
void hle_host_mem_land_unlock(void)
{
    if (s_land_t0) {
        __atomic_add_fetch(&s_perf_land_hold_ns,
                           perf_now_ns() - s_land_t0, __ATOMIC_RELAXED);
        s_land_t0 = 0;
    }
    pthread_mutex_unlock(&s_land_mu);
}

/* v32: renderer threads on every allowed core (host.h). The guest
 * and executor keep the fast cores; the decoder/render/timeline/
 * pipeline threads stop queueing behind them on a 2-prime phone. */
uint64_t hle_host_thread_widen(void)
{
    const char *e = getenv("RECOMP_HAKUX_WIDE_CORES");
    if (e && e[0] == '0' && !e[1])
        return 0;
    return recomp_host_cpus_widen();
}
static bool hle_host_mem_dirty_locked(uint32_t pa);
static bool hle_host_mem_test_and_clear_locked(uint32_t pa, uint32_t len);
static void land_test_lock(void)
{
    if (pthread_mutex_trylock(&s_land_mu) != 0) {
        uint64_t t0 = perf_now_ns();
        s_land_waits++;         /* a landing was in flight */
        pthread_mutex_lock(&s_land_mu);
        __atomic_add_fetch(&s_perf_land_wait_ns,
                           perf_now_ns() - t0, __ATOMIC_RELAXED);
    }
}

bool hle_host_mem_dirty(uint32_t pa)
{
    bool r;
    land_test_lock();
    r = hle_host_mem_dirty_locked(pa);
    pthread_mutex_unlock(&s_land_mu);
    return r;
}
static bool hle_host_mem_dirty_locked(uint32_t pa)
{
    uint32_t page;
    PageSnap snap;
    int storage;
    uint64_t hash;
    s_query_dirty++;
    pa &= 0x0FFFFFFFu;
    if (pa >= GUEST_RAM_BYTES || !s_ram_host || !s_contig_host)
        return true;
    page = pa / PAGE_BYTES;
    pthread_mutex_lock(&s_pages_mu);
    snap = s_pages[page];
    pthread_mutex_unlock(&s_pages_mu);
    if (!snap.valid)
        return true;
    /* v33: same epoch cache test_and_clear already trusts -- a page
     * proven clean this epoch is clean, no rehash. dirty() used to
     * hash the whole page on every query (1,719/flip in the v32 log,
     * inside the decoder's 7.3 ms/flip of hashing). */
    if (snap.epoch == __atomic_load_n(&s_epoch, __ATOMIC_ACQUIRE)) {
        s_hash_cached++;
        return false;
    }
    storage = storage_of(page * PAGE_BYTES);
    {
        uint64_t t0 = perf_now_ns();
        hash = XXH3_64bits(storage_base(storage)
                           + (size_t)page * PAGE_BYTES, PAGE_BYTES);
        __atomic_add_fetch(&s_perf_hash_ns, perf_now_ns() - t0,
                           __ATOMIC_RELAXED);
    }
    return nv2a_hakux_page_changed(snap.valid, snap.hash, snap.storage,
                                   hash, storage) != 0;
}
bool hle_host_mem_open(uint32_t pa) { (void)pa; return true; }

bool hle_host_mem_test_and_clear(uint32_t pa, uint32_t len)
{
    /* v32: release the landing lock between 128-page chunks. The
     * atomicity the v31 invariant needs is per page tested against
     * a landing; a landing that completes between chunks is adopted
     * clean and the next chunk reads it clean -- a half-landed
     * framebuffer is still never hashed. Holding the lock across a
     * whole 1024-page chunk serialised decoder hash against the
     * landing watcher in multi-MB blocks. */
    bool r = false;
    while (len) {
        uint32_t n = len > 128u * PAGE_BYTES ? 128u * PAGE_BYTES : len;
        land_test_lock();
        if (hle_host_mem_test_and_clear_locked(pa, n))
            r = true;
        pthread_mutex_unlock(&s_land_mu);
        pa += n;
        len -= n;
    }
    return r;
}
static bool hle_host_mem_test_and_clear_locked(uint32_t pa, uint32_t len)
{
    /* v27: two locks per chunk of pages, not two per page (~1950
     * pages/frame in the v26 log). Snapshot the chunk under the lock,
     * hash outside it, adopt under the lock only if the page's gen
     * is unchanged -- a touch/invalidate meanwhile means the bytes'
     * meaning changed under the hash, so report changed and do not
     * adopt (the next call rehashes). Epoch/dirty/open semantics
     * unchanged: epoch still advances only at flip/fence. Storage is
     * still resolved per page (storage_of): caching it in the snap
     * was judged unsafe without proof the named/contiguous mapping
     * cannot change under a valid snapshot. */
    enum { CHUNK = 1024 };
    struct {
        uint64_t hash, old_hash;
        uint32_t gen;
        uint8_t storage, old_storage, old_valid, need;
    } snap[CHUNK];
    uint32_t first, last, epoch;
    int changed = 0;
    s_query_test_clear++;
    pa &= 0x0FFFFFFFu;
    if (pa >= GUEST_RAM_BYTES || !len)
        return true;                    /* unknown: written */
    if (!s_ram_host || !s_contig_host)
        return true;                    /* not prepared: conservative */
    if (len > GUEST_RAM_BYTES - pa)
        len = GUEST_RAM_BYTES - pa;
    first = pa / PAGE_BYTES;
    last = (pa + len - 1) / PAGE_BYTES;
    epoch = __atomic_load_n(&s_epoch, __ATOMIC_ACQUIRE);
    while (first <= last) {
        uint32_t n = last - first + 1, k;
        if (n > CHUNK)
            n = CHUNK;
        pthread_mutex_lock(&s_pages_mu);
        for (k = 0; k < n; k++) {
            const PageSnap *sp = &s_pages[first + k];
            snap[k].old_hash = sp->hash;
            snap[k].old_storage = sp->storage;
            snap[k].old_valid = sp->valid;
            snap[k].gen = sp->gen;
            snap[k].need = !(sp->valid && sp->epoch == epoch);
            if (!snap[k].need)
                s_hash_cached++;
        }
        pthread_mutex_unlock(&s_pages_mu);
        {
            uint64_t t0 = perf_now_ns();
            for (k = 0; k < n; k++) {
                uint32_t p;
                if (!snap[k].need)
                    continue;
                p = first + k;
                snap[k].storage = (uint8_t)storage_of(p * PAGE_BYTES);
                snap[k].hash = XXH3_64bits(
                    storage_base(snap[k].storage)
                    + (size_t)p * PAGE_BYTES, PAGE_BYTES);
                s_hash_pages++;
            }
            __atomic_add_fetch(&s_perf_hash_ns, perf_now_ns() - t0,
                               __ATOMIC_RELAXED);
        }
        pthread_mutex_lock(&s_pages_mu);
        for (k = 0; k < n; k++) {
            PageSnap *sp;
            if (!snap[k].need)
                continue;
            sp = &s_pages[first + k];
            if (sp->gen != snap[k].gen) {
                changed = 1;    /* touched mid-hash: do not adopt */
                s_hash_changed++;
                continue;
            }
            if (nv2a_hakux_page_changed(snap[k].old_valid,
                                        snap[k].old_hash,
                                        snap[k].old_storage,
                                        snap[k].hash, snap[k].storage)) {
                changed = 1;
                s_hash_changed++;
            }
            sp->hash = snap[k].hash;
            sp->storage = snap[k].storage;
            sp->valid = 1;
            sp->epoch = epoch;
        }
        pthread_mutex_unlock(&s_pages_mu);
        first += n;
    }
    return changed != 0;
}

void hle_host_mem_set_dirty(uint32_t pa, uint32_t len)
{
    s_notify_set_dirty++;
    pages_touch(pa, len, 0);
    if (s_drawing) {
        hle_mem_host_wrote(pa & 0x0FFFFFFFu, len);
        hle_barrier_unguard_range(pa & 0x0FFFFFFFu, len);
    }
}
void hle_host_mem_landed(uint32_t pa, uint32_t len)
{
    /* v28: adopt the landed bytes as the clean snapshot instead of
     * invalidating. Invalidating made the next test_and_clear report
     * the landing itself as a guest write, so rt_cpu_sync uploaded
     * guest memory over the GPU's finished image once a frame (the
     * writeback->landing->upload loop; dark incomplete frames when
     * the memory had not landed the finished frame yet). Adopted
     * pages keep epoch 0, so the next test rehashes and a real guest
     * write after the landing is still seen. v30: partial edge pages
     * are adopted too -- the snapshot is a write-detection baseline,
     * not a claim about whose bytes they are, and invalidating them
     * made every landing read as a guest write on its edge pages,
     * feeding the residual rt_up sync uploads (~0.5/s in v29) that
     * put guest memory back over the GPU's image. A guest write to
     * the edge page after the landing still moves the hash and is
     * seen. Guard kept, as host.h says: only set_dirty unguards. */
    uint32_t first, last;
    s_notify_landed++;
    pa &= 0x0FFFFFFFu;
    if (pa < GUEST_RAM_BYTES && len && s_ram_host && s_contig_host) {
        /* v32: chunked like test_and_clear -- two s_pages_mu locks
         * per chunk, not two per page. A landing adopts ~300 pages
         * a frame, all of it under the v31 land lock the decoder's
         * hash tests wait out, so the 600 mutex round-trips were
         * decoder stall. Same gen semantics per page. */
        enum { CHUNK = 1024 };
        struct { uint64_t hash; uint32_t gen; uint8_t storage; }
            snap[CHUNK];
        if (len > GUEST_RAM_BYTES - pa)
            len = GUEST_RAM_BYTES - pa;
        first = pa / PAGE_BYTES;
        last = (pa + len - 1) / PAGE_BYTES;
        while (first <= last) {
            uint32_t n = last - first + 1, k;
            uint64_t t0;
            if (n > CHUNK)
                n = CHUNK;
            pthread_mutex_lock(&s_pages_mu);
            for (k = 0; k < n; k++)
                snap[k].gen = s_pages[first + k].gen;
            pthread_mutex_unlock(&s_pages_mu);
            t0 = perf_now_ns();
            for (k = 0; k < n; k++) {
                uint32_t p = first + k;
                if (p * PAGE_BYTES < pa
                        || (uint64_t)(p + 1) * PAGE_BYTES
                               > (uint64_t)pa + len)
                    s_landed_edge_pages++;  /* v30: adopted, counted */
                snap[k].storage = (uint8_t)storage_of(p * PAGE_BYTES);
                snap[k].hash = XXH3_64bits(
                    storage_base(snap[k].storage)
                    + (size_t)p * PAGE_BYTES, PAGE_BYTES);
            }
            __atomic_add_fetch(&s_perf_hash_ns, perf_now_ns() - t0,
                               __ATOMIC_RELAXED);
            pthread_mutex_lock(&s_pages_mu);
            for (k = 0; k < n; k++) {
                PageSnap *sp = &s_pages[first + k];
                if (sp->gen == snap[k].gen) {
                    sp->hash = snap[k].hash;
                    sp->storage = snap[k].storage;
                    sp->valid = 1;
                    sp->epoch = 0;   /* recheck next test */
                    sp->gen++;
                    s_landed_adopted_pages++;
                } else {
                    sp->valid = 0;   /* touched meanwhile: changed */
                    sp->gen++;
                }
            }
            pthread_mutex_unlock(&s_pages_mu);
            first += n;
        }
    } else {
        pages_touch(pa, len, 0);
    }
    if (s_drawing)
        hle_mem_host_wrote(pa, len);
}
void hle_host_mem_rearm(uint32_t pa, uint32_t len)
{
    s_notify_rearm++;
    pages_touch(pa, len, 1);    /* recheck next test; bytes not adopted */
}
void hle_host_mem_noaccess(uint32_t pa, uint32_t len, bool on)
{
    uint32_t first, last, p;
    s_notify_noaccess++;
    pa &= 0x0FFFFFFFu;
    if (pa >= GUEST_RAM_BYTES || !len)
        return;
    if (len > GUEST_RAM_BYTES - pa)
        len = GUEST_RAM_BYTES - pa;
    first = pa / PAGE_BYTES;
    last = (pa + len - 1) / PAGE_BYTES;
    pthread_mutex_lock(&s_pages_mu);
    for (p = first; p <= last; p++) {
        if (on)
            s_shadow_noaccess[p / 8] |= (uint8_t)(1u << (p % 8));
        else
            s_shadow_noaccess[p / 8] &= (uint8_t)~(1u << (p % 8));
    }
    pthread_mutex_unlock(&s_pages_mu);
    /* Counted shadow only: no page is actually closed (see header).
     * The fence drain + hle_pbd_fence is the mitigation. */
}

/* ---- display timing: the kernel's real vblank --------------------------- */

uint64_t hle_host_vblank_count(void)
{
    return xbox_VblankCount();
}
int64_t hle_host_vblank_period_ns(void)
{
    const char *e = getenv("RECOMP_HAKUX_VBLANK_HZ");
    int hz = e ? atoi(e) : 60;
    if (hz < 24 || hz > 240)
        hz = 60;
    return 1000000000ll / hz;
}

/* ---- GPU registers: real aperture reads, shadow writes ------------------ */

static uint32_t *s_regs;                    /* 16 MiB shadow, lazily zeroed */
static uint8_t *s_regs_written;             /* shadow-written bitmap */
static uint64_t s_irq_updates, s_reg_reads_real, s_reg_reads_shadow,
                s_reg_writes, s_reg_writes_filtered;
static int s_gpu_lost;

static int regs_alloc(void)
{
    if (!s_regs) {
        s_regs = calloc(16u * 1024u * 1024u / 4u, 4u);
        s_regs_written = calloc(16u * 1024u * 1024u / 32u, 1u);
    }
    return s_regs && s_regs_written;
}

/* Vendor writes the shadow may keep: PMC/PFIFO/PGRAPH/PCRTC state the
 * renderer itself owns. PRAMIN and everything else: filtered (the
 * guest/executor own the real file; a vendor write there would be a
 * second writer). */
static int reg_write_allowed(uint32_t off)
{
    return off < 0x1000u                        /* PMC */
        || (off >= 0x2000u && off < 0x4000u)    /* PFIFO */
        || (off >= 0x400000u && off < 0x402000u)/* PGRAPH */
        || (off >= 0x600000u && off < 0x601000u);/* PCRTC */
}

uint32_t hle_host_gpu_reg(uint32_t off)
{
    volatile uint32_t *real;
    if (off >= 16u * 1024u * 1024u)
        return 0;
    if (regs_alloc()
            && (s_regs_written[off / 32u] & (1u << (off / 4u % 8u)))
            && reg_write_allowed(off)) {
        s_reg_reads_shadow++;
        return s_regs[off / 4u];
    }
    real = xbox_Nv2aRegPtr(off);
    if (real) {
        s_reg_reads_real++;
        return *real;
    }
    return regs_alloc() ? s_regs[off / 4u] : 0;
}
void hle_host_gpu_reg_set(uint32_t off, uint32_t v)
{
    if (off >= 16u * 1024u * 1024u || !regs_alloc())
        return;
    if (!reg_write_allowed(off)) {
        s_reg_writes_filtered++;
        return;
    }
    s_reg_writes++;
    s_regs[off / 4u] = v;
    s_regs_written[off / 32u] |= (uint8_t)(1u << (off / 4u % 8u));
}
void hle_host_gpu_reg_mask(uint32_t off, uint32_t mask, uint32_t bits)
{
    hle_host_gpu_reg_set(off, (hle_host_gpu_reg(off) & ~mask) | (bits & mask));
}
void hle_host_gpu_irq_update(void)
{
    /* TODO: merge into the executor's IRQ line; counted so the log
     * proves how often the renderer would raise. */
    s_irq_updates++;
}

#define TRACE_RING 256
static struct { unsigned kind; uint32_t value; } s_trace[TRACE_RING];
static uint32_t s_trace_pos;
void hle_host_gpu_trace(unsigned kind, uint32_t value)
{
    uint32_t i = __sync_fetch_and_add(&s_trace_pos, 1);
    s_trace[i % TRACE_RING].kind = kind;
    s_trace[i % TRACE_RING].value = value;
}
uint32_t hle_host_gpu_trace_mark(void) { return s_trace_pos; }
void hle_host_gpu_trace_dump(const char *why, uint32_t mark)
{
    uint32_t i, n = s_trace_pos - mark;
    if (n > TRACE_RING)
        n = TRACE_RING;
    fprintf(stderr, "  [GPUHAKUX] gpu trace dump (%s): %u events\n",
            why ? why : "?", n);
    for (i = 0; i < n; i++) {
        uint32_t at = (mark + i) % TRACE_RING;
        fprintf(stderr, "  [GPUHAKUX]   trace kind=%u value=0x%08x\n",
                s_trace[at].kind, s_trace[at].value);
    }
}
void hle_host_pb_mode(bool on)
{
    fprintf(stderr, "  [GPUHAKUX] pb_mode=%s (executor still owns the"
                    " ring/GET; tap feeds the transplant)\n",
            on ? "on" : "off");
}
void hle_host_gpu_lost(const char *why)
{
    s_gpu_lost = 1;
    fprintf(stderr, "  [GPUHAKUX] device lost: %s\n", why ? why : "?");
}
int nv2a_hakux_host_gpu_lost(void) { return s_gpu_lost; }

/* ---- configuration ------------------------------------------------------- */

extern const char *xbox_path_save_dir_utf8(void);   /* kernel_path.c */
const char *hle_host_base_path(void)
{
    /* v32: persistent base. RECOMP_SAVE_DIR is never exported on
     * Android and HOME is /tmp there, so the SPIR-V/pipeline caches
     * and the prebuild record lived in /tmp and were read back at
     * 0 bytes every session (v30 log: spirv hits=0 misses=122
     * after four earlier sessions). Same root the GL/VK back ends
     * use for their shader caches; env stays an override. */
    static char buf[640];
    static int made;
    const char *e = getenv("RECOMP_HAKUX_BASE");
    if (!e || !*e)
        e = getenv("RECOMP_SAVE_DIR");   /* per-title user root */
    if (!e || !*e)
        e = xbox_path_save_dir_utf8();
    if (e && *e)
        snprintf(buf, sizeof buf, "%s%shakux/", e,
                 e[strlen(e) - 1] == '/' ? "" : "/");
    else
        snprintf(buf, sizeof buf, "%s/.xrecomp-hakux/",
                 getenv("HOME") ? getenv("HOME") : "/tmp");
    if (!made) {
        char tmp[640];
        size_t i;
        made = 1;
        snprintf(tmp, sizeof tmp, "%s", buf);
        for (i = 1; tmp[i]; i++) {
            if (tmp[i] == '/') {
                tmp[i] = 0;
                mkdir(tmp, 0777);
                tmp[i] = '/';
            }
        }
        mkdir(tmp, 0777);
        fprintf(stderr, "  [GPUHAKUX] perf cache base=%s\n", buf);
    }
    return buf;
}
int hle_host_render_scale(void)
{
    const char *e = getenv("RECOMP_GPU_SCALE");
    int v = e ? atoi(e) : 1;               /* "auto" -> 1 for now */
    return v < 1 ? 1 : v > 8 ? 8 : v;
}
int hle_host_render_scale2(void)
{
    const char *e = getenv("RECOMP_GPU_SCALE");
    int v = e ? atoi(e) : 1;
    return (v < 1 ? 1 : v > 8 ? 8 : v) * 2;
}
static void *s_gipa;
static int s_gipa_custom, s_gipa_tried;
void *nv2a_hakux_host_loader(int *custom)
{
    if (!s_gipa_tried) {
        s_gipa_tried = 1;
        s_gipa = nv2a_vk_shared_gipa(&s_gipa_custom);
        fprintf(stderr, "  [GPUHAKUX] vk loader: %s driver (shared with"
                        " the Vulkan back end; Turnip never bypassed)\n",
                s_gipa ? (s_gipa_custom ? "custom" : "system") : "none");
    }
    if (custom)
        *custom = s_gipa_custom;
    return s_gipa;
}
void *hle_host_vk_loader(void)
{
    return nv2a_hakux_host_loader(NULL);
}
bool hle_host_disc_stats(uint64_t *ops, uint64_t *bytes, uint64_t *ns)
{ (void)ops; (void)bytes; (void)ns; return false; }

/* ---- window log (nv2a_hakux.c's line) ------------------------------------ */

void nv2a_hakux_host_log(void)
{
    unsigned noaccess_pages = 0, i;
    pthread_mutex_lock(&s_pages_mu);
    for (i = 0; i < RAM_PAGES / 8; i++) {
        uint8_t b = s_shadow_noaccess[i];
        while (b) { noaccess_pages += b & 1u; b >>= 1; }
    }
    pthread_mutex_unlock(&s_pages_mu);
    fprintf(stderr,
        "  [GPUHAKUX] host vblank=%llu contig_alloc=%u drawing=%d epoch=%u"
        " resolve(named=%llu contig=%llu dma=%llu refused=%llu)"
        " hash(pages=%llu cached=%llu changed=%llu invalidations=%llu)"
        " notify(set_dirty=%llu landed=%llu landed_adopted_pages=%llu"
        " landed_edge_pages=%llu land_waits=%llu"
        " va_store=%llu rearm=%llu"
        " noaccess=%llu/%up) query(dirty=%llu test_clear=%llu)"
        " perf(hash_ms=%llu land_hold_ms=%llu land_wait_ms=%llu)"
        " regs(read_real=%llu read_shadow=%llu write=%llu filtered=%llu)"
        " irq_updates=%llu gpu_lost=%d base=%s\n",
        (unsigned long long)hle_host_vblank_count(),
        xbox_ContiguousAllocatedBytes(), s_drawing,
        __atomic_load_n(&s_epoch, __ATOMIC_ACQUIRE),
        (unsigned long long)s_resolve_named,
        (unsigned long long)s_resolve_contig,
        (unsigned long long)s_resolve_dma,
        (unsigned long long)s_resolve_refused,
        (unsigned long long)s_hash_pages,
        (unsigned long long)s_hash_cached,
        (unsigned long long)s_hash_changed,
        (unsigned long long)s_invalidations,
        (unsigned long long)s_notify_set_dirty,
        (unsigned long long)s_notify_landed,
        (unsigned long long)s_landed_adopted_pages,
        (unsigned long long)s_landed_edge_pages,
        (unsigned long long)s_land_waits,
        (unsigned long long)s_notify_va_store,
        (unsigned long long)s_notify_rearm,
        (unsigned long long)s_notify_noaccess, noaccess_pages,
        (unsigned long long)s_query_dirty,
        (unsigned long long)s_query_test_clear,
        (unsigned long long)(s_perf_hash_ns / 1000000ull),
        (unsigned long long)(s_perf_land_hold_ns / 1000000ull),
        (unsigned long long)(s_perf_land_wait_ns / 1000000ull),
        (unsigned long long)s_reg_reads_real,
        (unsigned long long)s_reg_reads_shadow,
        (unsigned long long)s_reg_writes,
        (unsigned long long)s_reg_writes_filtered,
        (unsigned long long)s_irq_updates, s_gpu_lost,
        hle_host_base_path());
}
