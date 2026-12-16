/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. Unmodified except this provenance header. */
/*
 * hakuX HLE GPU — push-buffer mode's resources (see pbres.h).
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/prop.h"
#include "hw/xbox/hle/front/fe.h"
#include "hw/xbox/hle/mem/barrier.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/pb/pbres.h"
#include "hw/xbox/hle/tex/xdk_res.h"
#include "hw/xbox/hle/tex/tex_dump.h"
#include "hw/xbox/hle/tex/xg_swizzle.h"
#include "hw/xbox/hle/vk/back.h"
#include "hw/xbox/hle/vk/guest_ram.h"
#include <dirent.h>
#include <time.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ---- arena ------------------------------------------------------------------- */

/* Room in arena a for len bytes (HLE_ARENA_FULL: none even with the GPU
 * idle). Full: while its oldest block is a submitted one, wait for just
 * that submission (the blocks behind it stay in flight, the GPU busy);
 * once only the open one holds it, kick that and wait for it. Waiting for
 * all that was submitted left the GPU idle and the decoder stopped for
 * over 50 ms at a time. */
static uint32_t ring_alloc(HleArena *a, uint32_t len, uint32_t align)
{
    for (unsigned kicks = 0; kicks < 2;) {
        hle_arena_retire(a, hle_tl_completed());
        uint32_t off = hle_arena_alloc(a, len, align, hle_fe_last_value() + 1);
        if (off != HLE_ARENA_FULL) {
            return off;
        }
        uint32_t pa = hle_hitch_enter(HLE_ACT_ARENA);
        uint64_t v = hle_arena_oldest(a);
        if (!v || v > hle_fe_last_value()) {
            /* everything pending belongs to the next submit: kick it */
            v = hle_fe_next_value();
            HleCmdFence *f = hle_fe_begin(HLE_OP_KICK, sizeof(*f));
            f->value = v;
            hle_fe_commit();
            kicks++;
        }
        hle_tl_wait(v);
        hle_hitch_leave(pa);
    }
    return HLE_ARENA_FULL;
}

static uint32_t arena_alloc(uint32_t len, uint32_t align, uint8_t **ptr)
{
    uint32_t off = ring_alloc(&g_harena.alloc, len, align);
    if (off != HLE_ARENA_FULL) {
        *ptr = g_harena.map + off;
    }
    return off;
}

uint32_t hle_draw_arena_alloc(uint32_t len, uint8_t **ptr)
{
    return arena_alloc(len, 256, ptr);
}

uint32_t hle_draw_arena_alloc16(uint32_t len, uint8_t **ptr)
{
    return arena_alloc(len, 16, ptr);
}

/* ---- textures ------------------------------------------------------------------ */

/* Packed byte size of one level of a w x h texture in format fi. */
static uint32_t level_bytes(const HleFmtInfo *fi, uint32_t w, uint32_t h, uint32_t *row)
{
    if (fi->flags & HLE_FI_DXT) {
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bb = fi->bpp * 2;   /* 8 or 16 */
        *row = bw * bb;
        return *row * bh;
    }
    *row = w * fi->bpp / 8;
    return *row * h;
}

/* DXT1/3/5 (BC1/2/3) volume -> A8R8G8B8 (bytes B, G, R, A). A DXT volume
 * level is not its slices one after another: the NV2A takes the depth four
 * slices at a time and, inside such a group, keeps each 4x4 block's slices
 * together (group, block row, block column, slice). Read slice by slice, the
 * blocks of other slices land all over the image (the dots on Forza's car
 * paint, whose reflection is a DXT5 volume). */
static uint32_t rgb565(uint16_t c)
{
    uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
}

static uint32_t mix565(uint32_t a, uint32_t b, unsigned wa, unsigned wb, unsigned div)
{
    uint32_t o = 0;
    for (unsigned sh = 0; sh < 24; sh += 8) {
        o |= (((a >> sh & 0xFF) * wa + (b >> sh & 0xFF) * wb) / div) << sh;
    }
    return o;
}

/* one block at block (bx, by) of a w x h slice */
static void dxt_block(uint32_t xfmt, const uint8_t *s, uint32_t bx, uint32_t by, uint32_t w,
                      uint32_t h, uint32_t *out)
{
    const uint8_t *cb = s + (xfmt == HLE_XFMT_DXT1 ? 0 : 8);
    uint16_t c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8;
    uint32_t pal[4] = { rgb565(c0), rgb565(c1) }, idx = cb[4] | cb[5] << 8 |
                      cb[6] << 16 | (uint32_t)cb[7] << 24;
    bool four = xfmt != HLE_XFMT_DXT1 || c0 > c1;
    pal[2] = four ? mix565(pal[0], pal[1], 2, 1, 3) : mix565(pal[0], pal[1], 1, 1, 2);
    pal[3] = four ? mix565(pal[0], pal[1], 1, 2, 3) : 0;
    uint8_t a[16];
    if (xfmt == HLE_XFMT_DXT3) {
        for (unsigned i = 0; i < 16; i++) {
            unsigned v = (s[i / 2] >> (4 * (i & 1))) & 15;
            a[i] = v << 4 | v;
        }
    } else if (xfmt == HLE_XFMT_DXT5) {
        unsigned a0 = s[0], a1 = s[1], ap[8] = { a0, a1 };
        for (unsigned i = 2; i < 8; i++) {
            ap[i] = a0 > a1 ? ((8 - i) * a0 + (i - 1) * a1) / 7 :
                    i < 6 ? ((6 - i) * a0 + (i - 1) * a1) / 5 : i == 6 ? 0 : 255;
        }
        uint64_t bits = 0;
        for (unsigned i = 0; i < 6; i++) {
            bits |= (uint64_t)s[2 + i] << (8 * i);
        }
        for (unsigned i = 0; i < 16; i++) {
            a[i] = ap[(bits >> (3 * i)) & 7];
        }
    } else {
        for (unsigned i = 0; i < 16; i++) {
            a[i] = !four && ((idx >> (2 * i)) & 3) == 3 ? 0 : 255;
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        uint32_t x = bx * 4 + (i & 3), y = by * 4 + i / 4;
        if (x < w && y < h) {
            out[y * w + x] = pal[(idx >> (2 * i)) & 3] | (uint32_t)a[i] << 24;
        }
    }
}

static void dxt_volume(uint32_t xfmt, const uint8_t *s, uint32_t w, uint32_t h, uint32_t d,
                       uint32_t *out)
{
    unsigned bb = xfmt == HLE_XFMT_DXT1 ? 8 : 16;
    for (uint32_t z0 = 0; z0 < d; z0 += 4) {
        uint32_t z1 = MIN(d, z0 + 4);
        for (uint32_t by = 0; by < (h + 3) / 4; by++) {
            for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                for (uint32_t z = z0; z < z1; z++, s += bb) {
                    dxt_block(xfmt, s, bx, by, w, h, out + (size_t)z * w * h);
                }
            }
        }
    }
}

/* A4R4G4B4 -> A8R8G8B8 (bytes B, G, R, A), each 4-bit value n as n * 17, for a
 * GPU without the 4444 formats (Mali's r26: HleCaps.x4444 off) */
static void expand_4444(const uint16_t *s, size_t n, uint32_t *out)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t c = s[i];
        uint32_t x = (c & 0xF) | (c & 0xF0) << 4 | (c & 0xF00) << 8 | (c & 0xF000) << 12;
        out[i] = x | x << 4;
    }
}

static uint8_t clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* YUY2 / UYVY (BT.601 video range) -> B8G8R8A8, w x h texels: integer form
 * as xemu's convert_yuy2_to_rgb. */
static void yuv_convert(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, bool uyvy,
                        uint8_t *dst)
{
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *l = src + y * pitch;
        uint8_t *q = dst + y * w * 4;
        for (uint32_t x = 0; x + 1 < w; x += 2, l += 4, q += 8) {
            int y0 = (uyvy ? l[1] : l[0]) - 16, y1 = (uyvy ? l[3] : l[2]) - 16;
            int u = (uyvy ? l[0] : l[1]) - 128, v = (uyvy ? l[2] : l[3]) - 128;
            int yy[2] = { y0, y1 };
            for (unsigned k = 0; k < 2; k++) {
                int c = 298 * yy[k];
                q[4 * k + 0] = clip8((c + 516 * u + 128) >> 8);
                q[4 * k + 1] = clip8((c - 100 * u - 208 * v + 128) >> 8);
                q[4 * k + 2] = clip8((c + 409 * v + 128) >> 8);
                q[4 * k + 3] = 255;
            }
        }
    }
}

/* A YUY2 / UYVY texture's texels converted to A8R8G8B8 into the arena as
 * object id's image (HLE_OP_TEX), sent as a linear A8R8G8B8 texture (texel
 * coordinates like the source); false if they can't be. key is the
 * texture's guest data address (see hle_draw_tex_define): the dump
 * filename is keyed by it, not by the host object id. */
