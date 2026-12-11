.syntax unified
.thumb
.cpu cortex-m7

.macro phase cur, prev, store=1
    smusdx r9, \prev, \cur
    smuad r10, \prev, \cur
    eor.w r8, r9, r9, asr #31
    eor.w r11, r10, r10, asr #31
    orr.w r8, r8, r11
    // CLZ of zero is 32 on ARM. Shift 31 preserves axes and diagonals
    // for the only remaining coordinates, 0 and -1.
    clz r8, r8
    sub.w r8, r8, #1
    lsl.w r9, r9, r8
    lsl.w r10, r10, r8
    lsr.w r9, r9, #26
    lsr.w r10, r10, #26
    orr.w r9, r10, r9, lsl #6
    ldrb.w r9, [lr, r9]
    .if \store
    strb.w r9, [r1], #1
    .endif
.endm

// The two unrolled iterations swap `cur` and `prev`, avoiding a per-sample move.
.macro sample cur, prev, count=0, skip=0
    ldmia r0!, {r8-r11}
    .if \skip
    add.w r0, r0, #16
    .endif
    // Alternating accumulators give each DSP result two cycles before reuse.
    smusd \cur, r8, r4
    smuadx r8, r8, r4
    smlsd \cur, r9, r5, \cur
    smladx r8, r9, r5, r8
    smlsd \cur, r10, r6, \cur
    smladx r8, r10, r6, r8
    smlsd \cur, r11, r7, \cur
    smladx r8, r11, r7, r8

    .if \count
    subs r2, r2, #\count
    .endif
    lsl.w r8, r8, #2
    pkhtb \cur, r8, \cur, asr #14
    phase \cur, \prev
.endm

// IQ8X4 (Phase D): one 8-byte record per sample, chain a = I byte 2a, Q byte 2a + 1.
// SXTB16 splits each word into int16 lane pairs, so the packed MAC stays two-lane:
//   r10 = I0|I1, r8 = Q0|Q1, r11 = I2|I3, r9 = Q2|Q3
// against lanes r4 = wI0|wI1, r5 = wQ0|wQ1, r6 = wI2|wI3, r7 = wQ2|wQ3 (quad8_lanes).
//   Re = sum I*wI - sum Q*wQ, Im = sum I*wQ + sum Q*wI  (x * w, as quad_fm)
// |x| <= 128 and sum |w| <= 8192 bound both parts by 2^20; >> 6 gives quad_fm's int16 scale.
// The dump engine's >> 4 rounds down, so every byte sits ~0.47 LSB low (upstream tinkerglass,
// measured on recordings 2026-12-10). quad8_lanes folds that into one packed term per block,
// lanes[4], which the kernel keeps at [sp] and adds with QADD16 (2 instructions a sample).
.macro sample8 cur, prev, count=0, skip=0
    ldrd r8, r9, [r0], #(8 + 8 * \skip)
    sxtb16 r10, r8
    sxtb16 r8, r8, ror #8
    sxtb16 r11, r9
    sxtb16 r9, r9, ror #8
    smuad \cur, r10, r4
    smuad r10, r10, r5
    smlad \cur, r11, r6, \cur
    smlad r10, r11, r7, r10
    smuad r11, r8, r5
    smlad r10, r8, r4, r10
    smlad r11, r9, r7, r11
    smlad r10, r9, r6, r10
    .if \count
    subs r2, r2, #\count
    .endif
    sub.w \cur, \cur, r11
    ldr r11, [sp]
    lsl.w r10, r10, #10
    pkhtb \cur, r10, \cur, asr #6
    qadd16 \cur, \cur, r11
    phase \cur, \prev
.endm

.text
.macro perform cur, prev, count, skip, classic, iq8=0
    .if \iq8
    sample8 \cur, \prev, \count, \skip
    .elseif \classic
    ldr.w \cur, [r0], #\classic
    shadd16 \cur, \cur, r4
    .if \count
    subs r2, r2, #\count
    .endif
    phase \cur, \prev
    .else
    sample \cur, \prev, \count, \skip
    .endif
.endm

