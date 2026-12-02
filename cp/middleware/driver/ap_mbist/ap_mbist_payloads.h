#pragma once

/*
 * Raw AP MBIST/MCHECK stub images, embedded in the CP application.
 *
 * The binaries are produced from stubs/src/ by
 * stubs/build_stubs.sh. Both stubs use the dedicated 4 KB CP-SRAM
 * window reserved by the CP linker below the CP stacks and above the heap
 * (physical 0x2805C000, the same in the Secure and Non-Secure CP builds),
 * addressed through the 0x2C00_0000 CP-SRAM CPU alias (non-cacheable):
 *   ap_mbist_cpu0_bin -> 0x2C05C000 vector+code, 0x2C05C400 stack/data
 *   ap_mbist_cpu1_bin -> 0x2C05CC00 vector+code, 0x2C05C800 stack/data
 * The link addresses live in the linker scripts under stubs/linker/
 * and must match AP_STUB_CPUx_ADDR in ap_mbist.c.
 */

extern const unsigned char ap_mbist_cpu0_bin[];
extern const unsigned int ap_mbist_cpu0_bin_len;
extern const unsigned char ap_mbist_cpu1_bin[];
extern const unsigned int ap_mbist_cpu1_bin_len;