static bool yuv_define(uint32_t id, uint32_t key, const uint32_t h5[5], const HleResDesc *d)
{
    uint32_t pitch;
    uint32_t off0 = hle_res_subresource(d, 0, 0, &pitch);
    const uint8_t *src = hle_pa_ptr(hle_res_data_pa(h5[1]) + off0, pitch * d->h);
    if (!src || d->w < 2) {
        return false;
    }
    uint8_t *dst;
    uint32_t total = d->w * d->h * 4;
    uint32_t off = arena_alloc(total, 16, &dst);
    if (off == HLE_ARENA_FULL) {
        return false;
    }
    yuv_convert(src, pitch, d->w, d->h, d->fmt == HLE_XFMT_UYVY, dst);
    /* YUY2/UYVY bypass tex_define(), so submit their converted original pixels
     * here as well; otherwise these visible video/surface textures never enter
     * the normal texture dump queue. */
    if (!hle_tex_dump_submit(key, HLE_XFMT_LIN_A8R8G8B8, d->w, d->h, 1, 1, 1,
                             dst, total)) {
        hle_log("hakuX-hle-front",
                "TEXDUMP skipped YUV id=%08x size=%ux%u format=%x bytes=%u",
                id, d->w, d->h, d->fmt, total);
    }
    static unsigned s_logged;
    if (s_logged++ < 4) {               /* movies: when their frames start converting */
        hle_log("hakuX-hle-front", "YUV texture %u: %ux%u %s converted (#%u of 4 logged)", id,
                d->w, d->h, d->fmt == HLE_XFMT_UYVY ? "UYVY" : "YUY2", s_logged);
    }
    HleCmdTex *c = hle_fe_begin(HLE_OP_TEX, sizeof(*c));
    c->id = id;
    c->xfmt = HLE_XFMT_LIN_A8R8G8B8;
    c->w = d->w;
    c->h = d->h;
    c->d = 1;
    c->levels = 1;
    c->faces = 1;
    c->arena_off = off;
    c->arena_len = total;
    return true;
}

/* What header words h5 describe, when it is a kind of texture the back end
 * defines (else logged, the first few). */
static bool tex_desc(const uint32_t h5[5], HleResDesc *dp, HleResInfo *rip)
{
    HleResDesc d;
    HleResInfo ri;
    if (!hle_res_from_header(h5[0], h5[3], h5[4], &d) || !hle_res_info(&d, &ri)) {
        static unsigned s_logged;
        if (s_logged++ < 8) {
            hle_log("hakuX-hle-front", "texture header not understood: %08x %08x %08x %08x "
                    "%08x (not bound; first 8 logged)", h5[0], h5[1], h5[2], h5[3], h5[4]);
        }
        return false;
    }
    if (d.kind != HLE_RK_TEXTURE && d.kind != HLE_RK_CUBE && d.kind != HLE_RK_SURFACE &&
        d.kind != HLE_RK_VOLUME) {
        static uint32_t s_kinds;
        if (!(s_kinds & (1u << (d.kind & 31)))) {
            s_kinds |= 1u << (d.kind & 31);
            hle_log("hakuX-hle-front", "texture kind %u not bound (%08x %08x %08x %08x %08x)",
                    d.kind, h5[0], h5[1], h5[2], h5[3], h5[4]);
        }
        return false;
    }
    *dp = d;
    *rip = ri;
    return true;
}

/* Custom-texture directory index (T1): one scan of the custom-textures
 * dir per session, instead of re-reading texture_aliases.txt and the
 * whole directory on every texture without a PNG. The types and tables
 * are declared here (tex_custom_png_path below uses them); the loader
 * itself is defined after that function. */
typedef struct TexDirEntry {
    uint32_t id, w, h, fmt;
    /* The file's actual name (the key alone cannot rebuild it: an id may
     * be written with fewer than 8 hex digits). 64 bytes holds the longest
     * name the tex_<id>_<w>x<h>_f<fmt>.png pattern can produce (48 + NUL). */
    char name[64];
} TexDirEntry;
typedef struct TexAliasEntry {
    uint32_t aid, aw, ah, af, cid, cw, ch, cf;
} TexAliasEntry;
static TexDirEntry *g_tex_dir_entries;
static size_t g_tex_dir_n, g_tex_dir_cap;
static TexAliasEntry *g_tex_aliases;
static size_t g_tex_aliases_n, g_tex_aliases_cap;
static char *g_tex_index_dir; /* HAKUX_CUSTOM_TEXTURE_DIR the index was built for */
static bool g_tex_index_loaded;

static void tex_custom_index_load(void);

/* PNG replacement loader. Accepts common non-interlaced 8-bit RGB and RGBA
 * PNGs, then converts them to the backend's A8R8G8B8 byte order (BGRA).
 * The original upload path remains the fallback for absent/unsupported PNGs. */
#include <zlib.h>

static uint32_t png_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* ---- custom-texture load stats (T0) --------------------------------------- */

/* Monotonic time in nanoseconds (a vDSO call on Android; never jumps). */
static uint64_t customtex_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Replacements this epoch (distinct guest keys; reset by tex_flush, i.e. a
 * Load State, so the counter shows what the current state load loaded),
 * the accumulated time per phase, and the probe count — for the overlay
 * counter, the load message and the per-phase log. */
static uint32_t g_customtex_replaced;
static uint32_t g_customtex_probes;
static uint64_t g_customtex_resolve_ns, g_customtex_hash_ns;
static uint64_t g_customtex_decode_ns, g_customtex_mips_ns, g_customtex_total_ns;
static uint32_t *g_customtex_keys;
static size_t g_customtex_keys_n, g_customtex_keys_cap;
static uint32_t g_customtex_summary_at; /* replaced count at the last summary */

/* True when key was not counted yet this epoch (and record it). */
static bool customtex_count_key(uint32_t key)
{
    for (size_t i = 0; i < g_customtex_keys_n; i++) {
        if (g_customtex_keys[i] == key) return false;
    }
    if (g_customtex_keys_n == g_customtex_keys_cap) {
        size_t ncap = g_customtex_keys_cap ? g_customtex_keys_cap * 2 : 64;
        uint32_t *nbuf = realloc(g_customtex_keys, ncap * sizeof(*nbuf));
        if (!nbuf) return false;
        g_customtex_keys = nbuf;
        g_customtex_keys_cap = ncap;
    }
    g_customtex_keys[g_customtex_keys_n++] = key;
    return true;
}

/* Counts and per-phase times for the JNI overlay counter (see pbres.h):
 * replaced textures, total/resolve/hash/decode/mips nanoseconds, probes.
 * All out parameters are optional (NULL is accepted). */
void hle_customtex_stats(uint32_t *replaced, uint64_t *total_ns, uint64_t *resolve_ns,
                         uint64_t *hash_ns, uint64_t *decode_ns, uint64_t *mips_ns,
                         uint32_t *probes)
{
    if (replaced) *replaced = g_customtex_replaced;
    if (total_ns) *total_ns = g_customtex_total_ns;
    if (resolve_ns) *resolve_ns = g_customtex_resolve_ns;
    if (hash_ns) *hash_ns = g_customtex_hash_ns;
    if (decode_ns) *decode_ns = g_customtex_decode_ns;
    if (mips_ns) *mips_ns = g_customtex_mips_ns;
    if (probes) *probes = g_customtex_probes;
}

void hle_customtex_stats_reset(void)
{
    g_customtex_replaced = 0;
    g_customtex_keys_n = 0;
    g_customtex_total_ns = 0;
    g_customtex_resolve_ns = 0;
    g_customtex_hash_ns = 0;
    g_customtex_decode_ns = 0;
    g_customtex_mips_ns = 0;
    g_customtex_probes = 0;
    g_customtex_summary_at = 0;
}

/* Resolve the replacement PNG for (id, fmt, w, h), where id is the
 * texture's guest data address (see hle_draw_tex_define), not the host
 * object id. On success *res_* holds the key the file was recorded under:
 * the requested key for an exact match, the canonical key for an alias,
 * the candidate file's key for a format fallback. The caller needs that
 * key for content-hash verification: the file's name alone does not
 * identify its content. */
static bool tex_custom_png_path(char *path, size_t path_size,
                                  uint32_t id, uint32_t fmt, uint32_t w, uint32_t h,
                                  uint32_t *res_id, uint32_t *res_w, uint32_t *res_h,
                                  uint32_t *res_fmt)
{
    const char *dir = getenv("HAKUX_CUSTOM_TEXTURE_DIR");
    if (!dir || !*dir || !path || !path_size) return false;

    int n = snprintf(path, path_size, "%s/tex_%08x_%ux%u_f%x.png", dir, id, w, h, fmt);
    if (n <= 0 || (size_t)n >= path_size) return false;
    if (access(path, R_OK) == 0) {
        if (res_id) *res_id = id;
        if (res_w) *res_w = w;
        if (res_h) *res_h = h;
        if (res_fmt) *res_fmt = fmt;
        hle_log("hakuX-hle-front", "CUSTOMTEX lookup=exact id=%08x key=%ux%u fmt=%x path=%s",
                id, w, h, fmt, path);
        return true;
    }

    /* First miss builds the directory index once (T1); the exact hit
     * above never touches it. */
    tex_custom_index_load();

    /* Deduplicated dumps map the original guest key to the canonical image
     * (in-memory alias map now; same first-readable-match rule). */
    for (size_t i = 0; i < g_tex_aliases_n; i++) {
        const TexAliasEntry *a = &g_tex_aliases[i];
        if (a->aid != id || a->aw != w || a->ah != h || a->af != fmt) continue;
        char alias_path[PATH_MAX];
        int an = snprintf(alias_path, sizeof(alias_path),
                          "%s/tex_%08x_%ux%u_f%x.png", dir, a->cid, a->cw, a->ch, a->cf);
        if (an > 0 && (size_t)an < sizeof(alias_path) &&
            access(alias_path, R_OK) == 0) {
            memcpy(path, alias_path, (size_t)an + 1);
            if (res_id) *res_id = a->cid;
            if (res_w) *res_w = a->cw;
            if (res_h) *res_h = a->ch;
            if (res_fmt) *res_fmt = a->cf;
            hle_log("hakuX-hle-front", "CUSTOMTEX lookup=alias id=%08x key=%ux%u fmt=%x path=%s",
                    id, w, h, fmt, path);
            return true;
        }
    }

    /* The texture's host upload format can change with GPU capabilities.
     * Older dumps may therefore have the same ID and original dimensions
     * under a different f<format> suffix. Match that stable key as a
     * fallback (in-memory directory index now, in readdir order). */
    char fallback[PATH_MAX] = "";
    uint32_t fallback_id = 0, fallback_w = 0, fallback_h = 0, fallback_fmt = 0;
    for (size_t i = 0; i < g_tex_dir_n; i++) {
        const TexDirEntry *e = &g_tex_dir_entries[i];
        if (e->id != id || e->w != w || e->h != h) continue;
        char candidate[PATH_MAX];
        int cn = snprintf(candidate, sizeof(candidate), "%s/%s", dir, e->name);
        if (cn <= 0 || (size_t)cn >= sizeof(candidate) || access(candidate, R_OK) != 0)
            continue;
        if (e->fmt == fmt) {
            memcpy(path, candidate, (size_t)cn + 1);
            if (res_id) *res_id = e->id;
            if (res_w) *res_w = e->w;
            if (res_h) *res_h = e->h;
            if (res_fmt) *res_fmt = e->fmt;
            hle_log("hakuX-hle-front", "CUSTOMTEX lookup=format-fallback-exact id=%08x key=%ux%u fmt=%x path=%s",
                    id, w, h, fmt, path);
            return true;
        }
        if (!fallback[0]) {
            memcpy(fallback, candidate, (size_t)cn + 1);
            fallback_id = e->id; fallback_w = e->w;
            fallback_h = e->h; fallback_fmt = e->fmt;
        }
    }
    if (fallback[0]) {
        memcpy(path, fallback, strlen(fallback) + 1);
        if (res_id) *res_id = fallback_id;
        if (res_w) *res_w = fallback_w;
        if (res_h) *res_h = fallback_h;
        if (res_fmt) *res_fmt = fallback_fmt;
        hle_log("hakuX-hle-front", "CUSTOMTEX lookup=format-fallback id=%08x key=%ux%u fmt=%x path=%s",
                id, w, h, fmt, path);
        return true;
    }

    /* Do not fall back by guest address alone across formats, and never
     * by the host object id: guest memory is reused, so two unrelated
     * textures can share one address at different times; selecting an
     * arbitrary larger PNG here can place a weapon/menu texture on a wall
     * or another UI surface. HD replacements are still supported when
     * their filename keeps the original guest key (guest data address +
     * original dimensions + format); the PNG's IHDR supplies its larger
     * upload dimensions. Ambiguous or missing keys must keep the original;
     * the content-hash check is the final arbiter when a hash was
     * recorded for the file. */

    hle_log("hakuX-hle-front", "CUSTOMTEX lookup=missing id=%08x key=%ux%u fmt=%x dir=%s",
            id, w, h, fmt, dir);
    /* Keep the canonical path for a useful "not found" diagnostic. */
    return true;
}

