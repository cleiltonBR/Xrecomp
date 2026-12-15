/* The Vulkan render back end for the pushbuffer executor (nv2a_vk.c).
 * Phase 1: Android only, selected with RECOMP_GPU=vulkan (or "vk"). */
#ifndef XBOXRECOMP_NV2A_VK_H
#define XBOXRECOMP_NV2A_VK_H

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

#endif
