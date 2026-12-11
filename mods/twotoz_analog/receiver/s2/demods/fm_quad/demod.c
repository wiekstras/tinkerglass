/* Classic uses the existing dual selector. Quadversity uses the block kernel. */
#define RK_DEMOD_PACKED_CLASSIC 1
#ifndef RK_CLASSIC_ONLY
#define RK_DEMOD_QUAD_BLOCK 1
#ifdef RK_QUAD_IQ8X4
#define RK_DEMOD_IQ8X4 1     /* Phase D: the quad path runs quad8_ring on native IQ8X4 records */
#endif
#endif
#define RK_DEMOD_NAME "fm_quad"
#include "../fm_mrc/demod.c"
#include "quad.h"