/* Directory index loader (T1): builds the in-memory tables declared
 * above, in readdir order (the format fallback takes the first match,
 * so the order is part of the behaviour). */
static void tex_custom_index_load(void)
{
    const char *dir = getenv("HAKUX_CUSTOM_TEXTURE_DIR");
    if (!dir || !*dir) return;
    if (g_tex_index_loaded && g_tex_index_dir && strcmp(dir, g_tex_index_dir) == 0) return;
    /* New (or first) directory: drop the old index. */
    free(g_tex_dir_entries); g_tex_dir_entries = NULL; g_tex_dir_n = g_tex_dir_cap = 0;
    free(g_tex_aliases); g_tex_aliases = NULL; g_tex_aliases_n = g_tex_aliases_cap = 0;
    free(g_tex_index_dir);
    g_tex_index_dir = g_strdup(dir);
    g_tex_index_loaded = true;
    /* Alias map: the same lines the per-texture scan used to fscanf. */
    char index_path[PATH_MAX];
    if (snprintf(index_path, sizeof(index_path), "%s/texture_aliases.txt", dir) < (int)sizeof(index_path)) {
        FILE *index = fopen(index_path, "r");
        if (index) {
            uint32_t aid, aw, ah, af, cid, cw, ch, cf;
            while (fscanf(index, "%x %ux%u f%x %x %ux%u f%x",
                          &aid, &aw, &ah, &af, &cid, &cw, &ch, &cf) == 8) {
                if (g_tex_aliases_n == g_tex_aliases_cap) {
                    size_t ncap = g_tex_aliases_cap ? g_tex_aliases_cap * 2 : 64;
                    TexAliasEntry *nbuf = realloc(g_tex_aliases, ncap * sizeof(*nbuf));
                    if (!nbuf) break;
                    g_tex_aliases = nbuf;
                    g_tex_aliases_cap = ncap;
                }
                g_tex_aliases[g_tex_aliases_n].aid = aid;
                g_tex_aliases[g_tex_aliases_n].aw = aw;
                g_tex_aliases[g_tex_aliases_n].ah = ah;
                g_tex_aliases[g_tex_aliases_n].af = af;
                g_tex_aliases[g_tex_aliases_n].cid = cid;
                g_tex_aliases[g_tex_aliases_n].cw = cw;
                g_tex_aliases[g_tex_aliases_n].ch = ch;
                g_tex_aliases[g_tex_aliases_n].cf = cf;
                g_tex_aliases_n++;
            }
            fclose(index);
        }
    }
    /* Directory listing, in readdir order (the format fallback takes the
     * first match, so the order is part of the behaviour): the same
     * tex_<id>_<w>x<h>_f<fmt>.png names the old scan matched (sscanf == 4:
     * nothing after .png). */
    DIR *folder = opendir(dir);
    if (folder) {
        struct dirent *entry;
        while ((entry = readdir(folder)) != NULL) {
            uint32_t file_id, file_w, file_h, file_fmt;
            char tail;
            if (sscanf(entry->d_name, "tex_%8x_%ux%u_f%x.png%c",
                       &file_id, &file_w, &file_h, &file_fmt, &tail) != 4)
                continue;
            if (g_tex_dir_n == g_tex_dir_cap) {
                size_t ncap = g_tex_dir_cap ? g_tex_dir_cap * 2 : 256;
                TexDirEntry *nbuf = realloc(g_tex_dir_entries, ncap * sizeof(*nbuf));
                if (!nbuf) break;
                g_tex_dir_entries = nbuf;
                g_tex_dir_cap = ncap;
            }
            g_tex_dir_entries[g_tex_dir_n].id = file_id;
            g_tex_dir_entries[g_tex_dir_n].w = file_w;
            g_tex_dir_entries[g_tex_dir_n].h = file_h;
            g_tex_dir_entries[g_tex_dir_n].fmt = file_fmt;
            snprintf(g_tex_dir_entries[g_tex_dir_n].name,
                     sizeof(g_tex_dir_entries[g_tex_dir_n].name), "%s", entry->d_name);
            g_tex_dir_n++;
        }
        closedir(folder);
    }
    hle_log("hakuX-hle-front", "CUSTOMTEX index: %zu files, %zu aliases (dir=%s)",
            g_tex_dir_n, g_tex_aliases_n, dir);
}

/* Resolve the replacement PNG and confirm the file is readable. False
 * when no replacement exists for (id, fmt, w, h). On success *out_path
 * holds the file and *res_* the key it was recorded under. */
static bool tex_custom_png_resolve(uint32_t id, uint32_t fmt, uint32_t w, uint32_t h,
                                   char *out_path, size_t out_size,
                                   uint32_t *res_id, uint32_t *res_w, uint32_t *res_h,
                                   uint32_t *res_fmt)
{
    char path[PATH_MAX];
    if (!tex_custom_png_path(path, sizeof(path), id, fmt, w, h,
                             res_id, res_w, res_h, res_fmt))
        return false;
    if (access(path, R_OK) != 0) return false;
    if (out_path && out_size) {
        size_t n = strlen(path);
        if (n >= out_size) return false;
        memcpy(out_path, path, n + 1);
    }
    return true;
}

/* Read and validate the replacement's actual dimensions before reserving
 * upload memory. The filename remains keyed to the ORIGINAL dump dimensions
 * (and the texture's guest data address), so HD replacements keep the same
 * stable tex_<address>_<original WxH>_f<fmt>.png name. */
static bool tex_custom_png_dimensions(uint32_t id, uint32_t fmt, uint32_t key_w, uint32_t key_h,
                                      uint32_t *out_w, uint32_t *out_h)
{
    char path[PATH_MAX];
    if (!tex_custom_png_path(path, sizeof(path), id, fmt, key_w, key_h, NULL, NULL, NULL, NULL)) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t header[24];
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    bool ok = fread(header, 1, sizeof(header), f) == sizeof(header) &&
              memcmp(header, sig, sizeof(sig)) == 0 &&
              png_be32(header + 8) == 13 && !memcmp(header + 12, "IHDR", 4);
    fclose(f);
    if (!ok) {
        hle_log("hakuX-hle-front", "CUSTOMTEX reject=invalid-IHDR id=%08x path=%s", id, path);
        return false;
    }
    uint32_t w = png_be32(header + 16), h = png_be32(header + 20);
    /* Bound allocations: at most 16384 per axis and 256 MiB decoded RGBA. */
    if (!w || !h || w > 16384 || h > 16384 || (uint64_t)w * h * 4 > 256u * 1024u * 1024u) {
        hle_log("hakuX-hle-front", "CUSTOMTEX reject=dimensions id=%08x png=%ux%u path=%s",
                id, w, h, path);
        return false;
    }
    hle_log("hakuX-hle-front", "CUSTOMTEX validated id=%08x png=%ux%u path=%s",
            id, w, h, path);
    *out_w = w;
    *out_h = h;
    return true;
}

static bool tex_custom_png(uint32_t id, uint32_t fmt, uint32_t key_w, uint32_t key_h,
                           uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                           uint32_t faces, uint8_t *dst, uint32_t total);

/* ---- PNG unfilter + conversion (T2) ----------------------------------------- */

/* Undo one row's PNG filter. The dispatch used to sit inside the per-byte
 * loop (three dead branches per byte); one loop per filter now. The
 * arithmetic is unchanged from the old loop, byte for byte. */
