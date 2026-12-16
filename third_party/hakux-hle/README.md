# hakuX HLE renderer — vendored for the transplant (v23 foundation, v24 core linked)

Origin: `cleiltonBR/hakuX`, branch `feature/sgsr2-build420`, commit
**`a6183db`** (remote head verified 2026-12-15), path `hw/xbox/hle/`.
Licence: **GPL-3.0-or-later** (full text `LICENSES/GPL-3.0.txt`; credits in
`NOTICE` and in the app, Sobre › Licenças). The author authorised the
transplant accepting GPL-3; where this code meets the MIT parts in one
binary, GPL-3.0-or-later governs distribution of that binary, and the
corresponding source is this repository.

Vendored unmodified except a provenance header on each file: `pb/`
(Kelvin shadow, pusher, pbdraw/pbmode/pbres/pbstate), `shader/` (psh,
ff/ff_gen/ffhw, vsh, glsl_compile), `front/` (ring/cmd/fe/arena), `vk/`
**without** `swapchain.c` (its 4,771-line present with post-processing
is not copied as-is), `lsfg_*` or `nis_*` (`display.{h,c}` + `gamma.c`
kept for the lean presenter; v24 completed `display.c`), `tex/` with
`tex_dump.h` only (custom-texture dump stays a HakuX feature, not
renderer core — `xrecomp/hakux_stubs.c` reports it disabled), `mem/`,
`uma/`, `util/`, `hle.c` + headers, `host.h`, `base.h`, `hitch`,
`prof`, `prop`, plus (v24) `core/xbe.{h,c}` (the pure header parser
`hle.h` needs), `native/state/{def.h,sections.h,pbd.def}` (pbstate's
field tables; `native/state/state.h` here is a trimmed XRecomp shim
with upstream's type codes/layout hash, and the generic buffer/record
code is implemented in the stubs) and `native/compat/glib/` (hakuX's
GLib subset, GPL). Not vendored: `core/title.c`/`probe.c`
(kernel/loader, not renderer; game-compatibility fixes that live
there do **not** come with this transplant — title start/stop are
named stubs) and `native/hle/` (the reference host implementation).

Recent hakuX renderer work included at this commit includes the
`a26c5e6`-line renderer corrections the audits named; anything after
`a6183db` is not here until re-vendored.

## What builds today (v24)

The **whole core compiles and links** into the Android build
(`src/gpu/hakux_deps.cmake`, on by default; `-PxbaHakux=0` /
`XBOXRECOMP_HAKUX=OFF` keeps the v23 tap-only shape, and non-Android
builds keep only ff_gen/psh). Dependencies are fetched pinned by
SHA-256 (`src/gpu/hakux_sources.txt`, hakuX's own revisions): volk
1.4.304 (**renamed `hakuxvk_*`** — LSFG and parallel-rdp carry their
own volk globals in the same binary), glslang 16.1.0 (C interface
only), nv2a_vsh_cpu 561fe80, xxhash 0.8.3 header. VMA/SPIRV-Reflect
are unused by this code and are not fetched. Defines
`CONFIG_VULKAN=1 HAKUX_HLE_GPU=1`, gnu11, no house `-Werror`;
`HAKUX_NO_PROPS=1` is set at selection (debug.hakux.* stay unread;
RECOMP_* env is the knob surface). Selecting Vulkan (HakuX)
self-checks ff_gen + glslang GLSL→SPIR-V in the log.

host.h (`src/gpu/nv2a_hakux_host.c`) is real where the executor can
back it: shared Turnip/system loader (nv2a_vk.c's one open, never a
private libvulkan dlopen), real vblank count, per-title base path
(RECOMP_SAVE_DIR/hakux/), guest VA through the reservation with
refusal outside RAM/contiguous window, register shadow + trace ring,
shadow write-tracking bitmap fed by explicit notifications while
queries stay conservative (always dirty — safe to observe, never to
draw cached).

## v25: the transplant draws (tap mode)

The four missing pieces landed, each as the smallest change that
keeps the executor owner of the ring/GET and every side effect:

1. **Guest memory**: two new host aliases outside the reservation
   (`MapViewOfFile` over the RAM and contiguous mappings; refused,
   logged, on devkit RAM or the anonymous contiguous fallback).
   `hle_guestmem_init(contig_host, 64 MiB, 0)`; vendored
   `mem/guestmem.c` patched minimally: `hle_pa_ptr` masks to
   0x0FFFFFFF, refuses outside 64 MiB, and picks the storage through
   the host resolver (named RAM page, then contiguous page map, then
   the executor's `dma_resolve` literal). Write-tracking is a 4 KiB
   page hash (XXH3, epoch-cached, dirty/open always true, rearm
   keeps the pending change) in `src/gpu/nv2a_hakux_host.c` -- no
   page protection in this phase; `pbdraw.c` coherence compares a
   span hash when open so unreported guest writes are seen.
2. **Decoder dispatch**: vendored `pb/pbmode.{c,h}` patched
   minimally: `hle_pb_tap_start/method/run/idle` reuse
   count_method/count_run with a tap flag (no pusher thread, no
   second GET, no boundary/packet/publish_get; flip/clear-values/
   GET_REPORT/semaphore writes and the 0x310 pattern latch stay with
   the executor; semaphore still fences). The adapter queue
   (observe: drop+count; draw: blocking, drop forbidden) coalesces
   k_count_runs runs; fences drain the decoder first.
3. **Lean presenter**: vendored `vk/display.{c,h}` patched
   minimally: `hle_disp_read_front_into` (persistent buffer/pool/
   fence, ~250 ms timeout logged, swap_id) + `hle_disp_invalidate`;
   v27 front timeline wait + swap_no_blit; v29
   `hle_disp_wait_front` (presenter waits bounded for FRONT to reach
   the flip's target swap, FRONT never regresses, dropped
   watermark), `hle_pb_flipped` returning the target + value +
   draws/clears, pend-full and rt-upload-reason counters; v30
   fail-closed front wait. The adapter drains the decoder before
   DMA_GET advances (dynamic-buffer coherence without page
   protection), landing adopts partial edge pages, and the log
   splits into [GPUHAKUX] + [GPUHAKUX2] short lines.
   Display slots -> readback RGBA -> the existing host_px contract
   (CAS/overlay/plate intact); sync converts into guest memory or
   refuses logged; gamma identity named (no DAC).
4. **Draw wiring**: `CAP_DRAW` only with a presenter and no late
   back end, exclusivity both ways, launch gates with `reason=`
   falling back exactly as v24, executor suppressing only the
   expensive dispatch, zpass ALWAYS logged without a bridge, the
   FPS plate reading HAKUX only while drawing, a HAKUX save-state
   section (empty/skipped across renderers). Host registers read the
   real aperture (PRAMIN/RAMHT) and vendor writes go to an
   allowlisted shadow, filtered writes counted.
