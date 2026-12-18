# apu_mixdown

`mcpx_apu_dsp_frame` used to read mixbins 0 and 1 and discard 2..31. On
hardware the GP and EP mix the submixes down; here they are stubs, so thirty
of thirty-two bins were computed correctly and thrown away every frame, with
no counter anywhere to say so.

Titles route their 3D positional voices — their sound effects — to bins above
1. Measured on Jet Set Radio Future over one 200 s gameplay run:

    [APU-BIN] 2D heard=557466 lost=0
              3D heard=0      lost=377768
              lost by bin: 6,7,8,9,10

Music is on 2D voices and lands in bins 0 and 1, which is why it was always
audible while no effect ever was.

## Running

    cmake -S tests/apu_mixdown -B build/apu-mixdown
    cmake --build build/apu-mixdown
    ctest --test-dir build/apu-mixdown

Two tests, and both matter. `apu_mixdown_all` puts a signal only in bins 6..10
and requires it to reach the frame buffer. `apu_mixdown_two_bins` requires the
same signal to be *lost* with the switch off — without that arm, a mixdown
that ignored its own switch would pass.

Since v34 the default is `hakux`: each voice mixed once at its largest
bin gain (hakuX's VP monitor mix), because the routed downmix summed the
same source from front+centre+back+send and saturated on peaks (v33
log: clip=487, no underruns). The third arm proves bins are no longer
summed, the voice-once mix is the output, a send-only voice stays
audible and multipass sub-voices are excluded from the direct mix.
`RECOMP_APU_MIXDOWN=routed` keeps the XBA-122 downmix (and the native
reverb, which only runs there).