static void unfilter_sub_scalar(uint8_t *cur, size_t n, size_t bpp)
{
    for (size_t x = 0; x < n; ++x) {
        unsigned left = x >= bpp ? cur[x - bpp] : 0;
        cur[x] = (uint8_t)(cur[x] + left);
    }
}

static void unfilter_up_scalar(uint8_t *cur, const uint8_t *prev, size_t n)
{
    if (!prev) return;
    for (size_t x = 0; x < n; ++x) cur[x] = (uint8_t)(cur[x] + prev[x]);
}

static void unfilter_avg_scalar(uint8_t *cur, const uint8_t *prev, size_t n, size_t bpp)
{
    for (size_t x = 0; x < n; ++x) {
        unsigned left = x >= bpp ? cur[x - bpp] : 0;
        unsigned up = prev ? prev[x] : 0;
        cur[x] = (uint8_t)(cur[x] + (left + up) / 2);
    }
}

static void unfilter_paeth_scalar(uint8_t *cur, const uint8_t *prev, size_t n, size_t bpp)
{
    for (size_t x = 0; x < n; ++x) {
        unsigned left = x >= bpp ? cur[x - bpp] : 0;
        unsigned up = prev ? prev[x] : 0;
        unsigned upper_left = prev && x >= bpp ? prev[x - bpp] : 0;
        int p = (int)left + (int)up - (int)upper_left;
        int pa = abs(p - (int)left), pb = abs(p - (int)up);
        int pc = abs(p - (int)upper_left);
        unsigned predictor = pa <= pb && pa <= pc ? left : pb <= pc ? up : upper_left;
        cur[x] = (uint8_t)(cur[x] + predictor);
    }
}

#if defined(__aarch64__)
/* Up: 16 bytes at a time (no dependency along the row). */
static void unfilter_up_neon(uint8_t *cur, const uint8_t *prev, size_t n)
{
    size_t x = 0;
    for (; x + 16 <= n; x += 16) {
        vst1q_u8(cur + x, vaddq_u8(vld1q_u8(cur + x), vld1q_u8(prev + x)));
    }
    for (; x < n; x++) cur[x] = (uint8_t)(cur[x] + prev[x]);
}

/* Sub with 4-byte pixels: 16 bytes = 4 pixels; out[j] = raw[j] + out[j-1]
 * per pixel, as two prefix-sum steps plus the carried pixel. All adds are
 * byte-wise mod 256, as the PNG filter requires. */
static void unfilter_sub_neon4(uint8_t *cur, size_t n)
{
    uint32_t carry = 0; /* last output pixel (4 bytes) of the previous chunk */
    size_t x = 0;
    for (; x + 16 <= n; x += 16) {
        uint8x16_t v = vld1q_u8(cur + x);
        uint8x16_t a = vaddq_u8(v, vextq_u8(vdupq_n_u8(0), v, 12));
        uint8x16_t b = vaddq_u8(a, vextq_u8(vdupq_n_u8(0), a, 8));
        uint8x16_t o = vaddq_u8(b, vdupq_n_u32(carry));
        vst1q_u8(cur + x, o);
        carry = vgetq_lane_u32(vreinterpretq_u32_u8(o), 3);
    }
    for (; x < n; x++) {
        unsigned left = x >= 4 ? cur[x - 4] : 0;
        cur[x] = (uint8_t)(cur[x] + left);
    }
}

/* Sub with 3-byte pixels: 15 bytes = 5 pixels per chunk; the 16th loaded
 * byte belongs to the next chunk and is never stored. */
static void unfilter_sub_neon3(uint8_t *cur, size_t n)
{
    static const uint8_t bc_idx[16] = {0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0};
    uint32_t carry = 0; /* last output pixel (low 24 bits) of the previous chunk */
    size_t x = 0;
    for (; x + 15 <= n; x += 15) {
        uint8x16_t v = vld1q_u8(cur + x);
        uint8x16_t a = vaddq_u8(v, vextq_u8(vdupq_n_u8(0), v, 13));
        uint8x16_t b = vaddq_u8(a, vextq_u8(vdupq_n_u8(0), a, 10));
        uint8x16_t c = vaddq_u8(b, vextq_u8(vdupq_n_u8(0), b, 4));
        uint8x16_t o = vaddq_u8(c, vqtbl1q_u8(vdupq_n_u32(carry), vld1q_u8(bc_idx)));
        uint8_t tmp[16];
        vst1q_u8(tmp, o);
        memcpy(cur + x, tmp, 15);
        carry = (uint32_t)tmp[12] | (uint32_t)tmp[13] << 8 | (uint32_t)tmp[14] << 16;
    }
    for (; x < n; x++) {
        unsigned left = x >= 3 ? cur[x - 3] : 0;
        cur[x] = (uint8_t)(cur[x] + left);
    }
}

/* RGB(A) row to the backend's BGRA row. */
static void convert_row_neon(const uint8_t *cur, uint8_t *out, uint32_t w, size_t png_bpp)
{
    if (png_bpp == 4) {
        static const uint8_t shuf[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
        uint8x16_t idx = vld1q_u8(shuf);
        uint32_t x = 0;
        for (; x + 4 <= w; x += 4) {
            vst1q_u8(out + (size_t)x * 4, vqtbl1q_u8(vld1q_u8(cur + (size_t)x * 4), idx));
        }
        for (; x < w; x++) {
            const uint8_t *p = cur + (size_t)x * 4;
            out[x * 4 + 0] = p[2]; out[x * 4 + 1] = p[1]; out[x * 4 + 2] = p[0]; out[x * 4 + 3] = p[3];
        }
    } else { /* RGB: deinterleave, swap R/B, store with opaque alpha. */
        uint32_t x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x16x3_t rgb = vld3q_u8(cur + (size_t)x * 3);
            uint8x16x4_t bgra;
            bgra.val[0] = rgb.val[2];
            bgra.val[1] = rgb.val[1];
            bgra.val[2] = rgb.val[0];
            bgra.val[3] = vdupq_n_u8(255);
            vst4q_u8(out + (size_t)x * 4, bgra);
        }
        for (; x < w; x++) {
            const uint8_t *p = cur + (size_t)x * 3;
            out[x * 4 + 0] = p[2]; out[x * 4 + 1] = p[1]; out[x * 4 + 2] = p[0]; out[x * 4 + 3] = 255;
        }
    }
}
#endif /* __aarch64__ */

static void convert_row_scalar(const uint8_t *cur, uint8_t *out, uint32_t w, size_t png_bpp)
{
    for (uint32_t x = 0; x < w; ++x) {
        const uint8_t *pixel = cur + (size_t)x * png_bpp;
        out[x * 4 + 0] = pixel[2];
        out[x * 4 + 1] = pixel[1];
        out[x * 4 + 2] = pixel[0];
        out[x * 4 + 3] = png_bpp == 4 ? pixel[3] : 255;
    }
}

static void unfilter_row(uint8_t *cur, const uint8_t *prev, size_t n, size_t bpp, uint8_t filter)
{
    switch (filter) {
    case 0: break;
    case 1:
#if defined(__aarch64__)
        if (bpp == 4) unfilter_sub_neon4(cur, n);
        else if (bpp == 3) unfilter_sub_neon3(cur, n);
        else unfilter_sub_scalar(cur, n, bpp);
#else
        unfilter_sub_scalar(cur, n, bpp);
#endif
        break;
    case 2:
        if (!prev) break;
#if defined(__aarch64__)
        unfilter_up_neon(cur, prev, n);
#else
        unfilter_up_scalar(cur, prev, n);
#endif
        break;
    case 3: unfilter_avg_scalar(cur, prev, n, bpp); break;
    case 4: unfilter_paeth_scalar(cur, prev, n, bpp); break;
    default: break; /* the caller rejects filter > 4 */
    }
}

