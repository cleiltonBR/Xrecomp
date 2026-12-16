/*
 * Vulkan cull/front-face mapping (nv2a_vk.h) against the GLES oracle
 * (nv2a_gl.c) and against the geometry both back ends share.
 *
 * Guest surface pixels are y-down; SET_FRONT_FACE declares the front
 * winding as seen there (0x900 CW, 0x901 CCW). Both vertex shaders emit
 * ndc = (2x/W - 1, 2y/H - 1) into a positive-height viewport at (0,0),
 * so window/framebuffer coordinates are numerically (x, y). GL window
 * space is y-up: positive signed area reads counter-clockwise there, so
 * GL inverts the title value. Vulkan framebuffer space is y-down like
 * the guest surface: positive signed area appears clockwise, so Vulkan
 * must not invert. v18/v19 copied the GL inversion into Vulkan and
 * culled the front faces (interiors/backs showed instead).
 *
 * For every title front face x cull face x triangle winding, the
 * Vulkan decision must equal the GL decision and the semantic one
 * (a front triangle is culled exactly when cull is front/both).
 */
#include <stdint.h>
#include <stdio.h>

#include "nv2a_vk.h"

#define TITLE_CW 0x900u
#define TITLE_CCW 0x901u
#define CULL_FRONT 0x404u
#define CULL_BACK 0x405u
#define CULL_BOTH 0x408u

/* Signed area x2 (shoelace) of a triangle in (x, y) coordinates. */
static double area2(const double p[3][2])
{
    return (p[0][0] * p[1][1] - p[1][0] * p[0][1])
         + (p[1][0] * p[2][1] - p[2][0] * p[1][1])
         + (p[2][0] * p[0][1] - p[0][0] * p[2][1]);
}

/* Is this guest triangle front-facing for the title? On the y-down
 * surface a visually clockwise triangle has positive shoelace area. */
static int guest_front(const double tri[3][2], uint32_t title_front)
{
    return title_front == TITLE_CCW ? area2(tri) < 0 : area2(tri) > 0;
}

/* GL oracle (nv2a_gl.c): glFrontFace inverts the title value; in y-up
 * window coordinates positive area is counter-clockwise. */
static int gl_front(const double tri[3][2], uint32_t title_front)
{
    int gl_ccw = title_front != TITLE_CCW;   /* ff = CCW ? GL_CW : GL_CCW */
    return gl_ccw ? area2(tri) > 0 : area2(tri) < 0;
}

/* Vulkan: frontFace from the mapping under test; in y-down framebuffer
 * coordinates positive area appears clockwise. */
static int vk_front(const double tri[3][2], uint32_t title_front)
{
    int vk_clockwise = nv2a_vk_front_face(title_front) == 1;
    return vk_clockwise ? area2(tri) > 0 : area2(tri) < 0;
}

static int culled(int front, int cull_mode)
{
    /* VkCullModeFlagBits / GL cull face, semantic: 1 front, 2 back, 3 both */
    return cull_mode == 3 || (cull_mode == 1 && front)
        || (cull_mode == 2 && !front);
}

/* v21 policy helpers (nv2a_vk.h): signed nibble, shadow formats, texture
 * cache key, read-back dedup and mip levels. */
