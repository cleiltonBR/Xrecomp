/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle/tex/tex_dump.h), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. Unmodified except this provenance header. */
#ifndef HW_XBOX_HLE_TEX_DUMP_H
#define HW_XBOX_HLE_TEX_DUMP_H

#include <stdbool.h>
#include <stdint.h>

/* Copies the converted upload into a bounded background queue. The caller
 * never waits for filesystem I/O; false means dumping is disabled/full. */
bool hle_tex_dump_submit(uint32_t id, uint32_t format, uint32_t width, uint32_t height,
                         uint32_t depth, uint32_t levels, uint32_t faces,
                         const void *pixels, uint32_t size);

/* Content fingerprint of an upload buffer: FNV-1a (64-bit) over the format,
 * dimensions and every pixel byte, plus CRC32 over the pixels. This is the
 * same fingerprint the dump worker uses to spot identical textures, so a
 * hash recorded at dump time can be compared with one computed at define
 * time. When crc_out is NULL the CRC32 is skipped. */
void hle_tex_content_hash(uint32_t format, uint32_t width, uint32_t height,
                         const void *pixels, uint32_t size,
                         uint64_t *hash_out, uint32_t *crc_out);

/* Wait until all queued and in-flight texture files have been written. */
void hle_tex_dump_flush(void);

#endif

