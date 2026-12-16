/* The Vulkan render back end for the pushbuffer executor (nv2a_vk.c).
 * Phase 1: Android only, selected with RECOMP_GPU=vulkan (or "vk"). */
#ifndef XBOXRECOMP_NV2A_VK_H
#define XBOXRECOMP_NV2A_VK_H

#include <stdint.h>

/* With RECOMP_GPU=vulkan, probe Vulkan -- through the custom driver the
 * RECOMP_VK_DRIVER_* environment selects (a Turnip build, opened exactly as
 * the N64 Vulkan RDP opens it), else the system driver -- and, when a
 * device with a graphics queue answers, register the Vulkan back end with
 * the executor and return 1. The instance and device the probe created are
 * the ones the back end draws with.
 *
 * Any other RECOMP_GPU value: return 0 without a word (the GL back end's
 * selection is then the presenter's next step). Vulkan asked for but not
 * usable (no driver, no device, not Android): log why, rewrite RECOMP_GPU
 * to "gles" so the presenter's fall-back installs the GLES back end, and
 * return 0. Call before the title submits work, from any thread; the back
 * end's callbacks arrive on the executor thread. */
int nv2a_vk_install_from_env(void);

/* The vkGetInstanceProcAddr both Vulkan renderers share (v24, hakuX
 * transplant): the selected custom driver's (Turnip, opened once --
 * trial marker and all -- and cached) or the system driver's, NULL
 * when neither loads. *custom (when given) says the custom driver is
 * the one returned. nv2a_vk_install_from_env probes through the same
 * cached open, so the driver is opened exactly once however the
 * transplant and this back end order their starts; the install still
 * owns the trial marker's outcome (vkd_done). Before this, the
 * transplant's host loader dlopened libvulkan.so itself and would
 * have drawn on the system driver while the plate said Turnip. */
void *nv2a_vk_shared_gipa(int *custom);

/* v25: the transplant's gates/log around the shared loader. A custom
 * driver is selected (RECOMP_VK_DRIVER_DIR, not forced system); its id
 * once the open was tried ("" before); and closing the trial marker
 * when the transplant -- not this back end -- is the one that proved
 * the driver by creating its device. */
int nv2a_vk_custom_selected(void);
const char *nv2a_vk_shared_driver_id(void);
void nv2a_vk_shared_driver_done(const char *status);

/* Cull/front-face mapping, pure so a host test can pin it
 * (tests/nv2a_vk_cull). The return values are the VkFrontFace /
 * VkCullModeFlagBits values (nv2a_vk.c static-asserts that), so this
 * header needs no Vulkan headers.
 *
 * Orientation, guest -> clip -> framebuffer. Guest surface pixels are
 * y-down (row 0 at the top) and the title's SET_FRONT_FACE declares the
 * front winding as seen on that surface: 0x900 clockwise, 0x901
 * counter-clockwise (the GL enum values, nv2a_backend.h). Both back ends'
 * vertex shaders use the same clip formula,
 *   ndc = (2x/W - 1, 2y/H - 1),
 * and a plain positive-height viewport at (0,0), so the framebuffer /
 * window coordinate of a vertex is numerically (x, y) in both APIs. The
 * APIs differ only in how that coordinate pair is read: GL window space
 * is y-up, so a triangle the title sees clockwise has positive signed
 * area there and GL calls it counter-clockwise -- nv2a_gl.c must invert
 * (glFrontFace(title == CCW ? GL_CW : GL_CCW)). Vulkan framebuffer space
 * is y-down, exactly like the guest surface, so the same triangle still
 * appears clockwise and Vulkan must NOT invert: title CCW (0x901) is
 * VK_FRONT_FACE_COUNTER_CLOCKWISE, title CW (0x900, and anything else,
 * mirroring the GL test) is VK_FRONT_FACE_CLOCKWISE. Copying the GL
 * inversion into Vulkan (v18/v19) culled the front faces and showed
 * interiors/backs instead. There is no compensating flip elsewhere to
 * preserve: viewport height is positive, scissor/clear rects use guest
 * clip coordinates directly, and read-back/present copy row 0 first in
 * both back ends.
 *
 * Cull face is semantic (front/back), not an orientation, so it maps
 * straight across once frontFace is right: 0x404 front, 0x405 back,
 * 0x408 both; disabled or an unknown face culls nothing. */
static inline int nv2a_vk_front_face(uint32_t title_front_face)
{
    /* 0 = VK_FRONT_FACE_COUNTER_CLOCKWISE, 1 = VK_FRONT_FACE_CLOCKWISE */
    return title_front_face == 0x901u ? 0 : 1;
}

static inline int nv2a_vk_cull_mode(int cull_enable, uint32_t cull_face)
{
    /* VkCullModeFlagBits: 0 none, 1 front, 2 back, 3 front+back */
    if (!cull_enable)
        return 0;
    if (cull_face == 0x404u)
        return 1;
    if (cull_face == 0x405u)
        return 2;
    if (cull_face == 0x408u)
        return 3;
    return 0;
}