static bool tex_custom_png(uint32_t id, uint32_t fmt, uint32_t key_w, uint32_t key_h,
                           uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                           uint32_t faces, uint8_t *dst, uint32_t total)
{
    if (!w || !h || depth != 1 || faces != 1) return false; /* PNG replaces the base level; the caller builds the mip chain from it. */

    char path[PATH_MAX];
    if (!tex_custom_png_path(path, sizeof(path), id, fmt, key_w, key_h, NULL, NULL, NULL, NULL)) return false;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t sig[8];
    static const uint8_t expected[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    bool ok = fread(sig, 1, sizeof(sig), f) == sizeof(sig) &&
              memcmp(sig, expected, sizeof(sig)) == 0;
    uint8_t *idat = NULL;
    size_t idat_len = 0;
    bool have_ihdr = false, have_iend = false;
    uint8_t png_color_type = 6;
    while (ok && !have_iend) {
        uint8_t ch[8];
        if (fread(ch, 1, sizeof(ch), f) != sizeof(ch)) { ok = false; break; }
        uint32_t len = png_be32(ch);
        if (len > 64u * 1024u * 1024u) { ok = false; break; }
        uint8_t *data = len ? malloc(len) : NULL;
        uint8_t crcbuf[4];
        if ((len && (!data || fread(data, 1, len, f) != len)) ||
            fread(crcbuf, 1, 4, f) != 4) {
            free(data); ok = false; break;
        }
        if (!memcmp(ch + 4, "IHDR", 4)) {
            have_ihdr = len == 13 && png_be32(data) == w && png_be32(data + 4) == h &&
                        data[8] == 8 && (data[9] == 2 || data[9] == 6) &&
                        data[10] == 0 && data[11] == 0 && data[12] == 0;
            if (!have_ihdr) ok = false;
            else png_color_type = data[9];
        } else if (!memcmp(ch + 4, "IDAT", 4)) {
            if (len > SIZE_MAX - idat_len) ok = false;
            else {
                uint8_t *joined = realloc(idat, idat_len + len);
                if (!joined && len) ok = false;
                else {
                    idat = joined;
                    if (len) memcpy(idat + idat_len, data, len);
                    idat_len += len;
                }
            }
        } else if (!memcmp(ch + 4, "IEND", 4)) {
            have_iend = len == 0;
            if (!have_iend) ok = false;
        } else if ((ch[4] & 0x20) == 0) {
            ok = false;
        }
        free(data);
    }
    fclose(f);

    size_t pixels = (size_t)w * h;
    size_t png_bpp = 4; /* RGBA8 until IHDR identifies RGB8. */
    if (ok && have_ihdr) {
        /* The IHDR color type is retained from the validated header below. */
        png_bpp = png_color_type == 2 ? 3 : 4;
    }
    size_t source_stride = (size_t)w * png_bpp;
    if (ok && (pixels > SIZE_MAX / 4 || pixels * 4 != total ||
               source_stride == SIZE_MAX || source_stride + 1 > SIZE_MAX / h ||
               idat_len > 64u * 1024u * 1024u)) ok = false;
    size_t raw_len = ok ? (source_stride + 1) * h : 0;
    uint8_t *raw = ok ? malloc(raw_len) : NULL;
    if (ok && (!have_ihdr || !have_iend || !idat || !raw)) ok = false;
    if (ok) {
        uLongf out_len = (uLongf)raw_len;
        ok = uncompress(raw, &out_len, idat, (uLong)idat_len) == Z_OK &&
             out_len == raw_len;
    }
    if (ok) {
        const size_t filter_bpp = png_bpp;
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t *row = raw + (size_t)y * (source_stride + 1);
            uint8_t filter = row[0];
            uint8_t *cur = row + 1;
            const uint8_t *prev = y ? raw + (size_t)(y - 1) * (source_stride + 1) + 1 : NULL;
            if (filter > 4) { ok = false; break; }
            /* Undo the row's PNG filter using the encoded pixel's actual
             * byte width, then convert the row to BGRA. */
            unfilter_row(cur, prev, source_stride, filter_bpp, filter);
            uint8_t *out = dst + (size_t)y * w * 4;
#if defined(__aarch64__)
            convert_row_neon(cur, out, w, png_bpp);
#else
            convert_row_scalar(cur, out, w, png_bpp);
#endif
        }
    }
    free(raw);
    free(idat);
    return ok;
}

/* Content-hash index (texture_hashes.txt in the custom-textures dir,
 * imported with the PNGs): one line per dumped texture key, "<id> <w>x<h>
 * f<fmt> <hash64 hex> <crc32 hex>", where <id> is the texture's guest
 * data address (see hle_draw_tex_define). Loaded once per session — the import
 * copies the folder before the game starts, so it cannot change while
 * playing. Last occurrence wins per key. */
typedef struct TexHashEntry {
    uint32_t id, w, h, fmt;
    uint64_t hash;
    uint32_t crc;
} TexHashEntry;
static TexHashEntry *g_tex_hashes;
static size_t g_tex_hashes_n, g_tex_hashes_cap;
static bool g_tex_hashes_loaded;

static void tex_hash_index_load(void)
{
    if (g_tex_hashes_loaded) return;
    g_tex_hashes_loaded = true;
    const char *dir = getenv("HAKUX_CUSTOM_TEXTURE_DIR");
    if (!dir || !*dir) return;
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/texture_hashes.txt", dir) >= (int)sizeof(path)) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        uint32_t id, w, h, fmt, crc;
        unsigned long long hash;
        if (sscanf(line, "%x %ux%u f%x %llx %x", &id, &w, &h, &fmt, &hash, &crc) != 6)
            continue;
        /* Last occurrence wins: replace the stored hash for this key. */
        TexHashEntry *found = NULL;
        for (size_t i = 0; i < g_tex_hashes_n; i++) {
            if (g_tex_hashes[i].id == id && g_tex_hashes[i].w == w &&
                g_tex_hashes[i].h == h && g_tex_hashes[i].fmt == fmt) {
                found = &g_tex_hashes[i];
                break;
            }
        }
        if (found) {
            found->hash = hash;
            found->crc = crc;
            continue;
        }
        if (g_tex_hashes_n == g_tex_hashes_cap) {
            size_t ncap = g_tex_hashes_cap ? g_tex_hashes_cap * 2 : 64;
            TexHashEntry *nbuf = realloc(g_tex_hashes, ncap * sizeof(*nbuf));
            if (!nbuf) break;
            g_tex_hashes = nbuf;
            g_tex_hashes_cap = ncap;
        }
        g_tex_hashes[g_tex_hashes_n].id = id;
        g_tex_hashes[g_tex_hashes_n].w = w;
        g_tex_hashes[g_tex_hashes_n].h = h;
        g_tex_hashes[g_tex_hashes_n].fmt = fmt;
        g_tex_hashes[g_tex_hashes_n].hash = hash;
        g_tex_hashes[g_tex_hashes_n].crc = crc;
        g_tex_hashes_n++;
    }
    fclose(f);
}

static const TexHashEntry *tex_hash_index_find(uint32_t id, uint32_t w, uint32_t h, uint32_t fmt)
{
    tex_hash_index_load();
    for (size_t i = 0; i < g_tex_hashes_n; i++) {
        if (g_tex_hashes[i].id == id && g_tex_hashes[i].w == w &&
            g_tex_hashes[i].h == h && g_tex_hashes[i].fmt == fmt)
            return &g_tex_hashes[i];
    }
    return NULL;
}

/* May the replacement recorded under (key_id, key_w, key_h, key_fmt) be
 * applied to an original whose upload is (cur_fmt, cur_w, cur_h, pixels,
 * size)? True when no hash was recorded for that key — old dumps and
 * community HD packs keep the previous filename-only behaviour — or when
 * the current content hash matches the recorded one. False when the
 * recorded content differs: the PNG belongs to another surface (a floor
 * texture must not land on a wall just because both share a key, or
 * because an alias pointed one at the other). */
static bool tex_custom_png_content_ok(uint32_t key_id, uint32_t key_w, uint32_t key_h,
                                      uint32_t key_fmt, uint32_t cur_fmt, uint32_t cur_w,
                                      uint32_t cur_h, const uint8_t *pixels, uint32_t size)
{
    const TexHashEntry *entry = tex_hash_index_find(key_id, key_w, key_h, key_fmt);
    if (!entry) return true;
    uint64_t hash = 0;
    uint32_t crc = 0;
    hle_tex_content_hash(cur_fmt, cur_w, cur_h, pixels, size, &hash, &crc);
    return hash == entry->hash && crc == entry->crc;
}

/* Full mip-chain depth for a w x h base level: floor(log2(max(w, h))) + 1,
 * capped at the back end's per-texture copy limit (draw.c's region array
 * holds 16 levels a face). */
static uint32_t tex_mip_levels(uint32_t w, uint32_t h)
{
    uint32_t m = MAX(w, h), levels = 1;
    while (m > 1) {
        m >>= 1;
        levels++;
    }
    return MIN(levels, 16u);
}

/* Build a custom PNG's mip chain from its decoded A8R8G8B8 base level
 * (bytes B, G, R, A) with a 2x2 box filter, into the arena directly behind
 * the base level. A replacement without mipmaps left distant surfaces
 * sampling the base level only: minification aliasing (the grain/shimmer
 * at a distance), which anisotropy cannot fix without levels to work on.
 * The sampler already asks for mipmaps whenever the game requests a mip
 * filter; with the chain present it finally has levels to sample. */
static void mip_level_scalar(const uint8_t *prev, uint32_t pw, uint32_t ph,
                             uint8_t *cur, uint32_t cw, uint32_t ch)
{
    for (uint32_t y = 0; y < ch; y++) {
        const uint32_t sy0 = MIN(2 * y, ph - 1), sy1 = MIN(2 * y + 1, ph - 1);
        for (uint32_t x = 0; x < cw; x++) {
            const uint32_t sx0 = MIN(2 * x, pw - 1), sx1 = MIN(2 * x + 1, pw - 1);
            uint8_t *d = cur + ((size_t)y * cw + x) * 4;
            for (unsigned c = 0; c < 4; c++) {
                const unsigned s = prev[((size_t)sy0 * pw + sx0) * 4 + c] +
                                   prev[((size_t)sy0 * pw + sx1) * 4 + c] +
                                   prev[((size_t)sy1 * pw + sx0) * 4 + c] +
                                   prev[((size_t)sy1 * pw + sx1) * 4 + c];
                d[c] = (uint8_t)((s + 2) / 4);
            }
        }
    }
}

#if defined(__aarch64__)
/* One 2x2 box-filter level, NEON: two output pixels per step. Even widths
 * only (2x+1 < pw and 2y+1 < ph for every output pixel), so no clamping is
 * needed here. Bit-exact with the scalar loop: (s + 2) / 4 per channel. */
