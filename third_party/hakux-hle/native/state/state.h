/* XRecomp side of the hakuX transplant (v24): the trimmed stand-in for
 * hakuX's native/state/state.h (cleiltonBR/hakuX a6183db,
 * GPL-3.0-or-later). Only what pb/pbstate.c + native/state/def.h +
 * sections.h use is declared here -- the field tables and the byte
 * buffers -- with the same type codes, element sizes, layout-hash
 * step and PBD layout hash (native/state/lock.h NC_STATE_H_PBD) as
 * upstream, so the vendored pbd.def static asserts check exactly what
 * they check in hakuX. The state file itself (sections, header,
 * nc_state_write/read) is hakuX's savestate format and is NOT
 * transplanted: XRecomp keeps its own save state, and the PBD section
 * functions link against the generic buffer/record code in
 * xrecomp/hakux_stubs.c until the draw phase wires them to it. */
#ifndef NATIVE_STATE_STATE_H
#define NATIVE_STATE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- field tables (upstream values, verbatim) ---------------------------- */

enum NcFieldType {
    NC_FT_U8 = 1, NC_FT_U16, NC_FT_U32, NC_FT_U64,
    NC_FT_I8, NC_FT_I16, NC_FT_I32, NC_FT_I64,
    NC_FT_BOOL, NC_FT_F32, NC_FT_F64,
    NC_FT_REC,                  /* records of another table */
};

#define NC_ESIZE_U8   1
#define NC_ESIZE_U16  2
#define NC_ESIZE_U32  4
#define NC_ESIZE_U64  8
#define NC_ESIZE_I8   1
#define NC_ESIZE_I16  2
#define NC_ESIZE_I32  4
#define NC_ESIZE_I64  8
#define NC_ESIZE_BOOL 1
#define NC_ESIZE_F32  4
#define NC_ESIZE_F64  8

typedef struct NcRecord NcRecord;

typedef struct NcField {
    const char *name;
    uint32_t offset;            /* in the host struct */
    uint8_t type;               /* NcFieldType */
    uint32_t esize;             /* an element's size (a record's: its host struct's) */
    uint32_t count;
    uint16_t since, until;      /* section versions: stored from since, up to before until (0: still) */
    const NcRecord *rec;        /* NC_FT_REC */
} NcField;

struct NcRecord {
    const char *name;
    const NcField *fields;
    unsigned nfields;
};

#define NC_FH_STEP(v, x) ((uint32_t)(v) * 131u + (uint32_t)(x))
#define NC_FH(t, e, n, s, u, l)                                                                    \
    (NC_FH_STEP(NC_FH_STEP(NC_FH_STEP(NC_FH_STEP(NC_FH_STEP(t, e), n), s), u), l) * 2654435761u)

/* native/state/lock.h at a6183db: the PBD section's layout hash. */
#define NC_STATE_H_PBD 0x778c99b4u

/* ---- buffers -------------------------------------------------------------- */

typedef struct NcBuf {
    uint8_t *p;
    size_t len, cap;
    bool fail;                  /* out of memory: everything after is dropped */
} NcBuf;

typedef struct NcRd {
    const uint8_t *p;
    size_t len, pos;
    bool fail;                  /* read past the end: everything after reads 0 */
} NcRd;

void nc_buf_put(NcBuf *b, const void *p, size_t n);
void nc_buf_free(NcBuf *b);
static inline void nc_buf_u8(NcBuf *b, uint8_t v) { nc_buf_put(b, &v, 1); }
static inline void nc_buf_u32(NcBuf *b, uint32_t v) { nc_buf_put(b, &v, 4); }
static inline void nc_buf_u64(NcBuf *b, uint64_t v) { nc_buf_put(b, &v, 8); }

bool nc_rd_get(NcRd *r, void *out, size_t n);
/* n bytes in place (NULL past the end) */
const void *nc_rd_ptr(NcRd *r, size_t n);
static inline uint8_t nc_rd_u8(NcRd *r) { uint8_t v = 0; nc_rd_get(r, &v, 1); return v; }
static inline uint32_t nc_rd_u32(NcRd *r) { uint32_t v = 0; nc_rd_get(r, &v, 4); return v; }
static inline uint64_t nc_rd_u64(NcRd *r) { uint64_t v = 0; nc_rd_get(r, &v, 8); return v; }

/* A record's fields from obj (the section's current version). */
void nc_rec_put(NcBuf *b, const NcRecord *rec, const void *obj);
/* A record stored by a section of version v into obj: the fields v didn't
 * have yet keep obj's values (the caller's defaults); the ones it had and
 * this core dropped are read and dropped. */
void nc_rec_get(NcRd *r, const NcRecord *rec, void *obj, unsigned v);
/* n records of rec at obj, stride bytes apart */
void nc_recs_put(NcBuf *b, const NcRecord *rec, const void *obj, size_t stride, unsigned n);
void nc_recs_get(NcRd *r, const NcRecord *rec, void *obj, size_t stride, unsigned n, unsigned v);

#ifdef __cplusplus
}
#endif

#endif