static int test_v21_policy(void)
{
    int fails = 0, checks = 0;
    uint32_t mode;
    int present, bump;

    /* Signed: only modes 1-3, present, not a bump source. */
    for (mode = 0; mode <= 18; mode++)
        for (present = 0; present <= 1; present++)
            for (bump = 0; bump <= 1; bump++) {
                uint32_t want = (mode >= 1 && mode <= 3 && present && !bump)
                                    ? 0xAu : 0u;
                uint32_t got = nv2a_vk_signed_nibble(mode, present, bump,
                                                     0xA0000000u);
                checks++;
                if (got != want) {
                    printf("FAIL signed mode=%u present=%d bump=%d: %u"
                           " want %u\n", mode, present, bump, got, want);
                    fails++;
                }
            }
    /* The nibble is the filter's top four bits, nothing else. */
    checks++;
    if (nv2a_vk_signed_nibble(1, 1, 0, 0x5FFFFFFFu) != 5u) {
        printf("FAIL signed nibble extraction\n");
        fails++;
    }

    /* Shadow formats: exactly 0x2A-0x31. */
    {
        uint32_t c;
        for (c = 0; c < 0x40; c++) {
            checks++;
            if (nv2a_vk_is_shadow_format(c) != (c >= 0x2A && c <= 0x31)) {
                printf("FAIL shadow format 0x%x\n", c);
                fails++;
            }
        }
    }

    /* Cache key: cube/depth/levels each split the entry. */
    {
        Nv2aVkTexKey a = { 0x1000, 0x06, 256, 256, 0, 0, 0, 0, 1 };
        Nv2aVkTexKey b = a;
        checks++;
        if (!nv2a_vk_tex_key_eq(&a, &b)) {
            printf("FAIL tex key equal\n");
            fails++;
        }
        b.cube = 1;
        checks++;
        if (nv2a_vk_tex_key_eq(&a, &b)) {
            printf("FAIL tex key cube\n");
            fails++;
        }
        b = a; b.depth = 8;
        checks++;
        if (nv2a_vk_tex_key_eq(&a, &b)) {
            printf("FAIL tex key depth\n");
            fails++;
        }
        b = a; b.levels = 5;
        checks++;
        if (nv2a_vk_tex_key_eq(&a, &b)) {
            printf("FAIL tex key levels\n");
            fails++;
        }
        b = a; b.offset = 0x2000;
        checks++;
        if (nv2a_vk_tex_key_eq(&a, &b)) {
            printf("FAIL tex key offset\n");
            fails++;
        }
    }

    /* Read-back dedup sequences: write, sample (write-back), sample
     * again (nothing), write again (write-back), present without a
     * guest store (still dirty, same version: one write-back), then
     * clean. The texture upload is current until a newer RT version. */
    {
        uint32_t version = 0, written = 0, upload_serial = 0;
        int dirty = 0, writebacks = 0, i;
        /* 20 samples of an unchanged target: at most one write-back. */
        dirty = 1; version = 7;
        for (i = 0; i < 20; i++)
            if (nv2a_vk_rt_needs_writeback(dirty, version, written)) {
                writebacks++;
                written = version;
                dirty = 0;
            }
        checks++;
        if (writebacks != 1) {
            printf("FAIL dedup unchanged: %d writebacks want 1\n",
                   writebacks);
            fails++;
        }
        /* A new colour write re-arms exactly one. */
        dirty = 1; version = 8;
        checks++;
        if (!nv2a_vk_rt_needs_writeback(dirty, version, written)) {
            printf("FAIL dedup rewritten\n");
            fails++;
        }
        written = version; dirty = 0;
        /* Present by host_px leaves dirty set with the written version
         * behind: the on-demand write-back still fires once. */
        dirty = 1; version = 9;
        checks++;
        if (!nv2a_vk_rt_needs_writeback(dirty, version, written)) {
            printf("FAIL dedup after host present\n");
            fails++;
        }
        written = version;
        checks++;
        if (nv2a_vk_rt_needs_writeback(dirty, version, written)) {
            printf("FAIL dedup same version twice\n");
            fails++;
        }
        /* Upload currency against the overlap serial. */
        upload_serial = 9;
        checks += 3;
        if (!nv2a_vk_tex_upload_current(9, upload_serial)
            || !nv2a_vk_tex_upload_current(3, upload_serial)
            || nv2a_vk_tex_upload_current(10, upload_serial)) {
            printf("FAIL upload serial currency\n");
            fails++;
        }
    }

    /* Mip levels: capped by the declared count and the full chain. */
    checks += 6;
    if (nv2a_vk_mip_levels(256, 256, 1) != 1
        || nv2a_vk_mip_levels(256, 256, 0) != 1
        || nv2a_vk_mip_levels(256, 256, 9) != 9
        || nv2a_vk_mip_levels(256, 256, 20) != 9
        || nv2a_vk_mip_levels(640, 480, 4) != 4
        || nv2a_vk_mip_levels(1, 1, 4) != 1) {
        printf("FAIL mip levels\n");
        fails++;
    }

    if (!fails)
        printf("nv2a_vk_cull v21 policy: OK (%d checks)\n", checks);
    return fails;
}

/* v22 policy helpers (nv2a_vk.h): feedback span overlap, border address
 * mode + nearest enum, LOD quantisation/clamps, mipmap mode, green
 * dominance. */