static void mip_level_neon(const uint8_t *prev, uint32_t pw,
                           uint8_t *cur, uint32_t cw, uint32_t ch)
{
    static const uint8_t ev_idx[16] = {0, 1, 2, 3, 8, 9, 10, 11, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t od_idx[16] = {4, 5, 6, 7, 12, 13, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8x16_t evi = vld1q_u8(ev_idx);
    uint8x16_t odi = vld1q_u8(od_idx);
    for (uint32_t y = 0; y < ch; y++) {
        const uint8_t *r0 = prev + (size_t)(2 * y) * pw * 4;
        const uint8_t *r1 = prev + (size_t)(2 * y + 1) * pw * 4;
        uint8_t *d = cur + (size_t)y * cw * 4;
        uint32_t x = 0;
        for (; x + 2 <= cw; x += 2) {
            uint8x16_t a0 = vld1q_u8(r0 + (size_t)(2 * x) * 4);
            uint8x16_t a1 = vld1q_u8(r1 + (size_t)(2 * x) * 4);
            uint16x8_t s = vaddl_u8(vget_low_u8(vqtbl1q_u8(a0, evi)),
                                    vget_low_u8(vqtbl1q_u8(a0, odi)));
            s = vaddq_u16(s, vaddl_u8(vget_low_u8(vqtbl1q_u8(a1, evi)),
                                      vget_low_u8(vqtbl1q_u8(a1, odi))));
            vst1_u8(d + (size_t)x * 4, vrshrn_n_u16(s, 2));
        }
        /* Odd output width: the last pixel is scalar (same arithmetic). */
        for (; x < cw; x++) {
            for (unsigned c = 0; c < 4; c++) {
                const unsigned s = r0[(size_t)(2 * x) * 4 + c] +
                                   r0[(size_t)(2 * x + 1) * 4 + c] +
                                   r1[(size_t)(2 * x) * 4 + c] +
                                   r1[(size_t)(2 * x + 1) * 4 + c];
                d[(size_t)x * 4 + c] = (uint8_t)((s + 2) / 4);
            }
        }
    }
}
#endif /* __aarch64__ */

static void tex_custom_png_mip_chain(uint8_t *base, uint32_t w, uint32_t h, uint32_t levels)
{
    uint8_t *prev = base;
    uint32_t pw = w, ph = h;
    size_t off = (size_t)w * h * 4;
    for (uint32_t l = 1; l < levels; l++) {
        uint32_t cw = MAX(pw >> 1, 1u), ch = MAX(ph >> 1, 1u);
        uint8_t *cur = base + off;
#if defined(__aarch64__)
        if ((pw & 1) == 0 && (ph & 1) == 0)
            mip_level_neon(prev, pw, cur, cw, ch);
        else
            mip_level_scalar(prev, pw, ph, cur, cw, ch);
#else
        mip_level_scalar(prev, pw, ph, cur, cw, ch);
#endif
        prev = cur;
        off += (size_t)cw * ch * 4;
        pw = cw;
        ph = ch;
    }
}

/* The texels of texture d (header words h5; P8: palette pal, npal entries)
 * unswizzled or converted into the arena as object id's image (HLE_OP_TEX);
 * false if they can't be (format, memory, arena). id is the host object
 * id (HLE_OP_TEX, the back end's table); key is the texture's guest data
 * address (h5[1] masked, see hle_draw_tex_define) and is the only thing
 * the dump filename, the PNG lookup and the content-hash index are keyed
 * by — the host id is a per-session counter and must never name a file. */
static bool tex_define(uint32_t id, uint32_t key, const uint32_t h5[5], const HleResDesc *dp,
                       const HleResInfo *rip, const uint32_t *pal, uint32_t npal)
{
    const HleResDesc d = *dp;
    const HleResInfo ri = *rip;
    static unsigned customtex_probe_count;
    if (customtex_probe_count < 96) {
        customtex_probe_count++;
        hle_log("hakuX-hle-front",
                "CUSTOMTEX probe=%u id=%08x key=%08x guest_fmt=%x size=%ux%u kind=%u",
                customtex_probe_count, id, key, d.fmt, d.w, d.h, d.kind);
    }
    const HleFmtInfo *fi = hle_fmt_info(d.fmt);
    bool p8 = d.fmt == HLE_XFMT_P8;
    if (!fi || (fi->flags & (HLE_FI_YUV | HLE_FI_DEPTH)) || (p8 && !npal)) {
        /* YUV / depth textures, P8 without a palette */
        static uint32_t s_seen[8];
        for (unsigned i = 0; i < 8; i++) {
            if (s_seen[i] == d.fmt + 1) {
                break;
            }
            if (!s_seen[i]) {
                s_seen[i] = d.fmt + 1;
                hle_log("hakuX-hle-front", "texture format 0x%x not uploaded yet (%ux%u kind %u)",
                        d.fmt, d.w, d.h, d.kind);
                break;
            }
        }
        return false;
    }
    const uint8_t *src = hle_pa_ptr(hle_res_data_pa(h5[1]), ri.bytes);
    if (!src) {
        return false;
    }
    /* P8 expands to A8R8G8B8 on the way into the arena, and so does DXT in a
     * volume (dxt_volume) or on a GPU without BC (Mali, PowerVR's B-Series:
     * one slice); a volume's levels are depth slices (3D swizzle, or DXT
     * blocks in groups of four slices), depth halving per level */
    bool vol = d.kind == HLE_RK_VOLUME;
    bool dxtd = (fi->flags & HLE_FI_DXT) && (vol || !g_hvk.caps.bc);
    /* A4R4G4B4 on a GPU without the 4444 formats: A8R8G8B8 as well (expand_4444),
     * a linear texture a linear one */
    bool x4444 = (d.fmt == HLE_XFMT_A4R4G4B4 || d.fmt == HLE_XFMT_LIN_A4R4G4B4) &&
                 !g_hvk.caps.x4444;
    uint32_t oxfmt = p8 || dxtd ? HLE_XFMT_A8R8G8B8 :
                     x4444 ? (d.fmt == HLE_XFMT_LIN_A4R4G4B4 ? HLE_XFMT_LIN_A8R8G8B8
                                                            : HLE_XFMT_A8R8G8B8) : d.fmt;
    const HleFmtInfo *ofi = hle_fmt_info(oxfmt);
    uint32_t faces = d.kind == HLE_RK_CUBE ? 6 : 1, levels = MAX(ri.levels, 1u), total = 0;
    uint32_t depth = vol ? MAX(d.d, 1u) : 1;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t row;
        total += level_bytes(ofi, MAX(d.w >> l, 1u), MAX(d.h >> l, 1u), &row) *
                 MAX(depth >> l, 1u);
    }
    total *= faces;
    /* Probe for a replacement first (a cheap filename lookup), but decode
     * it only after the original is uploaded: the replacement is accepted
     * only when the original's content hash matches the hash recorded for
     * that file at dump time (see tex_custom_png_content_ok). Uploading
     * the original first costs one arena block for replaced textures; the
     * ring retires it, and the overwhelmingly common case — no replacement
     * PNG — is unchanged. */
    uint8_t *dst = NULL;
    uint32_t off = HLE_ARENA_FULL;
    uint32_t upload_w = d.w, upload_h = d.h;
    uint32_t png_w = 0, png_h = 0, png_total = 0;
    bool custom_png_loaded = false;
    bool png_size_ok = depth == 1 && faces == 1 && d.w && d.h;
    /* Dump names may carry the guest Xbox format while the upload path uses
     * a host-expanded format (P8/DXT/4444). Probe both keys, preferring the
     * exact format used by the upload path, then the original guest format.
     * Both probes use the guest data address, never the host object id. */
    uint32_t png_key_fmt = oxfmt;
    char png_path[PATH_MAX];
    uint32_t png_res_id = 0, png_res_w = 0, png_res_h = 0, png_res_fmt = 0;
    bool png_found = false;
    /* T0: time per phase for this texture (resolve/hash/decode/mips). */
    uint64_t customtex_resolve_ns = 0, customtex_hash_ns = 0;
    if (!getenv("HAKUX_CUSTOM_TEXTURE_DIR")) {
        static bool missing_dir_logged;
        if (!missing_dir_logged) {
            missing_dir_logged = true;
            hle_log("hakuX-hle-front", "CUSTOMTEX disabled-at-native: HAKUX_CUSTOM_TEXTURE_DIR is unset");
        }
    }
    if (png_size_ok) {
        uint64_t t0 = customtex_now_ns();
        png_found = tex_custom_png_resolve(key, oxfmt, d.w, d.h, png_path, sizeof(png_path),
                                           &png_res_id, &png_res_w, &png_res_h, &png_res_fmt);
        if (!png_found && d.fmt != oxfmt &&
            tex_custom_png_resolve(key, d.fmt, d.w, d.h, png_path, sizeof(png_path),
                                   &png_res_id, &png_res_w, &png_res_h, &png_res_fmt)) {
            png_key_fmt = d.fmt;
            png_found = true;
            hle_log("hakuX-hle-front",
                    "custom PNG matched guest format key: id=%08x upload_fmt=%x guest_fmt=%x",
                    id, oxfmt, d.fmt);
        }
        uint64_t dt = customtex_now_ns() - t0;
        customtex_resolve_ns += dt;
        g_customtex_resolve_ns += dt;
        g_customtex_probes++;
    }
    if (png_found) {
        hle_log("hakuX-hle-front", "custom PNG found: %s", png_path);
    }

    off = arena_alloc(total, 16, &dst);
    if (off == HLE_ARENA_FULL) {
        return false;
    }
    uint32_t pos = 0;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < levels; l++) {
            uint32_t w = MAX(d.w >> l, 1u), h = MAX(d.h >> l, 1u), row, pitch;
            uint32_t dd = MAX(depth >> l, 1u), n = level_bytes(ofi, w, h, &row) * dd;
            const uint8_t *s = src + hle_res_subresource(&d, f, l, &pitch);
            /* a bordered level (hle_res_level): the image inside the border;
             * a cube's border holds its neighbours' texels, which the host's
             * seamless cube filtering takes from them itself */
            uint32_t sw, sh, bo;
            hle_res_level(&d, l, &sw, &sh, &bo);
            HleXgRect img = { bo, bo, w, h };
            /* x4444: the 16-bit texels to a scratch copy first, expanded below */
            uint8_t *out = dst + pos;
            uint32_t orow = row;
            g_autofree uint8_t *t16 = NULL;
            if (x4444) {
                orow = w * 2;
                out = t16 = g_malloc((size_t)orow * h * dd);
            }
            if (dxtd && !vol) {
                dxt_volume(d.fmt, s, w, h, 1, (uint32_t *)(dst + pos));
            } else if (vol) {
                if (dxtd) {
                    dxt_volume(d.fmt, s, w, h, dd, (uint32_t *)(dst + pos));
                } else if (p8) {
                    g_autofree uint8_t *idx = g_malloc((size_t)w * h * dd);
                    hle_xg_unswizzle_box(s, w, h, dd, NULL, idx, w, w * h, 0, 0, 0, 1);
                    uint32_t *o32 = (uint32_t *)(dst + pos);
                    for (uint32_t i = 0; i < w * h * dd; i++) {
                        o32[i] = pal[idx[i]];
                    }
                } else {
                    hle_xg_unswizzle_box(s, w, h, dd, NULL, out, orow, orow * h, 0, 0, 0,
                                         fi->bpp / 8);
                }
            } else if (p8) {
                hle_xg_unswizzle_rect_p8(s, sw, sh, &img, pal, dst + pos, row, 0, 0);
            } else if (fi->flags & HLE_FI_SWZ) {
                hle_xg_unswizzle_rect(s, sw, sh, &img, out, orow, 0, 0, fi->bpp / 8);
            } else if (fi->flags & HLE_FI_DXT) {
                memcpy(dst + pos, s, n);
            } else {
                uint32_t sp = pitch ? pitch : orow;
                for (uint32_t y = 0; y < h; y++) {
                    memcpy(out + y * orow, s + y * sp, orow);
                }
            }
            if (x4444) {
                expand_4444((const uint16_t *)t16, (size_t)w * h * dd, (uint32_t *)(dst + pos));
            }
            pos += n;
        }
    }

    /* Content-verified replacement (see the probe above): the PNG applies
     * only when the original just uploaded still holds the content it was
     * dumped with. A filename alone cannot tell a floor from a wall — both
     * can share one key, or an alias can point one at the other. When the
     * content differs, the original is kept (and dumped, as usual). With
     * no hash recorded for the file, the old filename-only behaviour
     * applies, so community HD packs keep working. */
    if (png_found) {
        uint64_t t0 = customtex_now_ns();
        bool hash_ok = tex_custom_png_content_ok(png_res_id, png_res_w, png_res_h, png_res_fmt,
                                                 oxfmt, upload_w, upload_h, dst, total);
        uint64_t dt = customtex_now_ns() - t0;
        customtex_hash_ns += dt;
        g_customtex_hash_ns += dt;
        if (!hash_ok) {
            hle_log("hakuX-hle-front",
                    "CUSTOMTEX reject=content-hash-mismatch id=%08x key=%08x_%ux%u_f%x upload_fmt=%x",
                    id, png_res_id, png_res_w, png_res_h, png_res_fmt, oxfmt);
            png_found = false;
        }
    }
    bool png_dims_ok = false;
    if (png_found) {
        uint64_t t0 = customtex_now_ns();
        png_dims_ok = tex_custom_png_dimensions(png_res_id, png_res_fmt, d.w, d.h, &png_w, &png_h) &&
                      png_w <= UINT32_MAX / 4 / png_h;
        uint64_t dt = customtex_now_ns() - t0;
        customtex_resolve_ns += dt;
        g_customtex_resolve_ns += dt;
    }
    if (png_dims_ok) {
        png_total = png_w * png_h * 4;
        /* The replacement carries the full mip chain, not just the base
         * level: the arena holds every level back to back, so the back
         * end's per-level upload copies them unchanged. */
        uint32_t png_levels = tex_mip_levels(png_w, png_h);
        uint64_t png_chain_total = 0;
        for (uint32_t l = 0; l < png_levels; l++) {
            uint32_t row;
            png_chain_total += level_bytes(hle_fmt_info(HLE_XFMT_A8R8G8B8),
                                           MAX(png_w >> l, 1u), MAX(png_h >> l, 1u), &row);
        }
        if (png_chain_total > UINT32_MAX) { /* absurdly large PNG: base level only */
            png_levels = 1;
            png_chain_total = png_total;
        }
        uint8_t *png_dst = NULL;
        uint32_t png_off = arena_alloc((uint32_t)png_chain_total, 16, &png_dst);
        if (png_off == HLE_ARENA_FULL) {
            hle_log("hakuX-hle-front", "CUSTOMTEX reject=arena-allocation id=%08x bytes=%u",
                    id, (uint32_t)png_chain_total);
        }
        uint64_t t0 = customtex_now_ns();
        bool png_decoded = png_off != HLE_ARENA_FULL &&
            tex_custom_png(png_res_id, png_res_fmt, d.w, d.h, png_w, png_h, depth, levels, faces,
                           png_dst, png_total);
        uint64_t decode_ns = customtex_now_ns() - t0;
        if (png_decoded) {
            t0 = customtex_now_ns();
            tex_custom_png_mip_chain(png_dst, png_w, png_h, png_levels);
            uint64_t mips_ns = customtex_now_ns() - t0;
            g_customtex_decode_ns += decode_ns;
            g_customtex_mips_ns += mips_ns;
            off = png_off;
            dst = png_dst;
            total = (uint32_t)png_chain_total;
            upload_w = png_w;
            upload_h = png_h;
            levels = png_levels;
            custom_png_loaded = true;
            oxfmt = HLE_XFMT_A8R8G8B8;
            ofi = hle_fmt_info(oxfmt);
            hle_log("hakuX-hle-front",
                    "custom PNG texture %08x replaced %ux%u with %ux%u (%u mip levels) (original dump skipped)",
                    id, d.w, d.h, upload_w, upload_h, png_levels);
            /* T0 accounting: one line per replaced texture, plus a summary
             * every 32 — the per-phase numbers are what the device test
             * measures the gain against. */
            uint64_t total_ns = customtex_resolve_ns + customtex_hash_ns + decode_ns + mips_ns;
            g_customtex_total_ns += total_ns;
            if (customtex_count_key(key)) g_customtex_replaced++;
            hle_log("hakuX-hle-front",
                    "CUSTOMTEX timed id=%08x png=%ux%u resolve=%.1fms hash=%.1fms decode=%.1fms mips=%.1fms total=%.1fms (carregadas=%u)",
                    id, png_w, png_h,
                    customtex_resolve_ns / 1e6, customtex_hash_ns / 1e6,
                    decode_ns / 1e6, mips_ns / 1e6, total_ns / 1e6,
                    g_customtex_replaced);
            if (g_customtex_replaced - g_customtex_summary_at >= 32) {
                g_customtex_summary_at = g_customtex_replaced;
                hle_log("hakuX-hle-front",
                        "CUSTOMTEX summary: %u texturas personalizadas carregadas, %.1fms total (resolve %.1fms em %u probes, hash %.1fms, decode %.1fms, mips %.1fms)",
                        g_customtex_replaced, g_customtex_total_ns / 1e6,
                        g_customtex_resolve_ns / 1e6, g_customtex_probes,
                        g_customtex_hash_ns / 1e6, g_customtex_decode_ns / 1e6,
                        g_customtex_mips_ns / 1e6);
            }
        }
    }

    if (png_found && !custom_png_loaded) {
        hle_log("hakuX-hle-front",
                "CUSTOMTEX reject=decode-or-upload id=%08x key_fmt=%x original=%ux%u png=%ux%u",
                id, png_key_fmt, d.w, d.h, png_w, png_h);
    }