/* ---- v21 pure policy helpers (host-tested, tests/nv2a_vk_cull) ---------- */

/* A depth texture format (shadow map): NV097 colour codes 0x2A-0x31
 * (nv2a_gl.c shadow_kind: DEPTH_X8_Y24 / DEPTH_Y16, fixed and float,
 * swizzled and linear). The Vulkan back end has no depth sampler yet, so
 * such a stage reads white -- the CPU path's answer -- instead of decoding
 * stale depth bytes as colour. */
static inline int nv2a_vk_is_shadow_format(uint32_t color)
{
    return color >= 0x2Au && color <= 0x31u;
}

/* The signed-channel nibble one stage contributes to the pixel UBO,
 * mirroring nv2a_gl_shader.c's tex_signed rule: only a PROJECT2D/3D/CUBEMAP
 * stage (modes 1-3) with a real texture bound, and never a stage another
 * stage reads as its bump-env source (the bump fetch reads the raw texel;
 * signing it first double-converts). A stage without a texture reads white
 * in the shader, and s8(white) is ~0 -- black -- so present gates it too.
 * filter is SET_TEXTURE_FILTER; its top nibble is the signed mask. */
static inline uint32_t nv2a_vk_signed_nibble(uint32_t mode, int present,
                                             int is_bump_source,
                                             uint32_t filter)
{
    if (mode < 1u || mode > 3u || !present || is_bump_source)
        return 0;
    return (filter >> 28) & 15u;
}

/* Texture cache key: everything that changes what the guest bytes decode
 * to. Cube/depth/levels joined in v21 -- without them a cube face, a volume
 * slice count or a mip count change at the same address hit the stale 2D
 * entry (nv2a_gl.c keys on all three). */
typedef struct {
    uint32_t offset, color, width, height, pitch, palette;
    uint32_t cube, depth, levels;
} Nv2aVkTexKey;

static inline int nv2a_vk_tex_key_eq(const Nv2aVkTexKey *a,
                                     const Nv2aVkTexKey *b)
{
    return a->offset == b->offset && a->color == b->color
        && a->width == b->width && a->height == b->height
        && a->pitch == b->pitch && a->palette == b->palette
        && a->cube == b->cube && a->depth == b->depth
        && a->levels == b->levels;
}

static inline uint32_t nv2a_vk_tex_slot(const Nv2aVkTexKey *k, uint32_t mask)
{
    uint32_t h = (k->offset >> 7) ^ (k->offset >> 19) ^ k->color * 0x9E37u
               ^ k->width * 31u ^ k->height * 131u ^ k->pitch
               ^ k->palette * 17u ^ k->cube * 0x85EBu ^ k->depth * 0x27D4u
               ^ k->levels * 0x1657u;
    return h & mask;
}

/* Read-back dedup policy. Every colour write into a target bumps its
 * version (a global serial, as nv2a_gl.c's s_rt_serial); a write-back
 * records the version it put in guest memory. A sampled texture that
 * overlaps the target needs a write-back only when the target is dirty
 * AND its version moved since the last write-back -- never once per
 * tex_get for the same unchanged pixels. A cached texture upload is
 * current while the newest overlapping target version is no newer than
 * the serial the upload was made at (nv2a_gl.c tex_gpu_overlap). */
static inline int nv2a_vk_rt_needs_writeback(int dirty, uint32_t version,
                                             uint32_t written_version)
{
    return dirty && version != written_version;
}

static inline int nv2a_vk_tex_upload_current(uint32_t overlap_serial,
                                             uint32_t upload_serial)
{
    return overlap_serial <= upload_serial;
}

/* Mip levels to generate for a w x h texture the title stored `levels`
 * for: the full chain down to 1x1, capped by what the title declared
 * (levels 0/1 = level 0 only). Generated by blit from level 0, so the
 * guest's own smaller levels are not read -- same picture, standard
 * box filter. */
static inline uint32_t nv2a_vk_mip_levels(uint32_t w, uint32_t h,
                                          uint32_t levels)
{
    uint32_t n = 1, m = w > h ? w : h;
    if (levels < 2u || !w || !h)
        return 1;
    while (m > 1u) {
        m >>= 1;
        n++;
    }
    return n < levels ? n : levels;
}


/* ---- v22 pure policy helpers (host-tested, tests/nv2a_vk_cull) ----------
 * Adapted following the hakuX Vulkan renderer's pixel semantics
 * (cleiltonBR/hakuX, branch feature/sgsr2-build420, commit a6183db,
 * shader/psh.c + kelvin.c as the reference, checked against the GLES
 * oracle nv2a_gl.c), GPL-3.0-or-later; see NOTICE. */