static int test_v22_policy(void)
{
    int fails = 0, checks = 0;
    int32_t lo, hi;

    /* Span overlap: exact, partial both ways, adjacent, disjoint, empty. */
    checks += 8;
    if (!nv2a_vk_span_overlap(0x1000, 0x100, 0x1000, 0x100)
        || !nv2a_vk_span_overlap(0x1000, 0x100, 0x1080, 0x100)
        || !nv2a_vk_span_overlap(0x1080, 0x100, 0x1000, 0x100)
        || !nv2a_vk_span_overlap(0x1000, 0x1000, 0x1400, 0x10)
        || nv2a_vk_span_overlap(0x1000, 0x100, 0x1100, 0x100)
        || nv2a_vk_span_overlap(0x1100, 0x100, 0x1000, 0x100)
        || nv2a_vk_span_overlap(0x1000, 0, 0x1000, 0x100)
        || nv2a_vk_span_overlap(0x1000, 0x100, 0x1000, 0)) {
        printf("FAIL span overlap\n");
        fails++;
    }

    /* Address modes (VkSamplerAddressMode values): border only with the
     * FORMAT border-colour flag, as nv2a_gl.c wrap_mode. */
    checks += 10;
    if (nv2a_vk_address_mode(1, 0) != 0 || nv2a_vk_address_mode(2, 0) != 1
        || nv2a_vk_address_mode(3, 0) != 2 || nv2a_vk_address_mode(0, 0) != 2
        || nv2a_vk_address_mode(4, 1) != 3 || nv2a_vk_address_mode(4, 0) != 2
        || nv2a_vk_address_mode(4, 7) != 3 || nv2a_vk_address_mode(9, 1) != 2
        || nv2a_vk_address_mode(1, 1) != 0
        || nv2a_vk_address_mode(3, 1) != 2) {
        printf("FAIL address mode\n");
        fails++;
    }

    /* Nearest border enum (float transparent/opaque black/white). */
    checks += 6;
    if (nv2a_vk_border_enum(0x00000000u) != 0
        || nv2a_vk_border_enum(0xFF000000u) != 2
        || nv2a_vk_border_enum(0xFFFFFFFFu) != 4
        || nv2a_vk_border_enum(0xFF101010u) != 2
        || nv2a_vk_border_enum(0xFFF0F0F0u) != 4
        || nv2a_vk_border_enum(0x20000000u) != 0) {
        printf("FAIL border enum\n");
        fails++;
    }

    /* LOD quantisation to sixteenths, clamped. */
    checks += 7;
    if (nv2a_vk_lod16(0.0f) != 0 || nv2a_vk_lod16(1.0f) != 16
        || nv2a_vk_lod16(-0.5f) != -8 || nv2a_vk_lod16(0.03f) != 0
        || nv2a_vk_lod16(0.04f) != 1 || nv2a_vk_lod16(100.0f) != 256
        || nv2a_vk_lod16(-100.0f) != -256) {
        printf("FAIL lod16\n");
        fails++;
    }

    /* CONTROL0 clamps: 0 = unclamped; MIN 1.0 (256<<18) MAX 3.0 (768<<6);
     * inverted clamps collapse to min. */
    checks += 4;
    nv2a_vk_lod_clamp(0, 5, &lo, &hi);
    if (lo != 0 || hi != 64) { printf("FAIL lod clamp 0\n"); fails++; }
    nv2a_vk_lod_clamp(0, 1, &lo, &hi);
    if (lo != 0 || hi != 0) { printf("FAIL lod clamp 1 level\n"); fails++; }
    nv2a_vk_lod_clamp((256u << 18) | (768u << 6), 9, &lo, &hi);
    if (lo != 16 || hi != 48) { printf("FAIL lod clamp 1..3\n"); fails++; }
    nv2a_vk_lod_clamp((768u << 18) | (256u << 6), 9, &lo, &hi);
    if (lo != 48 || hi != 48) { printf("FAIL lod clamp inverted\n"); fails++; }

    /* Mipmap mode from MIN filter; green dominance. */
    checks += 9;
    if (nv2a_vk_mip_linear(3) || nv2a_vk_mip_linear(4)
        || !nv2a_vk_mip_linear(5) || !nv2a_vk_mip_linear(6)
        || nv2a_vk_mip_linear(2)
        || !nv2a_vk_green_dominant(0, 255, 0)
        || nv2a_vk_green_dominant(100, 120, 100)
        || nv2a_vk_green_dominant(230, 255, 0)
        || nv2a_vk_green_dominant(0, 32, 0)) {
        printf("FAIL mip linear / green dominant\n");
        fails++;
    }

    if (!fails)
        printf("nv2a_vk_cull v22 policy: OK (%d checks)\n", checks);
    return fails;
}