texture_ready:
    /* Copy the completed upload into a bounded worker queue; disk I/O stays
     * off the render thread. */
    /* A replacement is not an original game texture: never feed it back into
     * the texture dump, otherwise custom PNGs overwrite the original captures. */
    if (!custom_png_loaded && getenv("HAKUX_TEXTURE_DUMP_DIR") &&
        !hle_tex_dump_submit(key, oxfmt, upload_w, upload_h, depth, levels, faces, dst, total)) {
        hle_log("hakuX-hle-front",
                "TEXDUMP submit-failed id=%08x format=%x size=%ux%u depth=%u levels=%u faces=%u bytes=%u",
                id, oxfmt, upload_w, upload_h, depth, levels, faces, total);
    }
    {   /* debug: HAKUX_HLE_TEXDUMP=<id>, that texture's linear texels once */
        static int64_t want = -2;
        if (want == -2) {
            const char *e = getenv("HAKUX_HLE_TEXDUMP");
            want = e ? atoll(e) : -1;
        }
#ifdef __ANDROID__
        {   /* on demand: a new value of debug.hakux.texdump=<id>, its next upload */
            static HleProp prop;
            char v[PROP_VALUE_MAX];
            if (hle_prop_new(&prop, "debug.hakux.texdump", v) && atoll(v) > 0) {
                want = atoll(v);
            }
        }
#endif
        if (!custom_png_loaded && want == id) {
            want = -1;
            g_autofree char *p = g_strdup_printf("%shle_shadow/tex_%u_f%x_%ux%u_l%u.bin",
                                                 hle_host_base_path(), id, oxfmt, upload_w, upload_h,
                                                 levels);
            g_file_set_contents(p, (const char *)dst, total, NULL);
            hle_log("hakuX-hle-front", "texdump %s (%u bytes)", p, total);
        }
    }
    if (custom_png_loaded) {
        hle_log("hakuX-hle-front", "CUSTOMTEX result=queued-to-vulkan id=%08x size=%ux%u format=%x",
                id, upload_w, upload_h, oxfmt);
    }
    HleCmdTex *c = hle_fe_begin(HLE_OP_TEX, sizeof(*c));
    c->id = id;
    c->xfmt = oxfmt;
    c->w = upload_w;
    c->h = upload_h;
    c->d = depth;
    c->levels = levels;
    c->faces = faces;
    c->arena_off = off;
    c->arena_len = total;
    return true;
}

uint32_t hle_draw_tex_bytes(const uint32_t h5[5])
{
    HleResDesc d;
    HleResInfo ri;
    return hle_res_from_header(h5[0], h5[3], h5[4], &d) && hle_res_info(&d, &ri) ? ri.bytes : 0;
}