// pld: the ring ahead of the loop, prefetched once per pair of samples. Upstream tinkerglass
// measured 21.5 -> 19.5 core cycles a sample from prefetching a few lines ahead (fw 1600, bw=5).
.macro kernel name, skip, classic=0, iq8=0, pld=96
.p2align 3
.global \name
.type \name, %function
.thumb_func
\name:
    cmp r2, #0
    beq .Lempty\@
    push.w {r4-r11, lr}
    .if \iq8
    ldr r8, [r3, #16]
    sub sp, #8
    str r8, [sp]
    ldr r12, [sp, #44]
    .else
    ldr r12, [sp, #36]
    .endif
    ldr r12, [r12]
    .if \classic
    movs r4, #0
    .else
    ldm r3, {r4-r7}
    .endif
    ldr lr, =quad_angle
    tst r2, #1
    beq .Lpairs\@
    perform r3, r12, 1, \skip, \classic, \iq8
    mov r12, r3
    beq .Ldone\@
.p2align 3
.Lpairs\@:
    pld [r0, #\pld]
    perform r3, r12, 0, \skip, \classic, \iq8
    perform r12, r3, 2, \skip, \classic, \iq8
    bne .Lpairs\@
.Ldone\@:
    .if \iq8
    add sp, #8
    .endif
    ldr r3, [sp, #36]
    str r12, [r3]
    pop.w {r4-r11, pc}
.Lempty\@:
    bx lr
.size \name, .-\name
.endm

/* the same build choice as quad.h (QUAD_IQ16 / QUAD_IQ8) */
#if !defined(RK_CLASSIC_ONLY) && (defined(QUAD_ALL) || !defined(RK_QUAD_IQ8X4))
kernel quad_fm, 0, 0, 0, 192
kernel quad_fm_dup, 1, 0, 0, 384
#endif
#if !defined(RK_CLASSIC_ONLY) && (defined(QUAD_ALL) || defined(RK_QUAD_IQ8X4))
kernel quad8_fm, 0, 0, 1, 96
kernel quad8_fm_dup, 1, 0, 1, 192
#endif
#ifdef RK_CLASSIC_PACKED_STORES
// Bench variant. Load the next IQ word early and combine four output bytes into an
// aligned word store. The scalar tail and unaligned destinations use byte stores.
.macro classic_packed name, stride
.p2align 3
.global \name
.type \name, %function
.thumb_func
\name:
    cmp r2, #0
    beq .Lempty\@
    push.w {r4-r11, lr}
    ldr r12, [sp, #36]
    ldr r12, [r12]
    movs r4, #0
    ldr lr, =quad_angle
    tst r1, #3
    bne .Ltail\@
    cmp r2, #4
    blo .Ltail\@
.p2align 3
.Lquad\@:
    ldr.w r3, [r0], #\stride
    ldr.w r6, [r0], #\stride
    shadd16 r3, r3, r4
    shadd16 r6, r6, r4
    phase r3, r12, 0
    ldr.w r7, [r0], #\stride
    mov r5, r9
    phase r6, r3, 0
    ldr.w r12, [r0], #\stride
    orr.w r5, r5, r9, lsl #8
    shadd16 r7, r7, r4
    shadd16 r12, r12, r4
    phase r7, r6, 0
    orr.w r5, r5, r9, lsl #16
    phase r12, r7, 0
    orr.w r5, r5, r9, lsl #24
    str.w r5, [r1], #4
    subs r2, r2, #4
    cmp r2, #4
    bhs .Lquad\@
.Ltail\@:
    cbz r2, .Ldone\@
.Lone\@:
    perform r3, r12, 1, 0, \stride
    mov r12, r3
    bne .Lone\@
.Ldone\@:
    ldr r3, [sp, #36]
    str r12, [r3]
    pop.w {r4-r11, pc}
.Lempty\@:
    bx lr
.size \name, .-\name
.endm

classic_packed classic_fm, 8
classic_packed classic_fm_dup, 16
#else
kernel classic_fm, 0, 8, 0, 96
kernel classic_fm_dup, 0, 16, 0, 192
#endif
.section .note.GNU-stack,"",%progbits