int main(void)
{
    /* One visually clockwise (y-down) and one counter-clockwise guest
     * triangle, plus a sliver and a full-screen quad half. */
    static const double tris[][3][2] = {
        { { 100, 100 }, { 300, 100 }, { 100, 300 } },   /* CW on surface */
        { { 100, 100 }, { 100, 300 }, { 300, 100 } },   /* CCW */
        { { 0, 0 }, { 640, 0 }, { 640, 480 } },         /* CW */
        { { 0, 0 }, { 0, 480 }, { 640, 480 } },         /* CCW */
        { { 10, 470 }, { 12, 470 }, { 11, 460 } },      /* CCW sliver */
    };
    static const uint32_t fronts[] = { TITLE_CW, TITLE_CCW };
    static const uint32_t cull_faces[] = { CULL_FRONT, CULL_BACK, CULL_BOTH };
    size_t t, f, c;
    int fails = 0, checks = 0;

    /* The mapping itself: no inversion. */
    if (nv2a_vk_front_face(TITLE_CCW) != 0
        || nv2a_vk_front_face(TITLE_CW) != 1) {
        printf("FAIL front_face mapping: CCW->%d CW->%d (want 0/1)\n",
               nv2a_vk_front_face(TITLE_CCW), nv2a_vk_front_face(TITLE_CW));
        fails++;
    }
    if (nv2a_vk_cull_mode(1, CULL_FRONT) != 1
        || nv2a_vk_cull_mode(1, CULL_BACK) != 2
        || nv2a_vk_cull_mode(1, CULL_BOTH) != 3
        || nv2a_vk_cull_mode(0, CULL_BACK) != 0
        || nv2a_vk_cull_mode(1, 0) != 0
        || nv2a_vk_cull_mode(1, 0x999) != 0) {
        printf("FAIL cull_mode mapping\n");
        fails++;
    }

    for (t = 0; t < sizeof tris / sizeof tris[0]; t++)
        for (f = 0; f < sizeof fronts / sizeof fronts[0]; f++) {
            int guest = guest_front(tris[t], fronts[f]);
            if (gl_front(tris[t], fronts[f]) != guest) {
                printf("FAIL oracle: GL front != guest front (tri %zu)\n", t);
                fails++;
            }
            if (vk_front(tris[t], fronts[f]) != guest) {
                printf("FAIL Vulkan front != guest front (tri %zu,"
                       " title %s)\n", t,
                       fronts[f] == TITLE_CCW ? "CCW" : "CW");
                fails++;
            }
            for (c = 0; c < sizeof cull_faces / sizeof cull_faces[0]; c++) {
                int mode = nv2a_vk_cull_mode(1, cull_faces[c]);
                int want = culled(guest, mode);
                checks++;
                if (culled(vk_front(tris[t], fronts[f]), mode) != want
                    || culled(gl_front(tris[t], fronts[f]), mode) != want) {
                    printf("FAIL cull decision tri %zu title %s cull 0x%x\n",
                           t, fronts[f] == TITLE_CCW ? "CCW" : "CW",
                           cull_faces[c]);
                    fails++;
                }
            }
            /* Culling disabled keeps everything. */
            checks++;
            if (culled(vk_front(tris[t], fronts[f]),
                       nv2a_vk_cull_mode(0, CULL_BACK))) {
                printf("FAIL disabled cull dropped tri %zu\n", t);
                fails++;
            }
        }

    fails += test_v21_policy();
    fails += test_v22_policy();
    if (fails) {
        printf("nv2a_vk_cull: %d failure(s)\n", fails);
        return 1;
    }
    printf("nv2a_vk_cull: OK (%d cull decisions, GL == Vulkan == guest)\n",
           checks);
    return 0;
}