/* Do guest spans [a, a+ab) and [b, b+bb) overlap? Feedback is a span
 * question, not an address-equality one: a texture that partially
 * overlaps the surface being drawn (or a directly sampled target that
 * overlaps it) is a feedback loop even when the base addresses differ. */
static inline int nv2a_vk_span_overlap(uint32_t a, uint32_t ab,
                                       uint32_t b, uint32_t bb)
{
    return ab && bb && a < b + bb && b < a + ab;
}

/* NV097 address mode -> VkSamplerAddressMode value (REPEAT 0,
 * MIRRORED_REPEAT 1, CLAMP_TO_EDGE 2, CLAMP_TO_BORDER 3). Mode 4 is
 * clamp-to-border only when FORMAT selects the border colour
 * (border_color flag), exactly nv2a_gl.c wrap_mode; without the flag it
 * is clamp-to-edge. v21 mapped 4 to clamp-to-edge always, smearing the
 * edge texel across additive quads whose UVs leave [0,1]. */
static inline int nv2a_vk_address_mode(uint32_t addr, int border_color)
{
    switch (addr) {
    case 1: return 0;                 /* wrap */
    case 2: return 1;                 /* mirror */
    case 4: return border_color ? 3 : 2;
    default: return 2;                /* 0, 3 clamp, anything else */
    }
}

/* Nearest core VkBorderColor (float variants: FLOAT_TRANSPARENT_BLACK 0,
 * FLOAT_OPAQUE_BLACK 2, FLOAT_OPAQUE_WHITE 4) for a title border colour
 * 0xAARRGGBB, when VK_EXT_custom_border_color is unavailable. Clamp-to-
 * border with the nearest enum still stops the edge-texel smear; the
 * exact colour needs the extension. */
static inline int nv2a_vk_border_enum(uint32_t argb)
{
    static const uint8_t cand[3][4] = {
        { 0, 0, 0, 0 }, { 0, 0, 0, 255 }, { 255, 255, 255, 255 }
    };
    static const int val[3] = { 0, 2, 4 };
    uint8_t c[4];
    int i, j, best = 0;
    uint32_t best_d = 0xFFFFFFFFu;

    c[0] = (uint8_t)(argb >> 16); c[1] = (uint8_t)(argb >> 8);
    c[2] = (uint8_t)argb;         c[3] = (uint8_t)(argb >> 24);
    for (i = 0; i < 3; i++) {
        uint32_t d = 0;
        for (j = 0; j < 4; j++) {
            int diff = (int)c[j] - (int)cand[i][j];
            d += (uint32_t)(diff * diff);
        }
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return val[best];
}

/* LOD bias / clamps quantised to sixteenths for the sampler cache key:
 * the title's 5.8 / 4.8 fields would otherwise mint a sampler per
 * distinct value and fill the cache (v21 then silently returned
 * samplers[0], clamp/nearest, for everything). 1/16 of a mip level is
 * below what the picture can show. */
static inline int32_t nv2a_vk_lod16(float v)
{
    int32_t q = (int32_t)(v * 16.0f + (v >= 0.0f ? 0.5f : -0.5f));
    if (q < -256) q = -256;
    if (q > 256) q = 256;
    return q;
}

/* SET_TEXTURE_CONTROL0 LOD clamps (MIN bits 18-29, MAX bits 6-17, 4.8
 * fixed point; nv2a_gl.c tex_bind) as quantised sixteenths. control0 0
 * (a back-end-built struct, or a title that never set it) means no
 * clamp: 0 .. levels-1, not max 0. */
static inline void nv2a_vk_lod_clamp(uint32_t control0, uint32_t levels,
                                     int32_t *min16, int32_t *max16)
{
    if (!control0) {
        *min16 = 0;
        *max16 = levels > 1 ? (int32_t)(levels - 1) * 16 : 0;
        return;
    }
    *min16 = nv2a_vk_lod16((float)((control0 >> 18) & 0xFFFu) / 256.0f);
    *max16 = nv2a_vk_lod16((float)((control0 >> 6) & 0xFFFu) / 256.0f);
    if (*max16 < *min16)
        *max16 = *min16;
}

/* Mipmap mode from SET_TEXTURE_FILTER's MIN field (nv2a_gl.c
 * tex_min_filter): 3 BOX_NEARESTLOD / 4 TENT_NEARESTLOD pick the nearest
 * level, 5 BOX_TENT_LOD / 6 TENT_TENT_LOD interpolate levels. v21 always
 * used LINEAR. Returns 1 for linear-between-levels. */
static inline int nv2a_vk_mip_linear(uint32_t min_filter)
{
    return min_filter == 5u || min_filter == 6u;
}

/* Green-dominant sample for the present histogram: a neon-green plateau
 * (the v20/v21 symptom) separated from a merely green scene. */
static inline int nv2a_vk_green_dominant(uint32_t r, uint32_t g, uint32_t b)
{
    return g > r + 32u && g > b + 32u;
}

#endif
