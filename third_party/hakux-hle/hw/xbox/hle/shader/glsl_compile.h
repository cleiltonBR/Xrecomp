/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. Unmodified except this provenance header. */
/*
 * hakuX HLE GPU — GLSL 4.50 -> SPIR-V 1.6 (Vulkan 1.3), or 1.3 (Vulkan 1.1),
 * via glslang C API.
 */
#ifndef HW_XBOX_HLE_SHADER_GLSL_COMPILE_H
#define HW_XBOX_HLE_SHADER_GLSL_COMPILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The device is below Vulkan 1.3 (vk/vkdev.c, HleCaps.vk13 off): SPIR-V 1.3
 * for Vulkan 1.1, cached apart (vk/pcache.c). Set before the first compile. */
extern bool g_hle_glsl_vk11;

typedef enum HleShaderStage {
    HLE_SHADER_VERTEX = 0,
    HLE_SHADER_FRAGMENT = 1,
    HLE_SHADER_COMPUTE = 2,
} HleShaderStage;

void hle_glsl_init(void);
void hle_glsl_finalize(void);
/* Optional in-memory GLSL include resolver. The returned data must remain
 * valid until compilation returns; set *length to its byte length. */
typedef const char *(*HleShaderIncludeFn)(void *ctx, const char *name,
                                          size_t *length);

/* Returns g_malloc'd SPIR-V words (free with g_free) or NULL; logs errors
 * with tag hakuX-hle-glsl. */
uint32_t *hle_glsl_compile(HleShaderStage stage, const char *src,
                           size_t *nwords);
uint32_t *hle_glsl_compile_with_includes(HleShaderStage stage, const char *src,
                                        HleShaderIncludeFn include, void *ctx,
                                        size_t *nwords);

#endif
