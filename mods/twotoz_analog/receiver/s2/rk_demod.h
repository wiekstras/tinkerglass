/*
 * Recked Analog demod plugin contract (ABI 3; ABI 1 and 2 plugins build unchanged).
 *
 * A demod turns the die's IQ into the byte stream the hook sends for stream format 5 (FM_S8):
 * one byte per input sample at 15.36 MSPS, a signed FM phase step at 127 codes per pi radians.
 * rk_analogd and rk_cvbs_demod.c read that stream, so a demod that keeps this output contract
 * needs no daemon change.
 *
 * A demod is one C file, s2/demods/<name>/demod.c. It includes this header and defines:
 *
 *   #define RK_DEMOD_NAME "<name>"
 *   struct rk_demod_state { ... };                                    state kept across blocks
 *   static inline void    rk_demod_reset(struct rk_demod_state *s);   start of stream, or a gap
 *                                         (the hook zero-fills the state once before the first reset)
 *   static inline uint8_t rk_demod_step(struct rk_demod_state *s, int32_t i, int32_t q);
 *
 * i and q are the die's raw int16 values (sign-extended). Return the output byte for this sample.
 *
 * Two antennas (ABI 2, optional): a plugin that also defines
 *
 *   #define RK_DEMOD_DUAL 1
 *   static inline uint8_t rk_demod_step2(struct rk_demod_state *s,
 *                                        int32_t i2, int32_t q2, int32_t i3, int32_t q3);
 *
 * gets both antennas (A2, A3) of the same sample instant when the daemon streams with
 * `ANT dual` (hook ant_sel 2). rk_demod_step must still work: it is used with ANT 0 / 1.
 * Both antennas share the die's LO and sample clock, so they can be combined before the
 * discriminator (see s2/demods/fm_mrc).
 *
 * Four antennas (ABI 3, optional): a plugin that also defines
 *
 *   #define RK_DEMOD_QUAD 1
 *   static inline uint8_t rk_demod_step4(struct rk_demod_state *s, const uint32_t *w);
 *
 * gets w[0..3], one packed I/Q word per antenna (I = (int16_t)w, Q = (int32_t)w >> 16), when the
 * daemon streams with `ANT auto` (hook ant_sel 3, mask 0x0f). ESTIMATE until `iq probe` confirms
 * it on the goggles: with mask 0x0f the ring holds the four words of each sample in a row. A
 * combiner does not depend on which word is which antenna. `ANT auto` on a hook without a quad
 * plugin falls back to rk_demod_step2 (A2 + A3), or to A2.
 *
 * The same file is compiled twice:
 *   - into the Sparrow2 hook (Cortex-M7, Thumb-2, -Os, freestanding) by
 *     `python -m recked_analog s2 build --demod <name>`; it is #included into rk_s2_hook.c, so
 *     rk_demod_step is inlined in the stream loop and costs nothing extra over hand-written code;
 *   - into a PC DLL by `python -m recked_analog demod test <name>`, which checks it against the
 *     reference and runs it through the CVBS demodulator on the simulator.
 *
 * The hook always provides the EABI helpers clang uses to zero or copy larger state
 * (__aeabi_memclr*, __aeabi_memcpy*). `#define RK_DEMOD_AEABI 1` is no longer needed.
 *
 * Rules (the build checks what it can):
 *   - no libc, no floats (FPU use on the AP core is untested), no writable globals: tables must
 *     be `static const` (code and rodata live in read-only ITCM);
 *   - state only in struct rk_demod_state (it lives on the hook's stack, keep it small);
 *   - it must keep up with 15.36 MSPS together with the ring copy and USB.
 */
#ifndef RK_DEMOD_H
#define RK_DEMOD_H

#include <stdint.h>

#define RK_DEMOD_ABI 3

#if defined(__arm__)
#define RK_SSAT8(v) __builtin_arm_ssat((v), 8)
#else
static inline int32_t rk_ssat8_(int32_t v) { return v > 127 ? 127 : (v < -128 ? -128 : v); }
#define RK_SSAT8(v) rk_ssat8_(v)
#endif

#endif
