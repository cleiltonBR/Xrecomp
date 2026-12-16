/*
 * XRecomp side of the hakuX transplant (v24): the named stubs the
 * vendored renderer core (third_party/hakux-hle, cleiltonBR/hakuX
 * a6183db, GPL-3.0-or-later) links against where hakuX features are
 * deliberately not transplanted. Each stub says what it replaces and
 * why; none of them fakes a result the renderer would draw with.
 *
 *  - tex/tex_dump.c (custom-texture dump): a hakuX feature, not
 *    renderer core. Submit reports "disabled" (the header's own
 *    contract for false), flush is a no-op, and the content hash is
 *    the real FNV-1a/CRC32 the header documents, because pbres.c
 *    compares hashes it computed itself.
 *  - core/title.c (hle_title_start/stop/in_lib): the title lifecycle
 *    of hakuX's kernel/loader. XRecomp's executor owns the title;
 *    the draw phase will start push-buffer mode from the executor,
 *    not from a title probe. in_lib answers false (diagnostics only:
 *    hitch.c labels a stalled PC "title" instead of "D3D").
 *  - native/state buffer/record code: the generic half of hakuX's
 *    savestate sections (see native/state/state.h here), implemented
 *    for real so pb/pbstate.c's PBD section serialises and restores
 *    byte-exactly when the draw phase wires it to XRecomp's save
 *    state. Field order/widths follow the .def tables; a field is
 *    stored at its element size, records recurse.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hw/xbox/hle/tex/tex_dump.h"
#include "native/state/state.h"

/* ---- tex_dump: disabled, honestly ---------------------------------------- */

bool hle_tex_dump_submit(uint32_t id, uint32_t format, uint32_t width,
                         uint32_t height, uint32_t depth, uint32_t levels,
                         uint32_t faces, const void *pixels, uint32_t size)
{
    (void)id; (void)format; (void)width; (void)height; (void)depth;
    (void)levels; (void)faces; (void)pixels; (void)size;
    return false;               /* dumping disabled in the transplant */
}

void hle_tex_dump_flush(void)
{
}

void hle_tex_content_hash(uint32_t format, uint32_t width, uint32_t height,
                          const void *pixels, uint32_t size,
                          uint64_t *hash_out, uint32_t *crc_out)
{
    /* FNV-1a 64 over format, dimensions and every pixel byte (the
     * header's documented fingerprint). */
    uint64_t h = 1469598103934665603ull;
    const uint32_t head[3] = { format, width, height };
    const uint8_t *p = (const uint8_t *)pixels;
    uint32_t i;
    size_t j;

    for (j = 0; j < sizeof head; j++) {
        h ^= ((const uint8_t *)head)[j];
        h *= 1099511628211ull;
    }
    for (i = 0; i < size; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    if (hash_out)
        *hash_out = h;
    if (crc_out) {
        uint32_t crc = 0xFFFFFFFFu;
        for (i = 0; i < size; i++) {
            int k;
            crc ^= p[i];
            for (k = 0; k < 8; k++)
                crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
        *crc_out = crc ^ 0xFFFFFFFFu;
    }
}

/* ---- core/title.c: not transplanted (executor owns the title) ------------ */

void hle_title_start(void)
{
}

void hle_title_stop(void)
{
}

bool hle_title_in_lib(uint32_t va)
{
    (void)va;
    return false;
}

/* ---- native/state buffers + records (generic half, real) ------------------ */

void nc_buf_put(NcBuf *b, const void *p, size_t n)
{
    if (b->fail || !n)
        return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        uint8_t *np;
        while (cap < b->len + n)
            cap *= 2;
        np = (uint8_t *)realloc(b->p, cap);
        if (!np) {
            b->fail = true;
            return;
        }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

void nc_buf_free(NcBuf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
    b->fail = false;
}

bool nc_rd_get(NcRd *r, void *out, size_t n)
{
    if (r->fail || r->pos + n > r->len) {
        r->fail = true;
        if (out && n)
            memset(out, 0, n);
        return false;
    }
    if (out && n)
        memcpy(out, r->p + r->pos, n);
    r->pos += n;
    return true;
}

const void *nc_rd_ptr(NcRd *r, size_t n)
{
    const void *p;
    if (r->fail || r->pos + n > r->len) {
        r->fail = true;
        return NULL;
    }
    p = r->p + r->pos;
    r->pos += n;
    return p;
}

void nc_rec_put(NcBuf *b, const NcRecord *rec, const void *obj)
{
    unsigned i;
    for (i = 0; i < rec->nfields; i++) {
        const NcField *f = &rec->fields[i];
        const uint8_t *src = (const uint8_t *)obj + f->offset;
        uint32_t k;
        if (f->type == NC_FT_REC) {
            for (k = 0; k < f->count; k++)
                nc_rec_put(b, f->rec, src + (size_t)k * f->esize);
        } else {
            nc_buf_put(b, src, (size_t)f->esize * f->count);
        }
    }
}

void nc_rec_get(NcRd *r, const NcRecord *rec, void *obj, unsigned v)
{
    unsigned i;
    for (i = 0; i < rec->nfields; i++) {
        const NcField *f = &rec->fields[i];
        uint8_t *dst = (uint8_t *)obj + f->offset;
        uint32_t k;
        /* Stored in version v: since <= v < until (until 0: still). A
         * field v did not have keeps the caller's default. */
        if (v < f->since || (f->until && v >= f->until))
            continue;
        if (f->type == NC_FT_REC) {
            for (k = 0; k < f->count; k++)
                nc_rec_get(r, f->rec, dst + (size_t)k * f->esize, v);
        } else {
            nc_rd_get(r, dst, (size_t)f->esize * f->count);
        }
    }
}

void nc_recs_put(NcBuf *b, const NcRecord *rec, const void *obj,
                 size_t stride, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++)
        nc_rec_put(b, rec, (const uint8_t *)obj + (size_t)i * stride);
}

void nc_recs_get(NcRd *r, const NcRecord *rec, void *obj, size_t stride,
                 unsigned n, unsigned v)
{
    unsigned i;
    for (i = 0; i < n; i++)
        nc_rec_get(r, rec, (uint8_t *)obj + (size_t)i * stride, v);
}