uint32_t hle_draw_tex_define(uint32_t id, const uint32_t h5[5], const uint32_t *pal, uint32_t npal,
                             uint32_t *bytes)
{
    HleResDesc d;
    HleResInfo ri;
    if (!tex_desc(h5, &d, &ri)) {
        return 0;
    }
    *bytes = ri.bytes;
    /* The file key for this texture: its guest data address (h5[1] masked
     * to the physical address, the same pa texture() keys the PbTex table
     * by). It is stable across sessions for the same game and texture —
     * the game's allocator puts the same texture at the same address, and
     * a savestate restores guest RAM, so the address is exactly the one
     * the texture was dumped at. The host object id must never name a
     * file: it is a per-session counter (g_pd.next_id, set to 1 only at
     * hle_pbd_start), so the same texture gets a different id whenever
     * the definition order changes — and after a savestate load, when
     * tex_flush() drops the table without resetting the counter, every
     * re-defined texture gets a fresh id past the boot phase's count and
     * no custom PNG ever matches again. */
    uint32_t key = hle_res_data_pa(h5[1]);
    if (d.fmt == HLE_XFMT_YUY2 || d.fmt == HLE_XFMT_UYVY) {
        return yuv_define(id, key, h5, &d) ? id : 0;   /* movies: converted to A8R8G8B8 */
    }
    return tex_define(id, key, h5, &d, &ri, pal, npal) ? id : 0;
}

/* The overlay is not a texture object: the video decoder rewrites it every
 * frame and the back end keeps its own image (HleCmdOverlay). */
uint32_t hle_draw_overlay_upload(const uint32_t h5[5], uint32_t *w, uint32_t *h)
{
    HleResDesc d;
    HleResInfo ri;
    uint32_t pitch;
    if (!hle_res_from_header(h5[0], h5[3], h5[4], &d) || !hle_res_info(&d, &ri) ||
        (d.fmt != HLE_XFMT_YUY2 && d.fmt != HLE_XFMT_UYVY) || d.w < 2 || !d.h) {
        return HLE_ARENA_FULL;
    }
    uint32_t off0 = hle_res_subresource(&d, 0, 0, &pitch);
    const uint8_t *src = hle_pa_ptr(hle_res_data_pa(h5[1]) + off0, pitch * d.h);
    uint8_t *dst;
    uint32_t off = src ? arena_alloc(d.w * d.h * 4, 16, &dst) : HLE_ARENA_FULL;
    if (off != HLE_ARENA_FULL) {
        yuv_convert(src, pitch, d.w, d.h, d.fmt == HLE_XFMT_UYVY, dst);
        *w = d.w;
        *h = d.h;
    }
    return off;
}

/* ---- primitives ---------------------------------------------------------------- */

enum {
    PT_POINTLIST = 1, PT_LINELIST, PT_LINELOOP, PT_LINESTRIP, PT_TRIANGLELIST,
    PT_TRIANGLESTRIP, PT_TRIANGLEFAN, PT_QUADLIST, PT_QUADSTRIP, PT_POLYGON,
};
/* VkPrimitiveTopology (no Vulkan headers here) */
enum { VT_POINTS = 0, VT_LINES = 1, VT_LINE_STRIP = 2, VT_TRIS = 3, VT_TRI_STRIP = 4,
       VT_TRI_FAN = 5 };

uint32_t hle_draw_prim_topology(uint32_t pt)
{
    switch (pt) {
    case PT_POINTLIST:     return VT_POINTS;
    case PT_LINELIST:      return VT_LINES;
    case PT_LINELOOP:
    case PT_LINESTRIP:     return VT_LINE_STRIP;
    case PT_TRIANGLESTRIP:
    case PT_QUADSTRIP:     return VT_TRI_STRIP;    /* same vertex order */
    case PT_TRIANGLEFAN:
    case PT_POLYGON:       return VT_TRI_FAN;
    default:               return VT_TRIS;         /* lists; quads become triangles */
    }
}

uint32_t hle_draw_prim_count(uint32_t pt, uint32_t n)
{
    if (pt == PT_QUADLIST) {
        return n / 4 * 6;
    }
    if (pt == PT_LINELOOP) {
        return n ? n + 1 : 0;
    }
    return n;
}

void hle_draw_prim_indices(uint32_t pt, const uint16_t *in, uint32_t n, uint32_t base,
                           uint16_t *out)
{
#define IN(i) ((uint16_t)((in ? in[i] : (i)) - base))
    if (pt == PT_QUADLIST) {
        for (uint32_t q = 0; q + 3 < n; q += 4) {
            *out++ = IN(q); *out++ = IN(q + 1); *out++ = IN(q + 2);
            *out++ = IN(q); *out++ = IN(q + 2); *out++ = IN(q + 3);
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        *out++ = IN(i);
    }
    if (pt == PT_LINELOOP && n) {
        *out = IN(0);
    }
#undef IN
}

/* ---- render targets ---------------------------------------------------------------- */

void hle_res_upload(uint32_t id, uint32_t pa, uint32_t pitch, uint32_t n,
                    const HleRect *rects, const int32_t (*pts)[2])
{
    uint32_t lo = UINT32_MAX, hi = 0, i = 0;
    while (i < n) {
        const uint32_t i0 = i, i1 = MIN(n, i0 + HLE_CMD_MAX_RECTS);
        uint32_t clo = UINT32_MAX, chi = 0;
        for (i = i0; i < i1; i++) {
            clo = MIN(clo, pa + (uint32_t)MAX(rects[i].y1, 0) * pitch);
            chi = MAX(chi, pa + (uint32_t)MAX(rects[i].y2, 0) * pitch);
        }
        /* guest RAM the GPU can't read (not imported), or rows the CPU
         * rewrote while the GPU read them in place (a first write waited:
         * a CPU-drawn target uploaded every frame made every frame's first
         * write wait for the GPU, Midnight Club 3 ~40 waits a second): the
         * rows, as they are now, through the arena (allocated before the
         * command: a full arena kicks one) */
        uint32_t arena = 0;
        if ((!g_hram.zero_copy || hle_barrier_contended(clo, chi - clo)) && chi > clo) {
            uint8_t *dst;
            const uint8_t *src = hle_pa_ptr(clo, chi - clo);
            uint32_t off = src ? hle_draw_arena_alloc(chi - clo, &dst) : HLE_ARENA_FULL;
            if (off == HLE_ARENA_FULL) {
                continue;                       /* cmd_upload would skip it too */
            }
            memcpy(dst, src, chi - clo);
            arena = off + 1;
        }
        HleCmdUpload *c = hle_fe_begin(HLE_OP_UPLOAD, sizeof(*c));
        c->dst = id;
        c->pa = pa;
        c->pitch = pitch;
        c->lo = clo;
        c->arena = arena;
        for (i = i0; i < i1; i++) {
            c->rect[c->nrects] = rects[i];
            c->x[c->nrects] = pts[i][0];
            c->y[c->nrects++] = pts[i][1];
        }
        hle_fe_commit();
        if (!arena) {
            lo = MIN(lo, clo);
            hi = MAX(hi, chi);
        }
    }
    if (hi > lo) {          /* the GPU reads it at the submission: CPU writes wait */
        hle_barrier_arm(lo, hi - lo, hle_fe_last_value() + 1);
    }
}

uint32_t hle_res_rb_fb(uint32_t len)
{
    uint8_t *p;
    if (g_hram.zero_copy || !len) {
        return 0;
    }
    if (!g_hland.buf) {
        uint32_t off = hle_draw_arena_alloc(len, &p);
        return off == HLE_ARENA_FULL ? 0 : off + 1;
    }
    /* the landing buffer (host-cached): its space is free again once the
     * GPU passes the value, after the landing read it */
    uint32_t off = ring_alloc(&g_hland.alloc, len, 256);
    return off == HLE_ARENA_FULL ? 0 : off + 1;
}

bool hle_res_ram_direct(void)
{
    return g_hram.zero_copy;
}

uint32_t hle_res_land_alloc(uint32_t len)
{
    uint8_t *p;
    if (!len) {
        return 0;
    }
    const uint32_t off = g_hland.buf ? ring_alloc(&g_hland.alloc, len, 256) : hle_draw_arena_alloc(len, &p);
    return off == HLE_ARENA_FULL ? 0 : off + 1;
}

void hle_res_rb_land(HleCmdReadback *rb, uint32_t fb, uint32_t len, uint64_t value)
{
    if (fb && hle_tl_land(value, fb - 1, rb->pa, len)) {
        rb->fb = fb;
        rb->fb_len = len;
    }
}

/* A 32-bit linear colour texture over a D24S8 target's memory reads the
 * depth buffer's bits, as the NV2A's memory holds them (Conker's glow mask:
 * its depth buffer as R8G8B8A8, the stencil in alpha). */
static const struct { uint8_t xfmt, map[4]; } k_zread[] = {     /* word bytes per channel */
    { HLE_XFMT_LIN_A8R8G8B8, { 2, 1, 0, 3 } }, { HLE_XFMT_LIN_X8R8G8B8, { 2, 1, 0, 4 } },
    { HLE_XFMT_LIN_A8B8G8R8, { 0, 1, 2, 3 } }, { HLE_XFMT_LIN_B8G8R8A8, { 1, 2, 3, 0 } },
    { HLE_XFMT_LIN_R8G8B8A8, { 3, 2, 1, 0 } },
};

bool hle_res_zread_map(uint32_t xfmt, uint8_t map[4])
{
    for (unsigned k = 0; k < ARRAY_SIZE(k_zread); k++) {
        if (k_zread[k].xfmt == xfmt) {
            memcpy(map, k_zread[k].map, 4);
            return true;
        }
    }
    return false;
}
