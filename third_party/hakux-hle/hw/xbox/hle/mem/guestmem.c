/* Vendored from cleiltonBR/hakuX branch feature/sgsr2-build420 commit a6183db
 * (hw/xbox/hle), GPL-3.0-or-later -- see third_party/hakux-hle/README.md and
 * LICENSES/GPL-3.0.txt. v25 minimal transplant patch in hle_pa_ptr (below);
 * otherwise unmodified except this provenance header. */
/*
 * hakuX HLE GPU — guest memory from host code.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/mem/guestmem.h"

static uint8_t *g_ram;
static uint64_t g_ram_size, g_ram_addr_base;

void hle_guestmem_init(uint8_t *ram, uint64_t size, uint64_t ram_addr_base)
{
    g_ram = ram;
    g_ram_size = size;
    g_ram_addr_base = ram_addr_base;
}

uint64_t hle_ram_size(void)
{
    return g_ram_size;
}

uint64_t hle_ram_addr_base(void)
{
    return g_ram_addr_base;
}

/* XRecomp host resolver (src/gpu/nv2a_hakux_host.c, weak so this file
 * still links alone): which of the two 64 MiB storages a PA names. */
extern uint8_t *nv2a_hakux_pa_ptr(uint32_t pa, uint32_t n)
    __attribute__((weak));

uint8_t *hle_pa_ptr(uint32_t pa, uint32_t n)
{
    /* v25 transplant patch: XRecomp keeps two storages for one PA
     * (guest RAM at VA=PA, the contiguous window at VA=0x80000000+PA;
     * the tiled aperture aliases the window), where hakuX has one
     * 64 MiB UMA. Mask the aperture bits, refuse outside 64 MiB, and
     * let the host resolver pick the storage (RAM-named page, then
     * contiguous page, then the executor's dma_resolve). g_ram is the
     * contiguous host view handed to hle_guestmem_init; it is also
     * the not-started gate (NULL until the transplant draws). */
    pa &= 0x0FFFFFFFu;
    if (!g_ram || pa >= 64u * 1024u * 1024u
            || (uint64_t)pa + n > 64u * 1024u * 1024u
            || (uint64_t)pa + n > g_ram_size) {
        return NULL;
    }
    if (nv2a_hakux_pa_ptr) {
        return nv2a_hakux_pa_ptr(pa, n);
    }
    return g_ram + pa;
}
