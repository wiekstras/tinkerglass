/*
 * rk_s2_hook.c — Recked Analog: volatile Sparrow2 AP (Cortex-M7) receive-only SDR hook.
 *
 * Derived from OpenDJI sdr/s2_ap_hook.c (MIT, Copyright (c) 2026 LAP87,
 * https://github.com/LAP87/OpenDJI).
 * Our changes are AGPL-3.0-or-later as part of Recked Analog.
 *
 * What changed vs upstream:
 *  - AP firmware symbols come from a generated per-firmware header (profile_gen.h, made by
 *    gen_profile.py from profiles/<id>.json), so one source builds for every firmware we port.
 *  - L1C/DTCM data addresses (dump engine pointer, RXDFE dump control, RF current-NF, scan
 *    slots) are NOT compiled in: the host sends them at runtime with CMD_SET_CFG. Until it
 *    does, every RF command answers ST_NOT_CONFIGURED. That lets us find the 1600 data
 *    addresses live (CMD_READ_MEM) without rebuilding the hook.
 *  - Extra guards: no reads or writes of L1C ITCM (0x71000000..0x710fffff) at runtime (upstream
 *    notes it hard-faults the AP), on top of the TXDFE / CP-TX-release write block.
 *  - CMD_INFO reports hook version, profile id and config state.
 *
 * Wire protocol is unchanged ("ODJI" magic, same command numbers 1..14), so OpenDJI's
 * s2_usb3_ctl keeps working against this hook for cross-checks.
 *
 * Install: the host (recked_analog bringup) loads this into free AP ITCM 0x00051000 from the
 * Sparrow2 LK console and repoints one word of do_system_init (the omc_init slot) at
 * 0x00051001. RAM only: a power cycle, or `recked-analog stop`, returns the die to stock.
 */

#include <stdint.h>
#include <stddef.h>
#include "rk_demod_mode.h"
#include "rk_bench.h"
#include "rk_m7_cache.h"
#include "rk_stream_math.h"
#include "demod_gen.h"     /* #includes the chosen s2/demods/<name>/demod.c (rk_demod.h contract) */
/* Per-chain power meters in the bench block sequence (Classic four-meter mode). The Classic-only
 * release hook and the Phase D Classic + IQ8X4 hook have the ITCM for them. */
#if defined(RK_CLASSIC_ONLY) || defined(RK_DEMOD_IQ8X4)
#define RK_BENCH_METERS 1
#endif

#include "profile_gen.h"   /* RK_PROFILE_ID, RK_AP_* symbol addresses (Thumb, bit0 = 1) */

#define RK_HOOK_VERSION 0x00010000u /* 1.0.0 */

typedef int      (*omc_init_fn)(void);
typedef void     (*ap_log_fn)(int level, const char *fmt, ...);
typedef int      (*kal_task_create_fn)(void **handle, const void *attr);
typedef void     (*vtask_delay_fn)(uint32_t ticks);
typedef uint32_t (*xtask_tick_fn)(void);
typedef void    *(*dev_find_name_fn)(const char *name);
typedef void    *(*dev_open_id_fn)(uint32_t dev_id, uint16_t flags);
typedef int      (*dev_read_fn)(void *dev, uint32_t off, void *buf, uint32_t len);
typedef int      (*dev_write_fn)(void *dev, uint32_t off, const void *buf, uint32_t len);

#define STOCK_OMC_INIT   ((omc_init_fn)RK_AP_OMC_INIT)
#define AP_LOG           ((ap_log_fn)RK_AP_AP_LOG)
#define KAL_TASK_CREATE  ((kal_task_create_fn)RK_AP_KAL_TASK_CREATE)
#define VTASK_DELAY      ((vtask_delay_fn)RK_AP_VTASK_DELAY)
#define XTASK_GET_TICK   ((xtask_tick_fn)RK_AP_XTASK_GET_TICK)
#define DEV_FIND_NAME    ((dev_find_name_fn)RK_AP_DEV_FIND_NAME)
#define DEV_OPEN_ID      ((dev_open_id_fn)RK_AP_DEV_OPEN_ID)
#define DEV_READ         ((dev_read_fn)RK_AP_DEV_READ)
#define DEV_WRITE        ((dev_write_fn)RK_AP_DEV_WRITE)

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
/* Setup and command code: smallest encoding. The streaming and DSP paths keep -Os. */
#ifndef RK_COLD
#define RK_COLD __attribute__((minsize))
#endif
/* The block stream once ran at task priority 0x1a (see RK_TASK_PRIO) and only blocked when the DMA ring runs dry,
 * which at full rate it almost never does. Every lower task on the die then starves (the AP
 * console goes silent) and the die resets itself ~6 s into a stream, after which the stock
 * agent reflashes stock firmware. Give up the CPU for one tick every RK_STREAM_YIELD_MS
 * ticks; 0 disables it. */
#ifndef RK_STREAM_YIELD_MS
#define RK_STREAM_YIELD_MS 50
#endif
/* Priority of the hook's tasks. At 0x1a the stream sat above nearly every stock task, so the
 * die ran at 99-100 % CPU and a low-priority stock task holding a read lock on the device
 * database (dev_info_db) could not run to release it. dev_mgr_t's write lock waits 100 s
 * (rw_lock.c line 143), then asserts and the die resets (2026-12-11, three of three stalls).
 * kal_task_create hands this value to FreeRTOS as is (higher = more urgent, idle = 0). At 1
 * every stock task preempts the stream when it has work; the stream still gets the rest. */
#ifndef RK_TASK_PRIO
#define RK_TASK_PRIO 1u
#endif
#define DSB() __asm__ volatile("dsb sy\n\t" ::: "memory")
#define DSB_ISB() __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory")

/* Cortex-M7 MPU */
#define MPU_RNR   0xe000ed98u
#define MPU_RBAR  0xe000ed9cu
#define MPU_RASR  0xe000eda0u

#define IQ_DUMP_FALLBACK   0x50020000u
#define IQ_DUMP_DST        0x731d8000u
#define IQ_DUMP_MAX        0x001e8000u

/* ---- Wire protocol (compatible with OpenDJI) ---- */
#define ODJI_MAGIC           0x494a444fu  /* "ODJI" */
#define CMD_PING             1u
#define CMD_R32              2u
#define CMD_W32              3u
#define CMD_READ_MEM         4u
#define CMD_IQ_CAPTURE       5u
#define CMD_BENCH_TX         6u
#define CMD_IQ_ARM_ONLY      7u
#define CMD_W32_BATCH        8u
#define CMD_TUNE_5G          9u
#define CMD_SET_BW           10u
#define CMD_SCAN_CH          11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u
#define CMD_RESTORE_DIGITAL  14u
#define CMD_SET_CFG          15u  /* Recked: payload = struct rk_cfg after the request */
#define CMD_INFO             16u  /* Recked: version, profile id, cfg state */
#define CMD_IQ_CAPTURE_TS    17u  /* Recked: CMD_IQ_CAPTURE + a SysTick stamp taken with the stop pointer */
#define CMD_IQ_STREAM_BLK    18u  /* Recked: continuous stream in 32 KB blocks with headers (rk_blk_hdr) */
#define CMD_GATEB            20u  /* Recked: gate B. a0 = 1 arm / 0 disarm. Re-parks the analog
                                  * tune into the link-context slots every block so the stock
                                  * re-acquisition cannot steal the receiver (data-only). */
#define CMD_SET_AGC          19u  /* Recked: a0 = L1C DTCM address of the AGC gain state (0 = none),
                                   * a1 = bit shift, a2 = mask; reported per block (rk_blk_hdr.info) */
#define CMD_PROF_STATS       21u  /* Recked: return struct rk_prof_stats from DWT->CYCCNT */
#define CMD_SEARCH_HOLD      22u  /* Recked: G3 search-hold (a0 = 1 hold, 0 release) */
#define CMD_DC_CAL           23u  /* Recked: G3 DC cal mode (a0 = 1 slow-track, 0 stock fast+slow) */
#define CMD_RX_DIAG          24u  /* Recked: read-only 1 ms time-correlated RXDFE/DMA/NF trace (a0 = ms <= 2048) */
#define CMD_USB_TX_POOL      26u  /* Recked (RK_USB_TX_POOL): a0 = usb0bulk10 TX buffer bytes, 0 = stock 2048 */

#define ST_OK                0u
#define ST_FORBIDDEN         0xe0000001u
#define ST_BAD_NF            0xe0000002u
#define ST_NO_LOCK           0xe0000003u
#define ST_BAD_BW            0xe0000004u
#define ST_NOT_CONFIGURED    0xe0000010u
#define ST_BAD_CFG           0xe0000011u
#define ST_UNKNOWN           0xdead0001u

struct __attribute__((packed)) odji_req {
    uint32_t magic, cmd, a0, a1, a2, a3;
};

struct __attribute__((packed)) odji_rsp {
    uint32_t magic, cmd, status, len;
};

/* Runtime L1C/DTCM layout, sent by the host from the firmware profile. */
#define RK_CFG_MAGIC   0x46434b52u /* "RKCF" */
#define LAYOUT_N3      1u  /* bw word + 2 scan slots, cur_nf in bits 31:16 */
#define LAYOUT_G3      2u  /* 5 scan words (slot0 A/B, slot1 A/B, slot1 bw), cur_nf in bits 15:0 */

struct __attribute__((packed)) rk_cfg {
    uint32_t magic;
    uint32_t layout;
    uint32_t dump_base_ptr;   /* AP view of L1C DTCM word holding the dump-engine base */
    uint32_t rxdfe_dump_ctl;  /* AP view of L1C RXDFE_DUMP_CTRL block */
    uint32_t rf_cur_nf;       /* AP view of L1C "current RF NF" word */
    uint32_t slot[5];         /* scan slot word addresses (layout-specific order) */
    uint32_t stock[5];        /* stock values for CMD_RESTORE_DIGITAL */
};
_Static_assert(sizeof(struct rk_cfg) == 60u, "rk_analogd RK_CFG_BYTES and profiles.cfg_blob() send 60 bytes");

/* kal_task_attr_t (40 bytes) */
struct kal_task_attr {
    const char *name;
    void       *stack_buf;
    uint32_t    stack_size;
    uint32_t    priority;
    uint32_t    flags;
    void      (*entry)(void *);
    void       *arg;
    uint32_t    rsv[3];
};

static void           *g_task_handle;
static struct rk_cfg   g_cfg;          /* zeroed in .bss -> "not configured" */
static uint32_t        g_mmio_buf[512];
static uint8_t         g_rx_buf[2048];
#ifndef RK_G3_SHARED_SCRATCH
static uint32_t        g_stream_buf[RK_OUT_BYTES / sizeof(uint32_t)];
#endif

static uint8_t *rk_stream_scratch(void)
{
#ifdef RK_G3_SHARED_SCRATCH
    /* Reuse the G3 USB output window. Diagnostics and legacy I8 run on the command
     * task after stream_park; async streaming drains before the command task returns. */
    return (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE;
#else
    return (uint8_t *)g_stream_buf;
#endif
}

/* clang may emit these for struct/array initialisers even with -fno-builtin */
void *memset(void *d, int c, size_t n)
{
    uint8_t *p = (uint8_t *)d;
    while (n--) *p++ = (uint8_t)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    while (n--) *dp++ = *sp++;
    return d;
}

/* ...and the ARM EABI forms clang emits to zero or copy larger structs. Always provided:
 * the hook itself zeroes struct rk_prof_stats_v2 this way, so without them the default
 * fm_atan hook failed to link. RK_DEMOD_AEABI (rk_demod.h) is kept for older plugins. */
void __aeabi_memclr(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memclr4(void *d, size_t n) __attribute__((alias("__aeabi_memclr")));
void __aeabi_memclr8(void *d, size_t n) __attribute__((alias("__aeabi_memclr")));
void __aeabi_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, size_t n) __attribute__((alias("__aeabi_memcpy")));
void __aeabi_memcpy8(void *d, const void *s, size_t n) __attribute__((alias("__aeabi_memcpy")));

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len);

static void map_shareram_mpu_r12(void)
{
    REG32(MPU_RNR)  = 12u;
    REG32(MPU_RBAR) = 0x73000000u | 0x10u | 12u;
    REG32(MPU_RASR) = 0x1308002bu; /* XN, full RW, 4 MiB, enabled */
    DSB_ISB();
}

/* ---- Guards ---- */
static int in_l1c_itcm(uint32_t addr, uint32_t len)
{
    uint32_t end = addr + (len ? len : 1u);
    return (addr < 0x71100000u && end > 0x71000000u);
}

static int is_write_forbidden(uint32_t addr)
{
    if (addr >= 0x52080000u && addr < 0x520a0000u) return 1; /* TXDFE: receive-only */
    if (addr >= 0x50013150u && addr < 0x50013160u) return 1; /* CP/TX core release */
    if (in_l1c_itcm(addr, 4u)) return 1;                      /* hard-faults the AP */
    if (addr < 0x00100000u) return 1;                         /* AP ITCM (RO in MPU anyway) */
    return 0;
}

static int cfg_ok(void)
{
    return g_cfg.magic == RK_CFG_MAGIC &&
           (g_cfg.layout == LAYOUT_N3 || g_cfg.layout == LAYOUT_G3);
}

static int cfg_addr_ok(uint32_t a)
{
    /* L1C DTCM AP view (MPU R6) only; never ITCM */
    return a >= 0x71200000u && a < 0x71300000u && (a & 3u) == 0u;
}

static int validate_cfg(const struct rk_cfg *c)
{
    if (c->magic != RK_CFG_MAGIC) return 0;
#ifdef RK_G3_SHARED_SCRATCH
    if (c->layout != LAYOUT_G3) return 0;
#else
    if (c->layout != LAYOUT_N3 && c->layout != LAYOUT_G3) return 0;
#endif
    if (!cfg_addr_ok(c->dump_base_ptr) || !cfg_addr_ok(c->rxdfe_dump_ctl) ||
        !cfg_addr_ok(c->rf_cur_nf)) return 0;
    uint32_t n = (c->layout == LAYOUT_G3) ? 5u : 3u;
    for (uint32_t i = 0; i < n; i++) {
        if (!cfg_addr_ok(c->slot[i])) return 0;
    }
    return 1;
}

static uint32_t get_live_dump_base(void)
{
    if (!cfg_ok()) return IQ_DUMP_FALLBACK;
    uint32_t base = REG32(g_cfg.dump_base_ptr);
    if (base < 0x50000000u || base > 0x53000000u || (base & 0xfffu) != 0u) {
        base = IQ_DUMP_FALLBACK;
    }
    return base;
}

/* 5 GHz NF validator: 5130..5249 MHz and expanded Band 4 5470.5..5969.5 MHz */
static int is_valid_5g_nf(uint32_t nf)
{
    if (nf >= 0x0810u && nf <= 0x0887u) return 1;
    if (nf >= 0x08ecu && nf <= 0x0adfu) return 1;
    return 0;
}

/* ---- Layout-dependent scan-slot access ---- */
/* G3 slot order: [0]=slot0_A (bw<<16|nf), [1]=slot1_A (nf<<16|flag), [2]=slot1_bw,
 *                [3]=slot0_B (bw<<16|nf), [4]=slot1_B (bw<<16|nf)
 * N3 slot order: [0]=scan_bw (bw<<16|x), [1]=scan_slot0 (nf<<16|x), [2]=scan_slot1 (x<<16|nf) */
RK_COLD static uint32_t set_bw_code(uint32_t bw)
{
    if (g_cfg.layout == LAYOUT_G3) {
        uint32_t w0 = (REG32(g_cfg.slot[0]) & 0x0000ffffu) | (bw << 16);
        uint32_t w3 = (REG32(g_cfg.slot[3]) & 0x0000ffffu) | (bw << 16);
        uint32_t w4 = (REG32(g_cfg.slot[4]) & 0x0000ffffu) | (bw << 16);
        REG32(g_cfg.slot[0]) = w0;
        REG32(g_cfg.slot[2]) = bw;
        REG32(g_cfg.slot[3]) = w3;
        REG32(g_cfg.slot[4]) = w4;
    } else {
        uint32_t cur = REG32(g_cfg.slot[0]);
        REG32(g_cfg.slot[0]) = (cur & 0x0000ffffu) | (bw << 16);
    }
    DSB();
    return REG32(g_cfg.slot[0]);
}

/* G3 01.00.1600 verified SHARERAM search branch & L1C DTCM DC-cal registers */
#define G3_SEARCH_BR         0x7302a690u
#define G3_SEARCH_STOCK      0xe027e146u
#define G3_SEARCH_HOLD       0xe11ae11bu
#define G3_DC_BASE           0x7120ebd4u
#define G3_DC_STEP           0x1cu
#define G3_DC_WORDS          8u
#define G3_DC_STOCK          0x01000100u
#define G3_DC_TRACK          0x00000100u
#define RXDFE_POWER(i)       (0x52041038u + 0x1000u * (i))
#define RXDFE_TICKS(i)       (0x520410b8u + 0x1000u * (i))

static uint8_t  g_search_held;
static uint8_t  g_dc_slow;
static uint32_t g_dc_saved[G3_DC_WORDS];
static struct rk_prof_stats g_prof;
static struct rk_prof_stats_v2 g_prof_v2;

static inline uint32_t rk_iq_dst(void)
{
    return (cfg_ok() && g_cfg.layout == LAYOUT_G3) ? RK_QUIET_RING_BASE : IQ_DUMP_DST;
}

static inline uint32_t rk_iq_max(void)
{
    return (cfg_ok() && g_cfg.layout == LAYOUT_G3) ? RK_QUIET_RING_LEN : IQ_DUMP_MAX;
}

static void search_release(void)
{
    if (g_search_held && g_cfg.layout == LAYOUT_G3) {
        REG32(G3_SEARCH_BR) = G3_SEARCH_STOCK;
        DSB_ISB();
    }
    g_search_held = 0u;
}

RK_COLD static uint32_t search_hold(void)
{
    if (g_cfg.layout != LAYOUT_G3) return ST_BAD_CFG;
    uint32_t cur = REG32(G3_SEARCH_BR);
    if (cur != G3_SEARCH_STOCK && cur != G3_SEARCH_HOLD) return ST_BAD_CFG;
    uint32_t ms = 0u;
    for (; ms < 400u; ms++) {
        if (((REG32(g_cfg.rf_cur_nf) ^ REG32(g_cfg.slot[0])) & 0xffffu) == 0u) break;
        VTASK_DELAY(1);
    }
    if (ms > 0u) VTASK_DELAY(35);
    REG32(G3_SEARCH_BR) = G3_SEARCH_HOLD;
    DSB_ISB();
    g_search_held = 1u;
    return ST_OK;
}

static uint32_t set_dc_cal(int slow)
{
    if (g_cfg.layout != LAYOUT_G3) return ST_BAD_CFG;
    if (slow) {
        if (!g_dc_slow) {
            for (uint32_t i = 0; i < G3_DC_WORDS; i++) {
                uint32_t w = REG32(G3_DC_BASE + i * G3_DC_STEP);
                if ((w & 0x00ffff00u) != 0x00000100u) return ST_BAD_CFG;
                g_dc_saved[i] = w;
            }
        }
        for (uint32_t i = 0; i < G3_DC_WORDS; i++)
            REG32(G3_DC_BASE + i * G3_DC_STEP) = G3_DC_TRACK;
        DSB();
        g_dc_slow = 1u;
    } else if (g_dc_slow) {
        for (uint32_t i = 0; i < G3_DC_WORDS; i++)
            REG32(G3_DC_BASE + i * G3_DC_STEP) = g_dc_saved[i];
        DSB();
        g_dc_slow = 0u;
    }
    return ST_OK;
}

static void restore_digital_stock(void)
{
    search_release();
    if (g_dc_slow) (void)set_dc_cal(0);
    if (g_cfg.layout == LAYOUT_G3) {
        for (uint32_t i = 0; i < 5u; i++) REG32(g_cfg.slot[i]) = g_cfg.stock[i];
    } else {
        set_bw_code(5u);
        REG32(g_cfg.slot[1]) = g_cfg.stock[1];
        REG32(g_cfg.slot[2]) = g_cfg.stock[2];
    }
    DSB();
}

/* Gate B: re-park the analog tune into the link-context channel slots on every block, so the
 * stock digital re-acquisition cannot pull the shared receiver off the analog channel. Data-only
 * writes to the board-validated config slots (never instruction memory, no pre-boot patch). The
 * analog values are snapshotted at arm time, which the AP does right after a tune, so no channel
 * constant is hard-coded here. Disarm restores stock ownership. */
static int g_gate_on;
static uint32_t g_gate_n;
static uint32_t g_gate_addr[5];
static uint32_t g_gate_val[5];

static void gate_reassert(void)
{
    for (uint32_t i = 0; i < g_gate_n; i++) REG32(g_gate_addr[i]) = g_gate_val[i];
    DSB();
}

static uint32_t read_cur_nf(void)
{
    uint32_t v = REG32(g_cfg.rf_cur_nf);
    return (g_cfg.layout == LAYOUT_G3) ? (v & 0xffffu) : ((v >> 16) & 0xffffu);
}

RK_COLD static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms)
{
    int was_held = g_search_held;
    if (was_held) search_release();
    if (g_cfg.layout == LAYOUT_G3) {
        uint32_t bw0 = REG32(g_cfg.slot[0]) & 0xffff0000u;
        uint32_t bw1 = REG32(g_cfg.slot[4]) & 0xffff0000u;
        uint32_t flg = REG32(g_cfg.slot[1]) & 0x0000ffffu;
        REG32(g_cfg.slot[0]) = bw0 | nf;
        REG32(g_cfg.slot[1]) = flg | (nf << 16);
        REG32(g_cfg.slot[3]) = bw0 | nf;
        REG32(g_cfg.slot[4]) = bw1 | nf;
    } else {
        REG32(g_cfg.slot[1]) = (REG32(g_cfg.slot[1]) & 0x0000ffffu) | (nf << 16);
        REG32(g_cfg.slot[2]) = (REG32(g_cfg.slot[2]) & 0xffff0000u) | nf;
    }
    DSB();
    uint32_t cur = 0u, ms = 0u;
    for (; ms < 800u; ms++) {
        cur = read_cur_nf();
        if (cur == nf) break;
        VTASK_DELAY(1);
    }
    if (cur == nf && ms > 0u) {
        VTASK_DELAY(35); /* RFIC PLL/AGC settle after CUR_NF updates (OpenDJI measurement) */
    }
    if (was_held && cur == nf) (void)search_hold();
    if (out_ms) *out_ms = ms;
    return cur;
}

static uint32_t isqrt32(uint32_t x)
{
    uint32_t r = 0u, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else { r >>= 1; }
        bit >>= 2;
    }
    return r;
}

/* ---- Dump engine programming (shared by capture / stream) ---- */
static void dump_stop(uint32_t base)
{
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    DSB_ISB();
}

RK_COLD static void dump_arm_dst(uint32_t base, uint32_t dst, uint32_t cfg, uint32_t len, uint32_t ant_mask,
                         uint32_t sf_count, uint32_t tap)
{
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    DSB_ISB();
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = cfg;
    REG32(base + 0x28u) = len;
    REG32(base + 0x2cu) = dst;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    DSB_ISB();
    REG32(base + 0x30u) = 0u;

    REG32(g_cfg.rxdfe_dump_ctl + 0x04u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x08u) = sf_count & 0xffffu;
    REG32(g_cfg.rxdfe_dump_ctl + 0x0cu) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x10u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x14u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x20u) = 0u;
    DSB();
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 1u | (tap << 8) | ((ant_mask & 0xffu) << 16);
}

RK_COLD static void run_iq_stream_i8(void *dev, uint32_t ant_sel, uint32_t decim,
                             uint32_t total_out_bytes, uint32_t shift)
{
    uint32_t base = get_live_dump_base();
    const uint32_t ring_base = rk_iq_dst();
    const uint32_t ring_len  = rk_iq_max();
    if (decim < 1u) decim = 1u;
    if (decim > 4u) decim = 4u;
    if (total_out_bytes == 0u) total_out_bytes = 0x00400000u;
    uint32_t ant_mask = (ant_sel == 1u) ? 0x08u : 0x04u;
    uint32_t word_off = (ant_sel == 1u) ? 1u : 0u;

    dump_arm_dst(base, ring_base, 0x00103100u, ring_len, ant_mask, 0xffffu, 1u);

    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_I8, XTASK_GET_TICK(), total_out_bytes };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto stop;

    for (uint32_t w = 0; w < 100u; w++) {
        uint32_t cur = REG32(base + 0x5cu);
        if (cur >= ring_base && cur < ring_base + ring_len) break;
        VTASK_DELAY(1);
    }

    uint32_t rd_off = 0u, out_sent = 0u, stalls = 0u;
    uint32_t in_stride = 8u * decim;
    while (out_sent < total_out_bytes) {
        uint32_t wr = REG32(base + 0x5cu);
        if (wr < ring_base || wr >= ring_base + ring_len) {
            VTASK_DELAY(1);
            if (++stalls > 500u) break;
            continue;
        }
        uint32_t wr_off = (wr - ring_base) & ~7u;
        uint32_t avail = (wr_off >= rd_off) ? (wr_off - rd_off) : (ring_len - rd_off + wr_off);
        if (avail > (ring_len * 3u) / 4u) {
            rd_off = ((wr_off + ring_len - (ring_len / 4u)) % ring_len) & ~7u;
            avail = ring_len / 4u;
        }
        if (avail < in_stride * 256u) {
            if (avail < in_stride * 64u) VTASK_DELAY(1);
            if (++stalls > 2000u) break;
            continue;
        }
        stalls = 0u;
        uint32_t max_pairs = (total_out_bytes - out_sent) / 2u;
        if (max_pairs > RK_OUT_BYTES / 2u) max_pairs = RK_OUT_BYTES / 2u;
        uint32_t avail_pairs = avail / in_stride;
        if (max_pairs > avail_pairs) max_pairs = avail_pairs;
        if (max_pairs == 0u) continue;

        uint8_t *scratch = rk_stream_scratch();
        int8_t *dst = (int8_t *)scratch;
        for (uint32_t k = 0; k < max_pairs; k++) {
            int32_t acc_i = 0, acc_q = 0;
            for (uint32_t d = 0; d < decim; d++) {
                uint32_t w = *(const volatile uint32_t *)(uintptr_t)(ring_base + rd_off + word_off * 4u);
                acc_i += (int16_t)(w & 0xffffu);
                acc_q += (int16_t)(w >> 16);
                rd_off += 8u;
                if (rd_off >= ring_len) rd_off = 0u;
            }
            if (decim == 2u) { acc_i >>= 1; acc_q >>= 1; }
            else if (decim == 4u) { acc_i >>= 2; acc_q >>= 2; }
            if (shift > 0u) { acc_i >>= shift; acc_q >>= shift; }
            if (acc_i > 127) acc_i = 127; else if (acc_i < -128) acc_i = -128;
            if (acc_q > 127) acc_q = 127; else if (acc_q < -128) acc_q = -128;
            dst[2u * k] = (int8_t)acc_i;
            dst[2u * k + 1u] = (int8_t)acc_q;
        }
        uint32_t nbytes = max_pairs * 2u;
        if (usb_send_all(dev, scratch, nbytes) < 0) break;
        out_sent += nbytes;
    }
stop:
    dump_stop(base);
}

RK_COLD static void run_iq_stream_raw(void *dev, uint32_t total_out_bytes, uint32_t ant_mask,
                              uint32_t bw_code, uint32_t tap_sel)
{
    uint32_t base = get_live_dump_base();
    if (total_out_bytes == 0u) total_out_bytes = 0x00400000u;
    if (ant_mask == 0u) ant_mask = 0x04u;
    uint32_t tap = (tap_sel == 2u) ? 0u : 1u;
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);

    const uint32_t ring_base = rk_iq_dst();
    const uint32_t ring_len  = (ring_base == RK_QUIET_RING_BASE) ? RK_QUIET_RING_LEN : 0x00180000u;

    dump_stop(base);
    VTASK_DELAY(2);
    dump_arm_dst(base, ring_base, tap ? 0x00103100u : 0x00123100u, ring_len, ant_mask, 0xffffu, tap);

    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_RAW, XTASK_GET_TICK(), total_out_bytes };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto stop_raw;

    for (uint32_t w = 0; w < 100u; w++) {
        uint32_t cur = REG32(base + 0x5cu);
        if (cur >= ring_base && cur < ring_base + ring_len) break;
        VTASK_DELAY(1);
    }

    uint32_t rd_off = 0u, out_sent = 0u, stalls = 0u;
    while (out_sent < total_out_bytes) {
        uint32_t wr = REG32(base + 0x5cu);
        if (wr < ring_base || wr >= ring_base + ring_len) {
            VTASK_DELAY(1);
            if (++stalls > 500u) break;
            continue;
        }
        uint32_t wr_off = (wr - ring_base) & ~63u;
        uint32_t avail = (wr_off >= rd_off) ? (wr_off - rd_off) : (ring_len - rd_off + wr_off);
        if (avail > (ring_len * 3u) / 4u) {
            rd_off = ((wr_off + ring_len - (ring_len / 4u)) % ring_len) & ~63u;
            avail = ring_len / 4u;
        }
        uint32_t rem = total_out_bytes - out_sent;
        uint32_t need = rem < 65536u ? rem : 65536u;
        if (avail < need) {
            if (avail < 16384u) VTASK_DELAY(1);
            if (++stalls > 2000u) break;
            continue;
        }
        stalls = 0u;
        uint32_t contig = ring_len - rd_off;
        uint32_t chunk = need > contig ? contig : need;
        if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(ring_base + rd_off), chunk) < 0) break;
        rd_off += chunk;
        if (rd_off >= ring_len) rd_off = 0u;
        out_sent += chunk;
    }
stop_raw:
    dump_stop(base);
}

static int usb_send_all_profiled(void *dev, const uint8_t *src, uint32_t len,
                                 uint64_t *call_cycles, uint64_t *wait_cycles)
{
    uint32_t sent = 0, retries = 0;
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > 65536u) chunk = 65536u;
        uint32_t t = call_cycles ? rk_dwt_cycles() : 0u;
        int n = DEV_WRITE(dev, 0, src + sent, chunk);
        if (call_cycles) *call_cycles += rk_dwt_cycles() - t;
        if (n > 0) {
            if ((uint32_t)n > chunk) return -1;
            sent += (uint32_t)n;
            retries = 0;
        } else {
            if (++retries > 500u) return -1;
            t = wait_cycles ? rk_dwt_cycles() : 0u;
            VTASK_DELAY(1);
            if (wait_cycles) *wait_cycles += rk_dwt_cycles() - t;
        }
    }
    return (int)sent;
}

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    return usb_send_all_profiled(dev, src, len, NULL, NULL);
}

static void send_rsp(void *dev, uint32_t cmd, uint32_t status, const void *payload, uint32_t len)
{
    struct odji_rsp hdr = { ODJI_MAGIC, cmd, status, len };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) return;
    if (len > 0 && payload != NULL) usb_send_all(dev, (const uint8_t *)payload, len);
}

#ifdef RK_USB_TX_POOL
#include "rk_usb_pool.h"
#endif

/* One-shot capture into SHARERAM. cfg bit17 = raw ADC tap. */
/* RECKED: a time stamp with sub-ms resolution: the FreeRTOS tick (ms) plus the SysTick down
 * counter inside that ms. stamp[0] tick, [1] SysTick VAL, [2] LOAD, [3] CTRL (bit 0 = running).
 * Elapsed inside the ms = (LOAD - VAL) / (LOAD + 1). Read-only access to the SysTick block. */
#define SYST_CSR 0xe000e010u
#define SYST_RVR 0xe000e014u
#define SYST_CVR 0xe000e018u
static void rk_stamp(uint32_t *stamp)
{
    uint32_t t, v;
    for (uint32_t i = 0; i < 4u; i++) {
        t = XTASK_GET_TICK();
        v = REG32(SYST_CVR);
        if (XTASK_GET_TICK() == t) break;
    }
    stamp[0] = t;
    stamp[1] = v;
    stamp[2] = REG32(SYST_RVR);
    stamp[3] = REG32(SYST_CSR);
}

RK_COLD static uint32_t run_iq_capture(uint32_t cfg, uint32_t len, uint32_t ant_mask, uint32_t sf_count,
                               uint32_t timeout_ms, uint32_t *out_st, uint32_t *stamp)
{
    uint32_t base = get_live_dump_base();
    uint32_t dst = rk_iq_dst();
    uint32_t max_len = rk_iq_max();
    if (cfg == 0u)        cfg = 0x00103100u;
    if (len == 0u)        len = 0x00078000u;
    if (len > max_len)    len = max_len;
    if (ant_mask == 0u)   ant_mask = 0x0cu;
    if (sf_count == 0u)   sf_count = 0xffffu;
    if (timeout_ms == 0u) timeout_ms = 250u;
    uint32_t tap = ((cfg & 0x00020000u) == 0u) ? 1u : 0u;

    dump_arm_dst(base, dst, cfg, len, ant_mask, sf_count, tap);

    uint32_t st = 0u, prev_st = 0u, wrapped = 0u, settle = 0u;
    for (uint32_t t = 0; t < timeout_ms; t++) {
        st = REG32(base + 0x5cu);
        if (stamp) rk_stamp(stamp);   /* taken right after the pointer it goes with */
        if (st >= dst) {
            if (prev_st > st) { wrapped = 1u; break; }
            if (st >= dst + len) break;
            if (sf_count != 0xffffu) {
                uint32_t done_sf = (REG32(g_cfg.rxdfe_dump_ctl + 0x10u) >> 16) & 0xffu;
                if (done_sf >= sf_count && st > dst) {
                    if (st == prev_st) { if (++settle >= 3u) break; }
                    else settle = 0u;
                }
            }
            prev_st = st;
        }
        VTASK_DELAY(1);
    }
    dump_stop(base);
    if (out_st) *out_st = wrapped ? (st | 1u) : st;
    return len;
}

/* ---- Recked block stream (CMD_IQ_STREAM_BLK). a0 = ant (0 A2, 1 A3), a1 = fmt (8: int8 I/Q,
 * 2 bytes per sample; 4: int4 I/Q, 1 byte, I in the low nibble; 6: int6 I/Q, 4 samples in 6 bytes,
 * each a 12-bit code I | Q << 6, little-endian; full rate only; 5: signed FM phase difference,
 * one byte per sample at full rate, 127 codes per pi radians; with a0 = 2 and a two-antenna
 * demod plugin (RK_DEMOD_DUAL) A2 + A3 feed it; a0 = 3 = "all": four antennas into a
 * RK_DEMOD_QUAD plugin, else A2 + A3 into a dual one, else A2; a0 = 4..7: one antenna, RXDFE0..3),
 * a2 = bytes to send (0 = 64 MB),
 * a3 = decim (1 or 2: average of 2 input samples) | ring layout << 8 (TEMPORARY, see below).
 * Every block is RK_BLK_BYTES: a 32-byte header, then the samples. The header carries the
 * absolute index of the block's first input sample since the stream started, so the host sees
 * exactly where the stream fell behind and skipped ahead, and a SysTick stamp for the V-sync timebase.
 * Each block scales itself from the previous block's peak (shift in the header): int4 needs it.
 * Continuous across requests: the dump keeps running when a request ends, and the next request
 * with the same antenna / format / decim carries on at the next sample (same absolute index, same
 * demod state), so the host sees one unbroken stream. If the gap between requests outran the ring,
 * the first block says how many samples were lost (known gap, no resync). Any other command stops
 * the dump (rk_stream_park) and the next stream starts over at index 0.
 * The ring is read in 32-byte bursts (four 8-byte samples, LDM) instead of one uncached word per
 * sample, which is what limited CMD_IQ_STREAM_I8 to ~10 MB/s. */
#define RK_BLK_MAGIC  0x31424b52u   /* "RKB1" */
#define RK_BLK_BYTES  32768u
_Static_assert(2u * RK_BLK_BYTES == RK_OUT_BYTES, "USB ping-pong fits in the output window");
#define RK_FMT_FM_S8  5u         /* one signed phase-difference byte per IQ sample */
struct __attribute__((packed)) rk_blk_hdr {
    uint32_t magic, seq;
    uint32_t abs_lo, abs_hi;   /* input-sample index of the first sample (stream start = 0) */
    uint32_t tick, cvr;        /* SysTick when the block's last input sample was in the ring */
    uint32_t nsamp;            /* output samples in the block */
    uint32_t info;             /* fmt | decim << 8 | shift << 16 | skipped << 24 (samples lost before)
                                * FM-S8 (no shift): bits 16-23 = level, 8 log2(mean |x|^2) of the first
                                * antenna (0.376 dB per code); bits 25-31 = AGC gain state + 1 read at
                                * the block start (0 = no CMD_SET_AGC source) */
};
_Static_assert(sizeof(struct rk_blk_hdr) == 32u, "rk_analogd parses a 32-byte block header");

#if defined(RK_USB_WRITE_RELEASES_BUFFER) || defined(RK_PERSISTENT_FM)
#include "rk_usb_tx.h"
#endif

#ifdef RK_PERSISTENT_FM
#if !defined(RK_G3_SHARED_SCRATCH) || !defined(RK_USB_WRITE_RELEASES_BUFFER)
#error Persistent FM needs the G3 output window and verified USB write ownership
#endif

#include "rk_fm_handoff.h"

enum rk_fm_task_state { RK_FM_IDLE, RK_FM_START, RK_FM_RUNNING, RK_FM_EXITING };

static struct {
    struct rk_tx_queue queue;
    uint32_t state, stop, owner, lease_tick;
    uint32_t ant, flags;
    uint64_t next_abs, usb_calls, usb_wait;
    int first;
} g_fm_task;
static void *g_fm_task_handle;
static unsigned g_fm_task_attempted, g_fm_task_available;
#endif

#if defined(RK_USB_WRITE_RELEASES_BUFFER) && !defined(RK_PERSISTENT_FM)
#define RK_ASYNC_TX_WORKER
#endif

#ifdef RK_ASYNC_TX_WORKER

/* This worker requires the firmware's positive DEV_WRITE result to release those
 * bytes of the source buffer, including on partial writes. Enable it only on a
 * profile where that native driver contract has been checked. */
static struct {
    struct rk_tx_queue queue;
    void *dev;
    uint32_t remaining;
    uint32_t failed;
    uint32_t stop;
    uint32_t cancelled;
    uint64_t cycles, call_cycles, wait_cycles;
    uint64_t next_abs;
    unsigned have_abs;
} g_tx;
static void *g_tx_handle;
static unsigned g_tx_attempted, g_tx_available;

static void rk_tx_worker(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t remaining = __atomic_load_n(&g_tx.remaining, __ATOMIC_ACQUIRE);
        if (!remaining) { VTASK_DELAY(1); continue; }
        if (__atomic_load_n(&g_tx.stop, __ATOMIC_ACQUIRE)) {
            g_tx.cancelled = remaining;
            __atomic_store_n(&g_tx.remaining, 0u, __ATOMIC_RELEASE);
            continue;
        }
        int i = rk_tx_take(&g_tx.queue);
        if (i < 0) { VTASK_DELAY(1); continue; }
        uint8_t *block = (uint8_t *)(uintptr_t)(RK_OUT_CACHED_BASE + (unsigned)i * RK_BLK_BYTES);
        struct rk_blk_hdr *h = (struct rk_blk_hdr *)block;
        if (h->nsamp) {
            uint64_t abs = ((uint64_t)h->abs_hi << 32) | h->abs_lo;
            if (g_tx.have_abs && abs != g_tx.next_abs) {
                h->info |= 1u << 24;
                rk_dcache_clean((uint32_t)(uintptr_t)block, sizeof(*h));
            }
            g_tx.next_abs = abs + h->nsamp;
            g_tx.have_abs = 1u;
        }
        uint32_t start = rk_dwt_cycles();
        int n = usb_send_all_profiled(g_tx.dev, block, RK_BLK_BYTES,
                                       &g_tx.call_cycles, &g_tx.wait_cycles);
        g_tx.cycles += rk_dwt_cycles() - start;
        rk_tx_release(&g_tx.queue, (unsigned)i);
        if (n < 0) {
            g_tx.failed = 1u;
            remaining = 1u;
        }
        __atomic_store_n(&g_tx.remaining, remaining - 1u, __ATOMIC_RELEASE);
    }
}

static unsigned rk_tx_ensure_worker(void)
{
    if (!g_tx_attempted) {
        struct kal_task_attr tx = {0};
        tx.name = "recked_utx";
        tx.stack_size = 0x1000u;
        tx.priority = RK_TASK_PRIO;
        tx.entry = rk_tx_worker;
        g_tx_available = KAL_TASK_CREATE(&g_tx_handle, &tx) == 0;
        g_tx_attempted = 1u;
    }
    return g_tx_available;
}

static void rk_tx_begin(void *dev, uint32_t nblk, int resume)
{
    g_tx.queue = (struct rk_tx_queue){0};
    g_tx.dev = dev;
    g_tx.failed = 0u;
    g_tx.stop = 0u;
    g_tx.cancelled = 0u;
    g_tx.cycles = g_tx.call_cycles = g_tx.wait_cycles = 0u;
    if (!resume) g_tx.have_abs = 0u;
    __atomic_store_n(&g_tx.remaining, nblk, __ATOMIC_RELEASE);
}

static uint32_t rk_tx_remaining(void)
{
    return __atomic_load_n(&g_tx.remaining, __ATOMIC_ACQUIRE);
}

static uint32_t rk_tx_end(void)
{
    __atomic_store_n(&g_tx.stop, 1u, __ATOMIC_RELEASE);
    while (rk_tx_remaining()) VTASK_DELAY(1);
    return g_tx.failed ? 0u : g_tx.cancelled;
}

static unsigned rk_tx_pending(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < 2; i++)
        count += __atomic_load_n(&g_tx.queue.slot[i], __ATOMIC_ACQUIRE) != RK_TX_FREE;
    return count;
}
#endif

static inline uint32_t rk_q(int32_t v, uint32_t sh, uint32_t fmt)
{
    v >>= sh;
    if (fmt == 4u) return (uint32_t)__builtin_arm_ssat(v, 4) & 0x0fu;
    if (fmt == 6u) return (uint32_t)__builtin_arm_ssat(v, 6) & 0x3fu;
    return (uint32_t)__builtin_arm_ssat(v, 8) & 0xffu;
}

/* AGC gain state source (CMD_SET_AGC): a word in L1C DTCM, read once per block */
static struct { uint32_t addr, shift, mask; } g_agc;

static inline uint32_t rk_agc_code(void)
{
    if (!g_agc.addr) return 0u;
    uint32_t v = (REG32(g_agc.addr) >> g_agc.shift) & g_agc.mask;
    return (v > 126u ? 126u : v) + 1u;
}

/* 8 log2(v), 3 fraction bits taken linearly from the mantissa (error < 0.09 octave) */
static inline uint32_t rk_log2q3(uint64_t v)
{
    if (!v) return 0u;
    uint32_t hi = (uint32_t)(v >> 32);
    uint32_t msb = hi ? 63u - (uint32_t)__builtin_clz(hi) : 31u - (uint32_t)__builtin_clz((uint32_t)v);
    uint32_t frac = msb >= 3u ? (uint32_t)(v >> (msb - 3u)) & 7u : ((uint32_t)v << (3u - msb)) & 7u;
    return msb * 8u + frac;
}

#ifdef RK_DEMOD_QUAD_BLOCK
/* Measure the producer before interpreting the ring. Use 1 ms delay + DWT_CYCCNT
 * so even 32 B records at 491.52 MB/s (~491 KB in 1 ms) never wrap a 960 KiB ring. */
static unsigned probe_quad_stride(uint32_t base, uint32_t ring, uint32_t len,
                                  uint32_t cpt, uint32_t *offset)
{
    uint32_t stride = 0;
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)ring;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t first = REG32(base + 0x5cu);
        uint32_t c0 = rk_dwt_cycles();
        uint32_t t0 = XTASK_GET_TICK();
        VTASK_DELAY(1);
        uint32_t last = REG32(base + 0x5cu);
        uint32_t cyc = rk_dwt_cycles() - c0;
        uint32_t elapsed = XTASK_GET_TICK() - t0;
        if (first < ring || first >= ring + len || last < ring || last >= ring + len) {
            stride = 0;
            continue;
        }
        uint32_t bytes = last >= first ? last - first : len - (first - last);
#ifdef RK_DEMOD_IQ8X4
        unsigned observed = cpt ? quad8_stride_from_cycles(bytes, cyc, cpt)
                                : quad8_stride_from_rate(bytes, elapsed);
#else
        unsigned observed = cpt ? quad_stride_from_cycles(bytes, cyc, cpt)
                                : quad_stride_from_rate(bytes, elapsed);
#endif
        if (!observed || observed != stride) {
            stride = observed;
            continue;
        }

        static uint32_t snapshot[(QUAD_LAYOUT_RECORDS + 1) * 8];
        uint32_t pos = ((last - ring + len - 8192u) % len) & ~31u;
        uint32_t index = pos / 4u;
        unsigned span = (QUAD_LAYOUT_RECORDS + 1) * observed;
        rk_dcache_inv(ring + pos, span * 4u);
        for (unsigned i = 0; i < span; ++i) {
            snapshot[i] = words[index++];
            if (index == len / 4u) index = 0;
        }
#ifdef RK_DEMOD_IQ8X4
        if (quad8_layout_matches(snapshot, observed)) {
#else
        if (quad_layout_matches(snapshot, observed)) {
#endif
            *offset = last - ring;
            return observed;
        }
    }
    return 0;
}
#endif

/* The short ring is a bench option until the dump engine's wrap and pointer cadence
 * have been validated on actual hardware. The quiet ring is the production fallback. */
#ifdef RK_DMA_HALF_BYTES
_Static_assert(RK_DMA_HALF_BYTES == 32768u || RK_DMA_HALF_BYTES == RK_SUBFRAME_BYTES,
               "use a cache-aligned 32 KiB or one-subframe DMA half");
#endif

struct rk_dma_cursor {
    uint64_t laps;
    uint32_t previous, cycles;
};

static uint64_t rk_dma_observe(struct rk_dma_cursor *cursor, uint32_t sample, uint32_t ring_n)
{
    uint32_t now = rk_dwt_cycles();
    uint32_t elapsed = now - cursor->cycles;
    uint32_t wraps = sample < cursor->previous;
    /* Use the cursor for short polls. Infer extra wraps only when the timebase supports
     * it and the pointer moved. A stalled producer must never manufacture samples. */
    if (sample != cursor->previous && g_prof.cpt >= 64u) {
        uint32_t elapsed_samples = elapsed / (g_prof.cpt >> 6) * 240u;
        if (elapsed_samples >= ring_n / 2u)
            wraps = rk_stream_wraps(cursor->previous, sample, ring_n, elapsed_samples);
    }
    cursor->laps += (uint64_t)wraps * ring_n;
    if (sample != cursor->previous) cursor->cycles = now;
    cursor->previous = sample;
    return cursor->laps + sample;
}

static void rk_dma_wait(uint32_t *start)
{
    uint32_t now = rk_dwt_cycles();
    /* Poll briefly for the current cache line/span to complete. Yield when it stalls. */
    if (!g_prof.cpt || now - *start >= g_prof.cpt / 10u) {
        VTASK_DELAY(1);
        *start = rk_dwt_cycles();
        g_prof_v2.wait_cycles += *start - now;
    }
}

#ifdef RK_DMA_HALF_BYTES
static int g_short_dma_failed;

static int rk_dma_test_halves(uint32_t base, uint32_t ring_base)
{
    uint32_t end = ring_base + 2u * RK_DMA_HALF_BYTES;
    uint32_t start = rk_dwt_cycles();
    unsigned previous = 2, crossings = 0;
    while ((uint32_t)(rk_dwt_cycles() - start) < 3u * g_prof.cpt) {
        uint32_t ptr = REG32(base + 0x5cu);
        if (ptr < ring_base || ptr >= end) continue;
        unsigned half = ptr >= ring_base + RK_DMA_HALF_BYTES;
        if (previous != 2u && half != previous && ++crossings >= 3u) return 1;
        previous = half;
    }
    return 0;
}
#endif

#ifdef RK_DEMOD_IQ8X4
/* IQ8X4 needs no format word of its own: with ant mask 0x0f the dump engine writes the four
 * antennas as 8-bit I/Q, [I0 Q0 I1 Q1 I2 Q2 I3 Q3] a sample, under the stock word 0x00103100.
 * The records are only clean when all four antennas are in one path mode, which the radio's
 * start-up I/Q calibration sets per antenna (mode 2 or 3: the whole part of a ~4-sample
 * delay, the rest a 4-tap filter). rk_cal_align moves a mode-3 antenna to mode 2 with its
 * filter one tap later (the same delay), in the L1C table and in the result copy the
 * firmware copies back into it. RAM only; a radio start restores the calibration.
 *
 * Ported from tinkerglass mods/analog/hook/hook.c pk_cal_align (main 7e2587e, 2026-12-11;
 * the file is SPDX MIT, Copyright (c) 2026 LAP87 and contributors, OpenDJI-derived).
 * Evidence: reported by another implementation (fw 01.00.1600, 2026-12-09: "forced mode 2
 * on antenna 1 gave clean pairs at once"); not yet seen on our unit. Addresses are fw-1600
 * facts: G3 layout only. */
#define RK_L1C_CAL_MODE(a)   (0x7120eb50u + 2u * 0x70u + (a) * 0x1cu)
#define RK_L1C_CAL_RESULT(a) (0x73194b30u + (a) * 0x24u)
static void rk_cal_align(void)
{
    for (uint32_t i = 0; i < 4u; i++) {
        const uint32_t e = REG32(RK_L1C_CAL_MODE(i));
        if ((e & 0xffffu) || ((e >> 16) & 0xffu) != 3u) continue;  /* not calibrated, or mode 2 */
        const uint32_t w1 = REG32(RK_L1C_CAL_MODE(i) + 4u), w2 = REG32(RK_L1C_CAL_MODE(i) + 8u);
        const int32_t c0 = (int16_t)(w1 & 0xffffu), c1 = (int16_t)(w1 >> 16);
        const int32_t t3 = (int16_t)(w2 & 0xffffu) + (int16_t)(w2 >> 16);
        if (t3 > 511 || t3 < -512) continue;
        const uint32_t r = RK_L1C_CAL_RESULT(i);
        if ((REG32(r + 0x90u) & 0xffu) == 3u && REG32(r + 0xb0u)) {
            REG32(r + 0x90u) = (REG32(r + 0x90u) & ~0xffu) | 2u;
            REG32(r + 0x94u) = 0u;
            REG32(r + 0x98u) = (uint32_t)c0;
            REG32(r + 0x9cu) = (uint32_t)c1;
            REG32(r + 0xa0u) = (uint32_t)t3;
        }
        REG32(RK_L1C_CAL_MODE(i) + 4u) = (uint32_t)c0 << 16;
        REG32(RK_L1C_CAL_MODE(i) + 8u) = ((uint32_t)c1 & 0xffffu) | (uint32_t)t3 << 16;
        REG32(RK_L1C_CAL_MODE(i)) = (e & ~0xff0000u) | 2u << 16;
    }
}
#endif

/* the block stream between requests (zeroed .bss; the demod state is zero-filled as the contract says) */
static struct {
    uint32_t on, base, ring_base, ring_len, ant_sel, fmt, decim, lay, wsel, classic, classic4, auto_layout, cached;
    uint64_t rd_abs;
    struct rk_dma_cursor cursor;
    uint32_t rd_pos, sh, tick, sb, requested_modes;
    struct rk_demod_state fm;
#ifdef RK_DEMOD_QUAD_BLOCK
    struct quad_state quad_fm;
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
    struct classic_state fast_classic;
    struct classic4_state fast_classic4;
    uint64_t c4_guard_abs;
#ifdef RK_BENCH_METERS
    uint32_t bench_power[4], bench_valid, bench_clipped;
    uint32_t bench_agc;
    int bench_sampled;
#endif
#endif
} g_sp;

/* any command other than the block stream: stop a parked dump, the next stream starts over */
static void rk_stream_park(void)
{
    if (g_sp.on) dump_stop(g_sp.base);
    g_sp.on = 0u;
    rk_cache_off();
}

/* noinline: keeps the streaming path out of the RK_COLD command task in every build */
__attribute__((noinline)) static void run_iq_stream_blk(void *dev, uint32_t ant_sel, uint32_t fmt, uint32_t total_out_bytes,
                              uint32_t decim, int continuous)
{
#ifndef RK_PERSISTENT_FM
    (void)continuous;
#endif
#ifdef RK_CLASSIC_ONLY
    const uint32_t classic = fmt == RK_FMT_FM_S8;
#else
    const uint32_t classic = (decim & RK_FM_CLASSIC_FLAG) != 0;
#endif
    const uint32_t auto_layout = (decim & RK_FM_AUTO_LAYOUT_FLAG) != 0;
#ifdef RK_DEMOD_PACKED_CLASSIC
    const uint32_t classic4 = g_cfg.layout == LAYOUT_G3 && fmt == RK_FMT_FM_S8 &&
                              (decim & RK_FM_CLASSIC_4ANT_FLAG) != 0;
#else
    const uint32_t classic4 = 0u;
#endif
    const uint32_t use_quiet = (g_cfg.layout == LAYOUT_G3) || ((decim & RK_FM_QUIET_RING_FLAG) != 0);
    const uint32_t lay = (decim >> 8) & 0xfu;
#ifdef RK_DEMOD_IQ8X4
    const uint32_t requested_modes = decim & (RK_FM_ASYNC_USB_FLAG | RK_FM_DMA_HALVES_FLAG | RK_FM_BENCH_FLAG |
                                              RK_FM_IQ8X4_FLAG);
#else
    const uint32_t requested_modes = decim & (RK_FM_ASYNC_USB_FLAG | RK_FM_DMA_HALVES_FLAG | RK_FM_BENCH_FLAG);
#endif
    decim &= 0xffu;
    uint32_t dual_dup = ((lay & 3u) != 2u) ? 1u : 0u;
#ifdef RK_DEMOD_QUAD
    uint32_t quad_dup = (((lay >> 2) & 3u) == 1u) ? 1u : 0u;
#endif
    uint32_t base = get_live_dump_base();
    const uint32_t ring_base = use_quiet ? RK_QUIET_RING_BASE : IQ_DUMP_DST;
    const uint32_t default_ring_len = use_quiet ? RK_QUIET_RING_LEN : 0x001e0000u;
    uint32_t ring_len = default_ring_len;
#ifdef RK_DEMOD_QUAD
    const uint32_t quad = (ant_sel == 3u && fmt == RK_FMT_FM_S8 && !classic4) ? 1u : 0u;
#else
    const uint32_t quad = 0u;
#endif
#ifdef RK_DEMOD_DUAL
    const uint32_t dual = (!quad && !classic4 && (ant_sel == 2u || ant_sel == 3u) && fmt == RK_FMT_FM_S8) ? 1u : 0u;
#else
    const uint32_t dual = 0u;
#endif
#ifdef RK_DEMOD_IQ8X4
    /* This build's quad path reads IQ8X4 records only. The request must say so (an 8 B record
     * has the size of a dual IQ16 record, so an older daemon must not get them by accident). */
    const uint32_t iq8 = quad && !classic;
#else
    const uint32_t iq8 = 0u;
    (void)iq8;
#endif
    uint32_t sb = dual && dual_dup ? 16u : 8u;
#ifdef RK_DEMOD_QUAD
    if (quad) sb = quad_dup ? 32u : 16u;
#endif
#ifdef RK_DEMOD_IQ8X4
    if (iq8) sb = quad_dup ? 16u : 8u;
#endif
    uint32_t ring_n = ring_len / sb;
    if (fmt != 4u && fmt != 6u && fmt != RK_FMT_FM_S8) fmt = 8u;
    if (decim != 2u || fmt == 6u || fmt == RK_FMT_FM_S8) decim = 1u;
    if (total_out_bytes == 0u) total_out_bytes = 0x04000000u;
    uint32_t nblk = total_out_bytes / RK_BLK_BYTES;
    if (nblk == 0u) nblk = 1u;
    const uint32_t data_bytes = RK_BLK_BYTES - (uint32_t)sizeof(struct rk_blk_hdr);
    const uint32_t nsamp = ((fmt == 4u || fmt == RK_FMT_FM_S8) ? data_bytes :
                           (fmt == 6u ? data_bytes / 6u * 4u : data_bytes / 2u)) & ~3u;
    const uint32_t nin = nsamp * decim;
    uint32_t wsel = (ant_sel == 1u) ? 1u : 0u;
    uint32_t ant_mask = (ant_sel == 1u) ? 0x08u : 0x04u;
    const uint32_t one_rx = (ant_sel >= 4u && ant_sel <= 7u) ? 1u : 0u;
    if (one_rx) ant_mask = 1u << (ant_sel - 4u);
    if (dual) ant_mask = 0x0cu;
    if (quad) ant_mask = 0x0fu;
    uint32_t start_rx = one_rx ? ant_sel - 4u : ant_sel == 1u ? 3u : 2u;
    if (classic4) ant_mask = 1u << start_rx;

    rk_dwt_start();
    if (!g_prof.cpt) {
        uint32_t t0 = XTASK_GET_TICK(), c0 = rk_dwt_cycles();
        VTASK_DELAY(4);
        uint32_t ticks = XTASK_GET_TICK() - t0;
        if (ticks) g_prof.cpt = (rk_dwt_cycles() - c0) / ticks;
    }

    struct rk_demod_state *fm = &g_sp.fm;
    uint64_t rd_abs = 0u;
    struct rk_dma_cursor cursor = { .cycles = rk_dwt_cycles() };
    uint32_t rd_pos = 0u;
    uint32_t sh = 4u, skipped = 0u;
    const int resume = !continuous && g_sp.on && g_sp.base == base && g_sp.ring_base == ring_base &&
                       g_sp.ant_sel == ant_sel && g_sp.fmt == fmt && g_sp.decim == decim &&
                       g_sp.lay == lay && g_sp.classic == classic && g_sp.classic4 == classic4 &&
                       g_sp.auto_layout == auto_layout && g_sp.requested_modes == requested_modes &&
                       (uint32_t)(XTASK_GET_TICK() - g_sp.tick) < 100u;
    if (resume) {
        sb = g_sp.sb;
        ring_len = g_sp.ring_len;
        ring_n = ring_len / sb;
        dual_dup = dual && sb == 16u;
#ifdef RK_DEMOD_QUAD
        quad_dup = quad && sb == (iq8 ? 16u : 32u);
#endif
        rd_abs = g_sp.rd_abs; rd_pos = g_sp.rd_pos;
        cursor = g_sp.cursor; sh = g_sp.sh; wsel = g_sp.wsel;
    } else {
        rk_stream_park();
        g_prof_v2 = (struct rk_prof_stats_v2){0};
        g_prof.blocks = 0u; g_prof.samples = 0u; g_prof.overruns = 0u; g_prof.stalls = 0u;
        g_prof.max_backlog_bytes = 0u; g_prof.total_cycles_lo = 0u; g_prof.total_cycles_hi = 0u;
        g_prof.inv_cycles = 0u; g_prof.demod_cycles = 0u; g_prof.clean_cycles = 0u;
        g_prof.usb_cycles = 0u; g_prof.block_cycles_max = 0u;
        g_sp.fm = (struct rk_demod_state){0};
#ifdef RK_DEMOD_MODE_SELECT
        rk_demod_set_classic(fm, classic);
#endif
        rk_demod_reset(fm);
#ifdef RK_DEMOD_QUAD_BLOCK
        g_sp.quad_fm = (struct quad_state){0};
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
        g_sp.fast_classic = (struct classic_state){0};
        g_sp.fast_classic4 = (struct classic4_state){0};
        g_sp.fast_classic4.antenna = (uint8_t)start_rx;
#ifdef RK_BENCH_METERS
        g_sp.bench_sampled = 0;
#endif
#endif
        if (use_quiet) rk_cache_on();
        g_prof.cache_active = g_rk_cache_on;
#ifdef RK_DMA_HALF_BYTES
        if ((requested_modes & RK_FM_DMA_HALVES_FLAG) && g_cfg.layout == LAYOUT_G3 &&
            !g_short_dma_failed && !quad && !dual &&
            fmt == RK_FMT_FM_S8 && g_prof.cpt) {
            uint32_t candidate = 2u * RK_DMA_HALF_BYTES;
            dump_arm_dst(base, ring_base, 0x00103100u, candidate, ant_mask, 0xffffu, 1u);
            if (rk_dma_test_halves(base, ring_base)) ring_len = candidate;
            else g_short_dma_failed = 1;
        }
#endif
        uint32_t armed = 1u;
#ifdef RK_DEMOD_IQ8X4
        /* IQ8X4: G3 only, asked for by name, all four antennas in one path mode first */
        if (iq8) armed = g_cfg.layout == LAYOUT_G3 && (requested_modes & RK_FM_IQ8X4_FLAG);
        if (iq8 && armed) rk_cal_align();
#endif
        if (armed) dump_arm_dst(base, ring_base, 0x00103100u, ring_len, ant_mask, 0xffffu, 1u);
        ring_n = ring_len / sb;
        cursor.cycles = rk_dwt_cycles();
#ifdef RK_DEMOD_QUAD_BLOCK
        if (quad && !classic && (auto_layout || iq8)) {
            uint32_t offset;
            /* IQ8X4 is never streamed on trust: not armed, or a rate or byte layout that is
             * not IQ8X4, ends the request with RK_FM_STATUS_LAYOUT (rk_analogd: Classic) */
            unsigned stride = armed ? probe_quad_stride(base, ring_base, ring_len, g_prof.cpt,
                                                        &offset) : 0u;
            if (!stride) {
                struct odji_rsp fail = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, RK_FM_STATUS_LAYOUT, 0u };
                dump_stop(base);
                rk_cache_off();
                if (!continuous) (void)usb_send_all(dev, (const uint8_t *)&fail, sizeof(fail));
                return;
            }
            sb = stride * 4u;
            ring_n = ring_len / sb;
            quad_dup = stride == (iq8 ? 4u : 8u);
            cursor.previous = offset / sb;
            cursor.cycles = rk_dwt_cycles();
            rd_pos = cursor.previous & ~7u;
            rd_abs = rd_pos;
        }
#endif
    }
#ifdef RK_ASYNC_TX_WORKER
    unsigned async_active = !continuous && (requested_modes & RK_FM_ASYNC_USB_FLAG) &&
                            g_cfg.layout == LAYOUT_G3 && g_rk_cache_on &&
                            fmt == RK_FMT_FM_S8 && decim == 1u && rk_tx_ensure_worker();
    unsigned async_started = 0u;
    unsigned usb_drops = 0u;
#endif
    uint32_t b = 0, padding = 0;
    g_sp.on = 0u;
    struct odji_rsp hdr0 = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, ST_OK, nblk * RK_BLK_BYTES };
    if (!continuous && usb_send_all(dev, (const uint8_t *)&hdr0, sizeof(hdr0)) < 0) goto stop;

    if (!resume) {
        for (uint32_t w = 0; w < 100u; w++) {
            uint32_t cur = REG32(base + 0x5cu);
            if (cur >= ring_base && cur < ring_base + ring_len) break;
            VTASK_DELAY(1);
        }
        if (dual && (lay & 3u) == 0u) {
            for (uint32_t w = 0; w < 20u; w++) {
                uint32_t cur = REG32(base + 0x5cu);
                if (cur >= ring_base + 64u * 16u && cur < ring_base + ring_len) break;
                VTASK_DELAY(1);
            }
            rk_dcache_inv(ring_base, 64u * 16u);
            uint32_t rep = 0u, chg = 0u;
            uint32_t f0 = REG32(ring_base), f1 = REG32(ring_base + 4u);
            for (uint32_t k = 0; k < 64u; k++) {
                uint32_t a0 = REG32(ring_base + 16u * k),     a1 = REG32(ring_base + 16u * k + 4u);
                uint32_t b0 = REG32(ring_base + 16u * k + 8u), b1 = REG32(ring_base + 16u * k + 12u);
                if (a0 == b0 && a1 == b1) rep++;
                if (a0 != f0 || a1 != f1) chg++;
            }
            if (chg >= 8u) {
                dual_dup = (rep >= 48u) ? 1u : 0u;
                sb = dual_dup ? 16u : 8u;
                ring_n = ring_len / sb;
            }
        }
        if (one_rx) {
            for (uint32_t w = 0; w < 20u; w++) {
                uint32_t cur = REG32(base + 0x5cu);
                if (cur >= ring_base + 256u * 8u && cur < ring_base + ring_len) break;
                VTASK_DELAY(1);
            }
            rk_dcache_inv(ring_base, 256u * 8u);
            uint32_t e0 = 0u, e1 = 0u;
            for (uint32_t k = 0; k < 256u; k++) {
                uint32_t w0 = REG32(ring_base + 8u * k), w1 = REG32(ring_base + 8u * k + 4u);
                int32_t a = (int16_t)w0, c = (int32_t)w0 >> 16, d = (int16_t)w1, f = (int32_t)w1 >> 16;
                e0 += (uint32_t)(a < 0 ? -a : a) + (uint32_t)(c < 0 ? -c : c);
                e1 += (uint32_t)(d < 0 ? -d : d) + (uint32_t)(f < 0 ? -f : f);
            }
            wsel = e1 > e0 ? 1u : 0u;
        }
    }

    (void)dual_dup;
    uint8_t *out = (use_quiet && g_rk_cache_on) ? (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE : rk_stream_scratch();
    uint32_t out_bpp = (fmt == RK_FMT_FM_S8 || fmt == 4u) ? 1u : (fmt == 8u ? 2u : 0u);
    uint32_t span_max = (quad || classic || classic4) ? 1024u : 4096u;
    uint32_t half_samples = ring_len != default_ring_len ? ring_n / 2u : 0u;
    g_prof_v2.guard_samples = half_samples ? half_samples : ring_n / 4u;
    g_prof_v2.flags = (classic ? 1u : 0u) | (classic4 ? 2u : 0u) | (half_samples ? 4u : 0u);
#ifdef RK_ASYNC_TX_WORKER
    if (async_active) g_prof_v2.flags |= 8u;
#endif
    uint64_t cache_half = UINT64_MAX;
    uint32_t dma_tick = XTASK_GET_TICK(), wait_start = rk_dwt_cycles();
#if RK_STREAM_YIELD_MS
    uint32_t yield_tick = XTASK_GET_TICK();
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
    uint32_t last_c4_tick = XTASK_GET_TICK();
    uint64_t c4_guard_abs = resume ? g_sp.c4_guard_abs : 0u;
#endif
#ifdef RK_ASYNC_TX_WORKER
    if (async_active) {
        rk_tx_begin(dev, nblk, resume);
        async_started = 1u;
    }
#endif
#ifdef RK_PERSISTENT_FM
    unsigned fm_drops = 0u;
    if (continuous) {
        if (!g_rk_cache_on) goto fm_exit;
        g_prof_v2.flags |= 16u;
        __atomic_store_n(&g_fm_task.state, RK_FM_RUNNING, __ATOMIC_RELEASE);
    }
#endif
    for (;;) {
#if RK_STREAM_YIELD_MS
        if (XTASK_GET_TICK() - yield_tick >= RK_STREAM_YIELD_MS) {
            VTASK_DELAY(1);
            yield_tick = XTASK_GET_TICK();
        }
#endif
#if defined(RK_ASYNC_TX_WORKER) || defined(RK_PERSISTENT_FM)
        int slot = -1;
#endif
#ifdef RK_PERSISTENT_FM
        if (continuous) {
            uint32_t renewed = __atomic_load_n(&g_fm_task.lease_tick, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&g_fm_task.stop, __ATOMIC_ACQUIRE) ||
                rk_fm_lease_expired(XTASK_GET_TICK(), renewed)) goto fm_exit;
            slot = rk_tx_reserve(&g_fm_task.queue, b, &fm_drops);
            /* One producer and one USB owner guarantee a free or unclaimed slot. */
            if (slot < 0) goto fm_exit;
            out = (uint8_t *)(uintptr_t)(RK_OUT_CACHED_BASE + (unsigned)slot * RK_BLK_BYTES);
        } else
#endif
#ifdef RK_ASYNC_TX_WORKER
        if (async_active) {
            uint32_t remaining = rk_tx_remaining();
            if (!remaining) {
                if (g_tx.failed) goto stop;
                b = nblk;
                break;
            }
            if (remaining <= 2u && rk_tx_pending() >= remaining) {
                VTASK_DELAY(1);
                continue;
            }
            slot = rk_tx_reserve(&g_tx.queue, b, &usb_drops);
            if (slot < 0) goto stop;
            out = (uint8_t *)(uintptr_t)(RK_OUT_CACHED_BASE + (unsigned)slot * RK_BLK_BYTES);
        } else
#endif
        if (b == nblk) break;
        uint32_t blk_c0 = rk_dwt_cycles();
        uint32_t blk_in_done = 0u, blk_out_done = 0u;
        uint32_t peak = 0u;
        uint64_t pw = 0u;
        struct rk_blk_hdr *h = (struct rk_blk_hdr *)out;
        uint8_t *dst = out + sizeof(struct rk_blk_hdr);
        uint32_t agc_code = rk_agc_code();
        uint32_t st[4] = {0};

        while (blk_in_done < nin) {
#ifdef RK_PERSISTENT_FM
            if (continuous && __atomic_load_n(&g_fm_task.stop, __ATOMIC_ACQUIRE)) {
                rk_tx_release(&g_fm_task.queue, (unsigned)slot);
                goto fm_exit;
            }
#endif
#ifdef RK_ASYNC_TX_WORKER
            if (async_active && !rk_tx_remaining()) {
                rk_tx_release(&g_tx.queue, (unsigned)slot);
                if (g_tx.failed) goto stop;
                /* Any captured-but-unsent samples stay visible in the next abs index. */
                b = nblk;
                goto stream_done;
            }
#endif
            if (g_gate_on) gate_reassert();
            uint32_t wr = REG32(base + 0x5cu);
            if (blk_in_done == 0u) rk_stamp(st);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                g_prof.stalls++;
                rk_dma_wait(&wait_start);
                if ((uint32_t)(XTASK_GET_TICK() - dma_tick) > 500u) goto dma_failed;
                continue;
            }
            uint32_t wr_s = (wr - ring_base) / sb;
            if (wr_s != cursor.previous) dma_tick = XTASK_GET_TICK();
            uint64_t wnow = rk_dma_observe(&cursor, wr_s, ring_n);
#ifdef RK_DEMOD_PACKED_CLASSIC
            if (classic4 && blk_in_done == 0u) {
                if (c4_guard_abs) {
                    if (wnow < c4_guard_abs) {
                        rk_dma_wait(&wait_start);
                        if ((uint32_t)(XTASK_GET_TICK() - dma_tick) > 500u) goto dma_failed;
                        continue;
                    }
                    rd_pos = (wr_s + ring_n - (uint32_t)(wnow - c4_guard_abs) % ring_n) % ring_n;
                    rd_abs = c4_guard_abs;
                    cache_half = UINT64_MAX;
                    c4_guard_abs = 0u;
                    skipped = 1u;
                    g_sp.fast_classic4.previous = 0u;
                    g_sp.fast_classic4.lane_known = 0u;
                } else {
                    uint32_t now_t = XTASK_GET_TICK();
                    if (now_t != last_c4_tick) {
                        last_c4_tick = now_t;
#ifdef RK_BENCH_METERS
                        unsigned bench = (requested_modes & RK_FM_BENCH_FLAG) != 0u;
                        uint32_t meter_agc = bench ? rk_agc_code() : 0u;
#endif
                        uint32_t ticks[4], power[4];
                        for (unsigned i = 0; i < 4u; i++) {
                            ticks[i] = REG32(RXDFE_TICKS(i));
                            power[i] = REG32(RXDFE_POWER(i));
                        }
#ifdef RK_BENCH_METERS
                        if (bench) {
                            unsigned valid = 0u, clipped = 0u;
                            for (unsigned i = 0; i < 4u; i++) {
                                uint32_t level = power[i] & 0xffffffu;
                                int fresh = g_sp.fast_classic4.started
                                    ? ticks[i] != g_sp.fast_classic4.last_ticks[i] : ticks[i] != 0u;
                                g_sp.bench_power[i] = rk_log2q3(level);
                                if (fresh && level && level < 0xffffffu) valid |= 1u << i;
                                if (fresh && level == 0xffffffu) clipped |= 1u << i;
                            }
                            g_sp.bench_valid = valid;
                            g_sp.bench_clipped = clipped;
                            g_sp.bench_agc = meter_agc;
                            g_sp.bench_sampled = meter_agc == rk_agc_code();
                        }
#endif
                        unsigned prev = g_sp.fast_classic4.antenna;
                        unsigned next = classic4_select(&g_sp.fast_classic4, ticks, power);
                        if (next != prev) {
                            REG32(g_cfg.rxdfe_dump_ctl + 0x00u) =
                                1u | (1u << 8) | ((1u << next) << 16);
                            DSB();
                            /* Discard the uncertain switching interval before starting a new FM
                             * run. One subframe is the conservative bench guard until measured. */
                            c4_guard_abs = (wnow + RK_SUBFRAME_BYTES / sb + 7u) & ~(uint64_t)7u;
                            continue;
                        }
                    }
                }
            }
#endif
            uint64_t backlog = wnow - rd_abs;
            if (backlog * sb > g_prof.max_backlog_bytes)
                g_prof.max_backlog_bytes = (uint32_t)(backlog * sb);
            uint32_t in_progress = half_samples ? wr_s % half_samples : 0u;
            uint32_t depth = half_samples ? half_samples + in_progress : ring_n * 3u / 4u;
            if (backlog > depth) {
                /* Discard any partial block. A header can describe only one contiguous run. */
                uint32_t behind = half_samples ? depth : ring_n / 4u;
                uint64_t to = (wnow - behind) & ~(uint64_t)7u;
                if (to >= rd_abs) {
                    if (half_samples) g_prof_v2.missed_halves += (uint32_t)(to - rd_abs + rd_pos % half_samples) / half_samples;
                    skipped = 1u;
                    rd_pos = (wr_s + ring_n - (uint32_t)(wnow - to)) % ring_n;
                    rd_abs = to;
                    backlog = wnow - rd_abs;
                    blk_in_done = blk_out_done = peak = 0u;
                    pw = 0u;
                    cache_half = UINT64_MAX;
                    g_prof.overruns++;
                    rk_demod_reset(fm);
#ifdef RK_DEMOD_QUAD_BLOCK
                    g_sp.quad_fm = (struct quad_state){0};
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
                    g_sp.fast_classic.previous = 0;
                    g_sp.fast_classic4.previous = 0;
#endif
                }
            }
            uint32_t until_end = ring_n - rd_pos;
            if (half_samples && rd_pos < half_samples) until_end = half_samples - rd_pos;
            uint32_t ready = (uint32_t)backlog;
            if (half_samples) {
                /* Exclude the whole writer-owned half, even if its early bytes are visible. */
                ready = rk_stream_dma_completed(ready, wr_s, half_samples);
            }
            uint32_t want = nin - blk_in_done;
            if (want > span_max) want = span_max;
            if (want > until_end) want = until_end;
            /* Preserve an efficient kernel span except near a half boundary or block end. */
            if (ready < want) {
                rk_dma_wait(&wait_start);
                if ((uint32_t)(XTASK_GET_TICK() - dma_tick) > 500u) goto dma_failed;
                continue;
            }
            wait_start = rk_dwt_cycles();

            if (blk_in_done == 0u) {
                h->magic = RK_BLK_MAGIC; h->seq = continuous ? b & RK_BENCH_SEQ_MASK : b;
#if defined(RK_DEMOD_PACKED_CLASSIC) && defined(RK_BENCH_METERS)
                if ((requested_modes & RK_FM_BENCH_FLAG) && classic4 && g_sp.bench_sampled &&
                    g_sp.bench_agc == agc_code) {
                    unsigned chain = b & 3u;
                    h->seq = rk_bench_meter_seq(b, chain, g_sp.fast_classic4.antenna,
                                               g_sp.bench_power[chain],
                                               (g_sp.bench_valid >> chain) & 1u,
                                               (g_sp.bench_clipped >> chain) & 1u);
                }
#endif
                h->abs_lo = (uint32_t)rd_abs; h->abs_hi = (uint32_t)(rd_abs >> 32);
                h->tick = st[0]; h->cvr = st[1];
                h->nsamp = nsamp;
                h->info = fmt | (decim << 8) | ((fmt == RK_FMT_FM_S8 ? 0u : sh) << 16) |
                          ((skipped ? 1u : 0u) << 24) | (agc_code << 25);
                if (skipped) {
                    rk_demod_reset(fm);
#ifdef RK_DEMOD_QUAD_BLOCK
                    g_sp.quad_fm = (struct quad_state){0};
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
                    g_sp.fast_classic.previous = 0;
                    g_sp.fast_classic4.previous = 0;
#endif
                }
                skipped = 0u;
            }

            uint32_t tc0 = rk_dwt_cycles();
            if (half_samples) {
                uint32_t half_pos = rd_pos < half_samples ? 0u : half_samples;
                uint64_t generation = rd_abs - (rd_pos - half_pos);
                if (generation != cache_half) {
                    rk_dcache_inv(ring_base + half_pos * sb, half_samples * sb);
                    cache_half = generation;
                }
            } else {
                rk_dcache_inv(ring_base + rd_pos * sb, want * sb);
            }
            uint32_t tc1 = rk_dwt_cycles();
            g_prof.inv_cycles += tc1 - tc0;
            g_prof_v2.inv_cycles += tc1 - tc0;

            uint32_t pos = rd_pos;
#ifdef RK_DEMOD_QUAD_BLOCK
            if (quad && !classic) {
                const uint32_t *iq = (const uint32_t *)(uintptr_t)ring_base;
#ifdef RK_DEMOD_IQ8X4
                pw += quad8_ring(&g_sp.quad_fm, iq, ring_n, &pos, dst + blk_out_done, want, sb / 4u);
#else
                pw += quad_ring(&g_sp.quad_fm, iq, ring_n, &pos, dst + blk_out_done, want, sb / 4u);
#endif
                blk_out_done += want;
            } else
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
            if (classic4) {
                const uint32_t *iq = (const uint32_t *)(uintptr_t)ring_base;
                pw += classic4_ring(&g_sp.fast_classic4, iq, ring_n, &pos, dst + blk_out_done, want, wsel);
                blk_out_done += want;
            } else if (dual && classic) {
                const uint32_t *iq = (const uint32_t *)(uintptr_t)ring_base;
                pw += classic_ring(&g_sp.fast_classic, iq, ring_n, &pos, dst + blk_out_done, want, sb / 4u);
                blk_out_done += want;
            } else
#endif
            for (uint32_t k = 0; k < want; k += 4u) {
                uint32_t g[4];
                uint32_t src = ring_base + pos * sb;
#if defined(RK_DEMOD_QUAD) && !defined(RK_DEMOD_QUAD_BLOCK)
                if (quad) {
                    uint32_t g16[32];
                    const uint32_t nb = quad_dup ? 4u : 2u, stp = quad_dup ? 8u : 4u;
                    for (uint32_t u = 0; u < nb; u++)
                        __asm__ volatile("ldm %0, {r4-r6, r8-r12}\n\tstm %1, {r4-r6, r8-r12}"
                                         : : "r"(src + 32u * u), "r"(g16 + 8u * u)
                                         : "r4", "r5", "r6", "r8", "r9", "r10", "r11", "r12", "memory");
                    pos += 4u; if (pos >= ring_n) pos = 0u;
                    {
                        int32_t a = (int16_t)g16[0], c = (int32_t)g16[0] >> 16;
                        pw += (uint32_t)(a * a) + (uint32_t)(c * c);
                    }
                    for (uint32_t j = 0; j < 4u * stp; j += stp)
                        dst[blk_out_done++] = rk_demod_step4(fm, &g16[j]);
                    continue;
                }
#endif
#if defined(RK_DEMOD_DUAL) && !defined(RK_DEMOD_PACKED_CLASSIC)
                if (dual) {
                    uint32_t g16[16];
                    const uint32_t nb = dual_dup ? 2u : 1u, stp = dual_dup ? 4u : 2u;
                    for (uint32_t u = 0; u < nb; u++)
                        __asm__ volatile("ldm %0, {r4-r6, r8-r12}\n\tstm %1, {r4-r6, r8-r12}"
                                         : : "r"(src + 32u * u), "r"(g16 + 8u * u)
                                         : "r4", "r5", "r6", "r8", "r9", "r10", "r11", "r12", "memory");
                    pos += 4u; if (pos >= ring_n) pos = 0u;
                    {
                        int32_t a = (int16_t)g16[0], c = (int32_t)g16[0] >> 16;
                        pw += (uint32_t)(a * a) + (uint32_t)(c * c);
                    }
                    for (uint32_t j = 0; j < 4u * stp; j += stp)
                        dst[blk_out_done++] = rk_demod_step2(fm, (int16_t)g16[j], (int32_t)g16[j] >> 16,
                                                (int16_t)g16[j + 1u], (int32_t)g16[j + 1u] >> 16);
                    continue;
                }
#endif
                if (wsel)
                    __asm__ volatile("ldm %0, {r4-r6, r8-r12}\n\tstm %1, {r5, r8, r10, r12}"
                                     : : "r"(src), "r"(g)
                                     : "r4", "r5", "r6", "r8", "r9", "r10", "r11", "r12", "memory");
                else
                    __asm__ volatile("ldm %0, {r4-r6, r8-r12}\n\tstm %1, {r4, r6, r9, r11}"
                                     : : "r"(src), "r"(g)
                                     : "r4", "r5", "r6", "r8", "r9", "r10", "r11", "r12", "memory");
                uint32_t w0 = g[0], w1 = g[1], w2 = g[2], w3 = g[3];
                pos += 4u; if (pos >= ring_n) pos = 0u;
                int32_t i0 = (int16_t)w0, q0 = (int32_t)w0 >> 16, i1 = (int16_t)w1, q1 = (int32_t)w1 >> 16;
                int32_t i2 = (int16_t)w2, q2 = (int32_t)w2 >> 16, i3 = (int16_t)w3, q3 = (int32_t)w3 >> 16;
                if (fmt == RK_FMT_FM_S8) {
                    pw += (uint32_t)(i0 * i0) + (uint32_t)(q0 * q0);
                    dst[blk_out_done++] = rk_demod_step(fm, i0, q0);
                    dst[blk_out_done++] = rk_demod_step(fm, i1, q1);
                    dst[blk_out_done++] = rk_demod_step(fm, i2, q2);
                    dst[blk_out_done++] = rk_demod_step(fm, i3, q3);
                    continue;
                }
                if (decim == 2u) {
                    i0 = (i0 + i1) >> 1; q0 = (q0 + q1) >> 1; i1 = (i2 + i3) >> 1; q1 = (q2 + q3) >> 1;
                    peak |= (uint32_t)(i0 ^ (i0 >> 31)) | (uint32_t)(q0 ^ (q0 >> 31)) |
                            (uint32_t)(i1 ^ (i1 >> 31)) | (uint32_t)(q1 ^ (q1 >> 31));
                    if (fmt == 4u) {
                        dst[blk_out_done++] = (uint8_t)(rk_q(i0, sh, 4u) | (rk_q(q0, sh, 4u) << 4));
                        dst[blk_out_done++] = (uint8_t)(rk_q(i1, sh, 4u) | (rk_q(q1, sh, 4u) << 4));
                    } else {
                        *(uint32_t *)(void *)(dst + blk_out_done) = rk_q(i0, sh, 8u) | (rk_q(q0, sh, 8u) << 8) |
                                                   (rk_q(i1, sh, 8u) << 16) | (rk_q(q1, sh, 8u) << 24);
                        blk_out_done += 4u;
                    }
                } else {
                    peak |= (uint32_t)(i0 ^ (i0 >> 31)) | (uint32_t)(q0 ^ (q0 >> 31)) |
                            (uint32_t)(i2 ^ (i2 >> 31)) | (uint32_t)(q3 ^ (q3 >> 31));
                    if (fmt == 6u) {
                        uint32_t c0 = rk_q(i0, sh, 6u) | (rk_q(q0, sh, 6u) << 6);
                        uint32_t c1 = rk_q(i1, sh, 6u) | (rk_q(q1, sh, 6u) << 6);
                        uint32_t c2 = rk_q(i2, sh, 6u) | (rk_q(q2, sh, 6u) << 6);
                        uint32_t c3 = rk_q(i3, sh, 6u) | (rk_q(q3, sh, 6u) << 6);
                        uint32_t lo = c0 | (c1 << 12) | (c2 << 24);
                        uint16_t *d16 = (uint16_t *)(void *)(dst + blk_out_done);
                        d16[0] = (uint16_t)lo;
                        d16[1] = (uint16_t)(lo >> 16);
                        d16[2] = (uint16_t)((c2 >> 8) | (c3 << 4));
                        blk_out_done += 6u;
                    } else if (fmt == 4u) {
                        *(uint32_t *)(void *)(dst + blk_out_done) =
                            (rk_q(i0, sh, 4u) | (rk_q(q0, sh, 4u) << 4)) |
                            ((rk_q(i1, sh, 4u) | (rk_q(q1, sh, 4u) << 4)) << 8) |
                            ((rk_q(i2, sh, 4u) | (rk_q(q2, sh, 4u) << 4)) << 16) |
                            ((rk_q(i3, sh, 4u) | (rk_q(q3, sh, 4u) << 4)) << 24);
                        blk_out_done += 4u;
                    } else {
                        *(uint32_t *)(void *)(dst + blk_out_done) = rk_q(i0, sh, 8u) | (rk_q(q0, sh, 8u) << 8) |
                                                   (rk_q(i1, sh, 8u) << 16) | (rk_q(q1, sh, 8u) << 24);
                        *(uint32_t *)(void *)(dst + blk_out_done + 4u) = rk_q(i2, sh, 8u) | (rk_q(q2, sh, 8u) << 8) |
                                                         (rk_q(i3, sh, 8u) << 16) | (rk_q(q3, sh, 8u) << 24);
                        blk_out_done += 8u;
                    }
                }
            }
            (void)out_bpp;
            uint32_t demod_cycles = rk_dwt_cycles() - tc1;
            g_prof.demod_cycles += demod_cycles;
            g_prof_v2.demod_cycles += demod_cycles;
            if (half_samples) {
                uint32_t after = REG32(base + 0x5cu);
                uint64_t wafter = after >= ring_base && after < ring_base + ring_len
                    ? rk_dma_observe(&cursor, (after - ring_base) / sb, ring_n) : wnow + ring_n;
                if (rk_stream_dma_overwritten(cache_half, wafter, ring_n)) {
                    /* The writer entered this half during invalidation or FM processing. */
                    g_prof_v2.overlap_blocks++;
                    cache_half = UINT64_MAX;
                    blk_in_done = blk_out_done = peak = 0u;
                    pw = 0u;
                    // Reposition from the next observed writer position before trying again.
                    skipped = 1u;
                    if (after < ring_base || after >= ring_base + ring_len) goto dma_failed;
                    uint32_t ws = (after - ring_base) / sb;
                    uint32_t behind = ws % half_samples;
                    rd_abs = wafter - behind;
                    rd_pos = ws - behind;
                    g_prof.overruns++;
                    rk_demod_reset(fm);
#ifdef RK_DEMOD_PACKED_CLASSIC
                    g_sp.fast_classic.previous = 0;
                    g_sp.fast_classic4.previous = 0;
#endif
                    continue;
                }
            }
            rd_abs += want;
            rd_pos = pos;
            blk_in_done += want;
        }

        if (fmt == RK_FMT_FM_S8) {
            uint32_t lp = rk_log2q3(pw), ln = rk_log2q3(nin / 4u);
            uint32_t lv = lp > ln ? lp - ln : 0u;
            h->info |= (lv > 255u ? 255u : lv) << 16;
        }
        uint32_t bits = 32u - (uint32_t)__builtin_clz(peak | 1u);
        uint32_t room = (fmt == 4u) ? 4u : (fmt == 6u ? 6u : 8u);
        sh = bits > room ? bits - room : 0u;

        uint32_t tcl0 = rk_dwt_cycles();
        rk_dcache_clean((uint32_t)(uintptr_t)out, RK_BLK_BYTES);
        uint32_t tu0 = rk_dwt_cycles();
        g_prof.clean_cycles += tu0 - tcl0;
        g_prof_v2.clean_cycles += tu0 - tcl0;

#ifdef RK_PERSISTENT_FM
        if (continuous) {
            rk_tx_publish(&g_fm_task.queue, (unsigned)slot, b);
            g_prof.blocks++;
            g_prof.samples += nsamp;
        } else
#endif
#ifdef RK_ASYNC_TX_WORKER
        if (async_active) {
            rk_tx_publish(&g_tx.queue, (unsigned)slot, b);
        } else
#endif
        {
            if (usb_send_all_profiled(dev, out, RK_BLK_BYTES,
                                      &g_prof_v2.usb_cycles, &g_prof_v2.wait_cycles) < 0) goto stop;
            uint32_t usb_cycles = rk_dwt_cycles() - tu0;
            g_prof.usb_cycles += usb_cycles;
            g_prof.blocks++;
            g_prof.samples += nsamp;
        }
        uint32_t blk_cyc = rk_dwt_cycles() - blk_c0;
        if (blk_cyc > g_prof.block_cycles_max) g_prof.block_cycles_max = blk_cyc;
        uint64_t tot = ((uint64_t)g_prof.total_cycles_hi << 32) | g_prof.total_cycles_lo;
        tot += blk_cyc;
        g_prof.total_cycles_lo = (uint32_t)tot;
        g_prof.total_cycles_hi = (uint32_t)(tot >> 32);
        b++;
    }
#ifdef RK_ASYNC_TX_WORKER
stream_done:
    if (async_started) {
        g_prof.blocks += nblk;
        g_prof.samples += nblk * nsamp;
        g_prof.usb_cycles += (uint32_t)g_tx.cycles;
        g_prof_v2.usb_cycles += g_tx.call_cycles;
        g_prof_v2.wait_cycles += g_tx.wait_cycles;
        g_prof_v2.usb_drops += usb_drops;
    }
#endif
    if (b == nblk) {
        g_sp.on = 1u; g_sp.base = base; g_sp.ring_base = ring_base; g_sp.ring_len = ring_len;
        g_sp.ant_sel = ant_sel; g_sp.fmt = fmt; g_sp.decim = decim; g_sp.lay = lay;
        g_sp.classic = classic; g_sp.classic4 = classic4; g_sp.auto_layout = auto_layout;
        g_sp.cached = g_rk_cache_on;
        g_sp.requested_modes = requested_modes;
        g_sp.rd_abs = rd_abs; g_sp.rd_pos = rd_pos; g_sp.cursor = cursor;
        g_sp.sb = sb; g_sp.sh = sh; g_sp.wsel = wsel;
        g_sp.tick = XTASK_GET_TICK();
#ifdef RK_DEMOD_PACKED_CLASSIC
        g_sp.c4_guard_abs = c4_guard_abs;
#endif
        return;
    }
    goto stop;

dma_failed:
#ifdef RK_DMA_HALF_BYTES
    if (half_samples) g_short_dma_failed = 1;
#endif
#ifdef RK_PERSISTENT_FM
    if (continuous) goto fm_exit;
#endif
    padding = nblk - b;
#ifdef RK_ASYNC_TX_WORKER
    if (async_started) {
        padding = rk_tx_end();
        g_prof_v2.usb_cycles += g_tx.call_cycles;
        g_prof_v2.wait_cycles += g_tx.wait_cycles;
        g_prof_v2.usb_drops += usb_drops;
        async_started = 0u;
    }
#endif
stop:
#ifdef RK_ASYNC_TX_WORKER
    if (async_started) (void)rk_tx_end();
#endif
    dump_stop(base);
    if (padding) {
        /* Finish a committed response on DMA failure. These wire blocks carry no samples.
         * The next window starts a new capture, so the daemon reacquires sync. */
        uint8_t *blank = (use_quiet && g_rk_cache_on)
            ? (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE : rk_stream_scratch();
        memset(blank, 0, RK_BLK_BYTES);
        struct rk_blk_hdr *h = (struct rk_blk_hdr *)blank;
        h->magic = RK_BLK_MAGIC;
        h->info = fmt | (decim << 8) | (1u << 24);
        rk_dcache_clean((uint32_t)(uintptr_t)blank, RK_BLK_BYTES);
        while (padding--) if (usb_send_all(dev, blank, RK_BLK_BYTES) < 0) break;
    }
    rk_cache_off();
#ifdef RK_PERSISTENT_FM
    return;

fm_exit:
    dump_stop(base);
    g_prof_v2.usb_drops += fm_drops;
    /* The worker entry handles the MPU after USB has released its last slot. */
#endif
}

#ifdef RK_PERSISTENT_FM
static void rk_fm_finish(void)
{
    g_prof_v2.usb_cycles += g_fm_task.usb_calls;
    g_prof_v2.wait_cycles += g_fm_task.usb_wait;
    rk_cache_off();
    __atomic_store_n(&g_fm_task.owner, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fm_task.state, RK_FM_IDLE, __ATOMIC_RELEASE);
}

static void rk_fm_worker(void *arg)
{
    (void)arg;
    for (;;) {
        if (__atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE) != RK_FM_START) {
            VTASK_DELAY(1);
            continue;
        }
        run_iq_stream_blk(NULL, g_fm_task.ant, RK_FMT_FM_S8, 0u, g_fm_task.flags, 1);
        __atomic_store_n(&g_fm_task.state, RK_FM_EXITING, __ATOMIC_RELEASE);
        /* Last owner cleans up: either no USB call is active, or the USB task
         * gives up ownership after finishing the committed response. */
        if (rk_fm_offer_cleanup(&g_fm_task.owner)) rk_fm_finish();
    }
}

static int rk_fm_park(void)
{
    if (__atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE) == RK_FM_IDLE) return 1;
    __atomic_store_n(&g_fm_task.stop, 1u, __ATOMIC_RELEASE);
    uint32_t start = XTASK_GET_TICK();
    while (__atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE) != RK_FM_IDLE) {
        if (XTASK_GET_TICK() - start >= 250u) return 0;
        VTASK_DELAY(1);
    }
    return 1;
}

static unsigned rk_fm_ensure_worker(void)
{
    if (!g_fm_task_attempted) {
        struct kal_task_attr fm = {0};
        fm.name = "recked_fm";
        fm.stack_size = 0x1000u;
        fm.priority = RK_TASK_PRIO;
        fm.entry = rk_fm_worker;
        g_fm_task_available = KAL_TASK_CREATE(&g_fm_task_handle, &fm) == 0;
        g_fm_task_attempted = 1u;
    }
    return g_fm_task_available;
}

static void rk_fm_release_io(void)
{
    if (rk_fm_drop_io(&g_fm_task.owner)) rk_fm_finish();
}

/* The USB task owns this scratch. Send a well-formed empty block even when
 * the DMA worker failed after the response length was announced. */
static int rk_fm_send_padding(void *dev, uint32_t blocks)
{
    memset(g_mmio_buf, 0, sizeof(g_mmio_buf));
    struct rk_blk_hdr *h = (struct rk_blk_hdr *)(void *)g_mmio_buf;
    h->magic = RK_BLK_MAGIC;
    h->info = RK_FMT_FM_S8 | (1u << 8) | (1u << 24);
    rk_dcache_clean((uint32_t)(uintptr_t)g_mmio_buf, sizeof(g_mmio_buf));
    while (blocks--) {
        if (usb_send_all(dev, (const uint8_t *)g_mmio_buf, sizeof(*h)) < 0) return 0;
        const uint8_t *zeros = (const uint8_t *)g_mmio_buf + sizeof(*h);
        uint32_t left = RK_BLK_BYTES - sizeof(*h);
        while (left) {
            uint32_t n = sizeof(g_mmio_buf) - sizeof(*h);
            if (n > left) n = left;
            if (usb_send_all(dev, zeros, n) < 0) return 0;
            left -= n;
        }
    }
    return 1;
}

static int rk_fm_send_slot(void *dev, unsigned slot)
{
    uint8_t *block = (uint8_t *)(uintptr_t)(RK_OUT_CACHED_BASE + slot * RK_BLK_BYTES);
    struct rk_blk_hdr *h = (struct rk_blk_hdr *)block;
    uint64_t abs = ((uint64_t)h->abs_hi << 32) | h->abs_lo;
    if (g_fm_task.first || abs != g_fm_task.next_abs) {
        if (g_fm_task.first) h->seq = RK_FM_PERSISTENT_RESET_SEQ;
        else h->info |= 1u << 24;
        rk_dcache_clean((uint32_t)(uintptr_t)block, sizeof(*h));
    }
    g_fm_task.first = 0;
    g_fm_task.next_abs = abs + h->nsamp;
    int sent = usb_send_all_profiled(dev, block, RK_BLK_BYTES, &g_fm_task.usb_calls, &g_fm_task.usb_wait);
    rk_tx_release(&g_fm_task.queue, slot);
    return sent >= 0;
}

static void rk_fm_window(void *dev, const struct odji_req *req)
{
    const uint32_t ant = req->a0, flags = req->a3 & ~RK_FM_PERSISTENT_FLAG, bytes = req->a2;
    uint32_t state = __atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE);
    if (state != RK_FM_IDLE && (state != RK_FM_RUNNING || ant != g_fm_task.ant || flags != g_fm_task.flags)) {
        if (!rk_fm_park()) goto unavailable;
    }
    if (!rk_fm_ensure_worker()) goto unavailable;
    if (!rk_fm_take_io(&g_fm_task.owner)) goto unavailable;
    const uint32_t start = XTASK_GET_TICK();
    __atomic_store_n(&g_fm_task.lease_tick, start, __ATOMIC_RELEASE);
    state = __atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE);
    if (state == RK_FM_IDLE) {
        g_fm_task.queue = (struct rk_tx_queue){0};
        g_fm_task.ant = ant;
        g_fm_task.flags = flags;
        g_fm_task.usb_calls = g_fm_task.usb_wait = 0u;
        g_fm_task.first = 1;
        __atomic_store_n(&g_fm_task.stop, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_fm_task.state, RK_FM_START, __ATOMIC_RELEASE);
    }
    while ((state = __atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE)) == RK_FM_START) {
        if (XTASK_GET_TICK() - start >= 175u) break;
        VTASK_DELAY(1);
    }
    if (state != RK_FM_RUNNING) {
        __atomic_store_n(&g_fm_task.stop, 1u, __ATOMIC_RELEASE);
        rk_fm_release_io();
        (void)rk_fm_park();
        goto unavailable;
    }

    const struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, ST_OK, bytes };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto failed;
    uint32_t left = bytes / RK_BLK_BYTES;
    const uint32_t data_start = XTASK_GET_TICK();
    while (left) {
        if (__atomic_load_n(&g_fm_task.state, __ATOMIC_ACQUIRE) != RK_FM_RUNNING ||
            XTASK_GET_TICK() - data_start >= 800u) {
            __atomic_store_n(&g_fm_task.stop, 1u, __ATOMIC_RELEASE);
            if (!rk_fm_send_padding(dev, left)) goto failed;
            break;
        }
        int slot = rk_tx_take(&g_fm_task.queue);
        if (slot < 0) { VTASK_DELAY(1); continue; }
        if (!rk_fm_send_slot(dev, (unsigned)slot)) goto failed;
        left--;
    }
    rk_fm_release_io();
    if (left) (void)rk_fm_park(); /* padding ended this capture epoch */
    return;

failed:
    __atomic_store_n(&g_fm_task.stop, 1u, __ATOMIC_RELEASE);
    rk_fm_release_io();
    (void)rk_fm_park();
    return;

unavailable:
    send_rsp(dev, CMD_IQ_STREAM_BLK, ST_NO_LOCK, NULL, 0u);
}
#endif

RK_COLD static void do_scan_ch(void *opened, const struct odji_req *req)
{
    uint32_t nf = req->a0 & 0xffffu;
    if (!is_valid_5g_nf(nf)) { uint32_t e = ST_BAD_NF; send_rsp(opened, CMD_SCAN_CH, e, &e, 4u); return; }
    uint32_t lock_ms = 0u;
    uint32_t cur = tune_5g_sync(nf, &lock_ms);
    uint32_t cap_len = req->a1 ? req->a1 : 0x0003c000u;
    if (cap_len > 0x000f0000u) cap_len = 0x000f0000u;
    uint32_t dst = rk_iq_dst();
    uint32_t st = 0u;
    cap_len = run_iq_capture(0x00103100u, cap_len, 0x0cu, 2u, 80u, &st, NULL);
    uint32_t valid = (st & 1u) ? cap_len : ((st > dst) ? (st - dst) & ~7u : 0u);
    if (valid > cap_len) valid = cap_len;
    uint32_t nsamp = valid / 8u;
    if (nsamp > 16384u) nsamp = 16384u;
    int32_t s_i2 = 0, s_q2 = 0, s_i3 = 0, s_q3 = 0;
    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)dst;
    for (uint32_t k = 0; k < nsamp; k++) {
        uint32_t w2 = p[2u * k], w3 = p[2u * k + 1u];
        s_i2 += (int16_t)(w2 & 0xffffu); s_q2 += (int16_t)(w2 >> 16);
        s_i3 += (int16_t)(w3 & 0xffffu); s_q3 += (int16_t)(w3 >> 16);
    }
    int32_t mi2 = nsamp ? s_i2 / (int32_t)nsamp : 0, mq2 = nsamp ? s_q2 / (int32_t)nsamp : 0;
    int32_t mi3 = nsamp ? s_i3 / (int32_t)nsamp : 0, mq3 = nsamp ? s_q3 / (int32_t)nsamp : 0;
    uint32_t acc2 = 0, acc3 = 0, pk2 = 0, pk3 = 0;
    for (uint32_t k = 0; k < nsamp; k++) {
        uint32_t w2 = p[2u * k], w3 = p[2u * k + 1u];
        int32_t di2 = (int16_t)(w2 & 0xffffu) - mi2, dq2 = (int16_t)(w2 >> 16) - mq2;
        int32_t di3 = (int16_t)(w3 & 0xffffu) - mi3, dq3 = (int16_t)(w3 >> 16) - mq3;
        uint32_t e2 = (uint32_t)(di2 * di2 + dq2 * dq2);
        uint32_t e3 = (uint32_t)(di3 * di3 + dq3 * dq3);
        acc2 += (e2 + 8u) >> 4;
        acc3 += (e3 + 8u) >> 4;
        if (e2 > pk2) pk2 = e2;
        if (e3 > pk3) pk3 = e3;
    }
    uint32_t m2 = nsamp ? ((acc2 / nsamp) * 10000u + ((acc2 % nsamp) * 10000u) / nsamp) : 0u;
    uint32_t m3 = nsamp ? ((acc3 / nsamp) * 10000u + ((acc3 % nsamp) * 10000u) / nsamp) : 0u;
    uint32_t res[8] = { cur, lock_ms, nsamp, st, 4u * isqrt32(m2), isqrt32(pk2),
                        4u * isqrt32(m3), isqrt32(pk3) };
    send_rsp(opened, CMD_SCAN_CH, (cur == nf) ? ST_OK : ST_NO_LOCK, res, sizeof(res));
}

static const char k_profile_id[32] = RK_PROFILE_ID;

RK_COLD static void rk_sdr_task(void *arg)
{
    (void)arg;
    /* Self-test ladder: one console line per profile symbol, in the order they are first used,
     * so a first boot on a newly ported firmware shows which address is wrong (bringup.py
     * parses the "[RECKED-AP] Ln" lines; L1/L2 come from rk_omc_hook). */
    uint32_t t0 = XTASK_GET_TICK();
    AP_LOG(4, "[RECKED-AP] L3 task running, xTaskGetTickCount=%u profile=%s\r\n", t0, k_profile_id);
    VTASK_DELAY(100);
    uint32_t t1 = XTASK_GET_TICK();
    AP_LOG(4, "[RECKED-AP] L4 vTaskDelay(100) dt=%u\r\n", t1 - t0);
    VTASK_DELAY(1400);

    void *dev = NULL;
    for (int i = 0; i < 50 && !dev; i++) {
        dev = DEV_FIND_NAME("usb0bulk10");
        if (!dev) VTASK_DELAY(200);
    }
    if (!dev) { AP_LOG(4, "[RECKED-AP] L5 FAIL dev_find_name(usb0bulk10) = NULL\r\n"); for (;;) VTASK_DELAY(1000); }
    uint32_t dev_id = *(uint32_t *)((uint8_t *)dev + 12);
    AP_LOG(4, "[RECKED-AP] L5 dev_find_name ok dev=%p id=0x%08x\r\n", dev, dev_id);

    void *opened = DEV_OPEN_ID(dev_id, 3u);
    if (!opened) { AP_LOG(4, "[RECKED-AP] L6 FAIL dev_open_id(0x%08x) = NULL\r\n", dev_id); for (;;) VTASK_DELAY(1000); }
    AP_LOG(4, "[RECKED-AP] L6 dev_open_id ok, serving usb0bulk10\r\n");

    for (;;) {
        int n = DEV_READ(opened, 0, g_rx_buf, sizeof(g_rx_buf));
        if (n < 0) { VTASK_DELAY(20); continue; }
        if (n < (int)sizeof(struct odji_req)) continue;
        const struct odji_req *req = (const struct odji_req *)g_rx_buf;
        if (req->magic != ODJI_MAGIC) continue;

        /* RF commands need the runtime L1C layout first */
        int rf_cmd = (req->cmd == CMD_IQ_CAPTURE || req->cmd == CMD_IQ_CAPTURE_TS ||
                      req->cmd == CMD_IQ_ARM_ONLY ||
                      req->cmd == CMD_TUNE_5G || req->cmd == CMD_SET_BW || req->cmd == CMD_SCAN_CH ||
                      req->cmd == CMD_IQ_STREAM_I8 || req->cmd == CMD_IQ_STREAM_RAW ||
                      req->cmd == CMD_IQ_STREAM_BLK ||
                      req->cmd == CMD_RESTORE_DIGITAL);
        if (rf_cmd && !cfg_ok()) {
            uint32_t e = ST_NOT_CONFIGURED;
            send_rsp(opened, req->cmd, e, &e, 4u);
            continue;
        }

#ifdef RK_PERSISTENT_FM
        if (req->cmd == CMD_IQ_STREAM_BLK && (req->a3 & RK_FM_PERSISTENT_FLAG)) {
            if (g_cfg.layout == LAYOUT_G3 && req->a1 == RK_FMT_FM_S8 &&
                (req->a0 <= 1u || (req->a0 >= 4u && req->a0 <= 7u)) &&
                req->a2 && req->a2 <= 256u * RK_BLK_BYTES && req->a2 % RK_BLK_BYTES == 0u &&
                (req->a3 & 0xffu) == 1u && (req->a3 & RK_FM_CLASSIC_FLAG) != 0u)
                rk_fm_window(opened, req);
            else
                send_rsp(opened, req->cmd, ST_BAD_CFG, NULL, 0u);
            continue;
        }
        if (!rk_fm_park()) {
            send_rsp(opened, req->cmd, ST_NO_LOCK, NULL, 0u);
            continue;
        }
#endif
        if (req->cmd != CMD_IQ_STREAM_BLK) rk_stream_park();

        switch (req->cmd) {
        case CMD_PING: {
            uint32_t base = get_live_dump_base();
            uint32_t info[8] = { XTASK_GET_TICK(), REG32(base + 0x00u), REG32(base + 0x24u),
                                 REG32(base + 0x2cu), REG32(0x52040000u), REG32(0x5200c000u),
                                 base, REG32(0x731b6850u) };
            send_rsp(opened, CMD_PING, ST_OK, info, sizeof(info));
            break;
        }
        case CMD_INFO: {
            uint32_t info[12];
            info[0] = RK_HOOK_VERSION;
            info[1] = cfg_ok() ? 1u : 0u;
            info[2] = g_cfg.layout;
            /* bits 8 / 9: the demod plugin takes two / four antennas (rk_analogd ANT auto) */
#ifdef RK_DEMOD_DUAL
            info[2] |= 1u << 8;
#endif
#ifdef RK_DEMOD_QUAD
            info[2] |= RK_FM_CAP_QUAD << 8;
#endif
#ifdef RK_DEMOD_MODE_SELECT
            info[2] |= RK_FM_CAP_SELECT << 8;
#endif
#ifdef RK_DEMOD_QUAD_BLOCK
            info[2] |= (RK_FM_CAP_QUAD_BLOCK | RK_FM_CAP_QUAD_LAYOUT) << 8;
#endif
#ifdef RK_DEMOD_PACKED_CLASSIC
            info[2] |= RK_FM_CAP_FAST_CLASSIC << 8;
            if (g_cfg.layout == LAYOUT_G3)
                info[2] |= RK_FM_CAP_CLASSIC_4ANT << 8;
#endif
            info[2] |= RK_FM_CAP_CACHE << 8;
#ifdef RK_DEMOD_IQ8X4
            if (g_cfg.layout == LAYOUT_G3) info[2] |= RK_FM_CAP_IQ8X4 << 8;
#endif
#ifdef RK_PERSISTENT_FM
            if (g_cfg.layout == LAYOUT_G3) info[2] |= RK_FM_CAP_PERSISTENT << 8;
#endif
            info[3] = XTASK_GET_TICK();
            memcpy(&info[4], k_profile_id, 32);
            send_rsp(opened, CMD_INFO, ST_OK, info, sizeof(info));
            break;
        }
        case CMD_SET_CFG: {
            const struct rk_cfg *c = (const struct rk_cfg *)(g_rx_buf + sizeof(struct odji_req));
            if ((uint32_t)n < sizeof(struct odji_req) + sizeof(struct rk_cfg) || !validate_cfg(c)) {
                uint32_t e = ST_BAD_CFG;
                send_rsp(opened, CMD_SET_CFG, e, &e, 4u);
                break;
            }
            memcpy(&g_cfg, c, sizeof(g_cfg));
            uint32_t ok = 1u;
            send_rsp(opened, CMD_SET_CFG, ST_OK, &ok, 4u);
            break;
        }
        case CMD_R32: {
            uint32_t addr = req->a0 & ~3u, count = req->a1;
            if (count == 0u) count = 1u;
            if (count > 512u) count = 512u;
            if (in_l1c_itcm(addr, count * 4u)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_R32, e, &e, 4u); break; }
            for (uint32_t i = 0; i < count; i++) g_mmio_buf[i] = REG32(addr + i * 4u);
            send_rsp(opened, CMD_R32, ST_OK, g_mmio_buf, count * 4u);
            break;
        }
        case CMD_W32: {
            uint32_t addr = req->a0 & ~3u;
            if (is_write_forbidden(addr)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_W32, e, &e, 4u); break; }
            REG32(addr) = req->a1;
            uint32_t rb = REG32(addr);
            send_rsp(opened, CMD_W32, ST_OK, &rb, 4u);
            break;
        }
        case CMD_GATEB: {
            uint32_t e;
            if (!cfg_ok()) { e = ST_NOT_CONFIGURED; send_rsp(opened, CMD_GATEB, e, &e, 4u); break; }
            if (req->a0 == 0u) { g_gate_on = 0; e = ST_OK; send_rsp(opened, CMD_GATEB, e, &e, 4u); break; }
            /* arm: snapshot the channel slots the re-acquisition overwrites, with the analog
             * values currently in them (a tune has just set them). G3 = all 5; N3 = the 2 scan
             * slots (the bw slot is driven by set_bw_code, not re-parked here). */
            uint32_t idx[5], n;
            if (g_cfg.layout == LAYOUT_G3) { for (uint32_t i = 0; i < 5u; i++) idx[i] = i; n = 5u; }
            else { idx[0] = 1u; idx[1] = 2u; n = 2u; }
            for (uint32_t i = 0; i < n; i++)
                if (is_write_forbidden(g_cfg.slot[idx[i]] & ~3u)) {
                    e = ST_FORBIDDEN; send_rsp(opened, CMD_GATEB, e, &e, 4u); goto gateb_done;
                }
            for (uint32_t i = 0; i < n; i++) {
                g_gate_addr[i] = g_cfg.slot[idx[i]];
                g_gate_val[i] = REG32(g_cfg.slot[idx[i]]);
            }
            g_gate_n = n; g_gate_on = 1;
            e = ST_OK; send_rsp(opened, CMD_GATEB, e, &e, 4u);
        gateb_done:
            break;
        }
        case CMD_READ_MEM: {
            uint32_t addr = req->a0, len = req->a1;
            if (len > IQ_DUMP_MAX) len = IQ_DUMP_MAX;
            if (in_l1c_itcm(addr, len)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_READ_MEM, e, &e, 4u); break; }
            send_rsp(opened, CMD_READ_MEM, ST_OK, (const void *)(uintptr_t)addr, len);
            break;
        }
        case CMD_IQ_CAPTURE: {
            uint32_t st = 0u;
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st, NULL);
            send_rsp(opened, CMD_IQ_CAPTURE, st, (const void *)(uintptr_t)rk_iq_dst(), len);
            break;
        }
        case CMD_IQ_CAPTURE_TS: {
            /* payload: 16-byte stamp (rk_stamp, taken with the final write pointer), then the ring */
            uint32_t st = 0u, stamp[4] = { 0u, 0u, 0u, 0u };
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st, stamp);
            struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_CAPTURE_TS, st, len + 16u };
            if (usb_send_all(opened, (const uint8_t *)&hdr, sizeof(hdr)) < 0) break;
            if (usb_send_all(opened, (const uint8_t *)stamp, 16u) < 0) break;
            usb_send_all(opened, (const uint8_t *)(uintptr_t)rk_iq_dst(), len);
            break;
        }
        case CMD_BENCH_TX: {
            uint32_t total = req->a0 ? req->a0 : 0x00400000u;
            struct odji_rsp hdr = { ODJI_MAGIC, CMD_BENCH_TX, XTASK_GET_TICK(), total };
            usb_send_all(opened, (const uint8_t *)&hdr, sizeof(hdr));
            uint32_t rem = total;
            uint32_t src = rk_iq_dst();
            while (rem > 0u) {
                uint32_t blk = rem > 0x00100000u ? 0x00100000u : rem;
                if (usb_send_all(opened, (const uint8_t *)(uintptr_t)src, blk) < 0) break;
                rem -= blk;
            }
            break;
        }
        case CMD_IQ_ARM_ONLY: {
            uint32_t st = 0u;
            uint32_t base = get_live_dump_base();
            uint32_t dst = rk_iq_dst();
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 250u, &st, NULL);
            uint32_t res[8] = { st, len, REG32(base + 0x5cu), REG32(base + 0x24u),
                                REG32(dst), REG32(dst + 4u),
                                REG32(dst + 8u), REG32(dst + 12u) };
            send_rsp(opened, CMD_IQ_ARM_ONLY, st, res, sizeof(res));
            break;
        }
        case CMD_W32_BATCH: {
            uint32_t pairs = req->a0;
            if (pairs > 64u) pairs = 64u;
            const uint32_t *kv = (const uint32_t *)(g_rx_buf + sizeof(struct odji_req));
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < pairs; i++) {
                uint32_t a = kv[i * 2u] & ~3u;
                if (is_write_forbidden(a)) continue;
                REG32(a) = kv[i * 2u + 1u];
                ok++;
            }
            send_rsp(opened, CMD_W32_BATCH, ok, NULL, 0u);
            break;
        }
        case CMD_TUNE_5G: {
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_5g_nf(nf)) { uint32_t e = ST_BAD_NF; send_rsp(opened, CMD_TUNE_5G, e, &e, 4u); break; }
            uint32_t ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &ms);
            uint32_t res[2] = { cur, ms };
            send_rsp(opened, CMD_TUNE_5G, (cur == nf) ? ST_OK : ST_NO_LOCK, res, sizeof(res));
            break;
        }
        case CMD_SET_BW: {
            uint32_t bw = req->a0 & 0xffffu;
            /* Only 10/20 MHz: OpenDJI saw bw=3 reset the die on G3 */
            if (bw != 4u && bw != 5u) { uint32_t e = ST_BAD_BW; send_rsp(opened, CMD_SET_BW, e, &e, 4u); break; }
            uint32_t rb = set_bw_code(bw);
            send_rsp(opened, CMD_SET_BW, ST_OK, &rb, 4u);
            break;
        }
        case CMD_SCAN_CH:
            do_scan_ch(opened, req);
            break;
        case CMD_IQ_STREAM_I8:
            run_iq_stream_i8(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        case CMD_IQ_STREAM_RAW:
            run_iq_stream_raw(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        case CMD_IQ_STREAM_BLK:
            run_iq_stream_blk(opened, req->a0, req->a1, req->a2, req->a3, 0);
            break;
        case RK_FM_CMD_PARK_STREAM:
            send_rsp(opened, req->cmd, ST_OK, NULL, 0u);
            break;
        case CMD_SET_AGC: {
            /* read only, and only L1C DTCM (the AP faults on L1C ITCM) */
            uint32_t a = req->a0, e = ST_OK;
            if (a && ((a & 3u) || a < 0x71200000u || a >= 0x71300000u || in_l1c_itcm(a, 4u) ||
                      req->a1 > 31u)) {
                e = ST_FORBIDDEN;
            } else {
                g_agc.addr = a; g_agc.shift = req->a1; g_agc.mask = req->a2 ? req->a2 : 0xffu;
            }
            send_rsp(opened, CMD_SET_AGC, e, &e, 4u);
            break;
        }
        case CMD_RESTORE_DIGITAL: {
            restore_digital_stock();
            uint32_t rb = REG32(g_cfg.slot[0]);
            send_rsp(opened, CMD_RESTORE_DIGITAL, ST_OK, &rb, 4u);
            break;
        }
        case CMD_PROF_STATS: {
            if (req->a0 == 2u) {
                g_prof_v2.version = 2u;
                g_prof_v2.flags = (g_prof_v2.flags & 31u) |
                                  ((uint32_t)g_search_held << 8) | ((uint32_t)g_dc_slow << 9);
                g_prof_v2.max_backlog_bytes = g_prof.max_backlog_bytes;
                g_prof_v2.cpt = g_prof.cpt;
                send_rsp(opened, CMD_PROF_STATS, ST_OK, &g_prof_v2, sizeof(g_prof_v2));
            } else {
                send_rsp(opened, CMD_PROF_STATS, ST_OK, &g_prof, sizeof(g_prof));
            }
            break;
        }
        case CMD_SEARCH_HOLD: {
            uint32_t st = ST_OK;
            if (!cfg_ok()) st = ST_NOT_CONFIGURED;
            else if (req->a0) st = search_hold();
            else search_release();
            send_rsp(opened, CMD_SEARCH_HOLD, st, &g_search_held, 1u);
            break;
        }
        case CMD_DC_CAL: {
            uint32_t st = cfg_ok() ? set_dc_cal(req->a0 != 0u) : ST_NOT_CONFIGURED;
            send_rsp(opened, CMD_DC_CAL, st, &g_dc_slow, 1u);
            break;
        }
        case CMD_RX_DIAG: {
            if (!cfg_ok()) { uint32_t e = ST_NOT_CONFIGURED; send_rsp(opened, CMD_RX_DIAG, e, &e, 4u); break; }
            uint32_t nms = req->a0 ? req->a0 : 1200u;
            const uint32_t max_records = RK_OUT_BYTES / (8u * sizeof(uint32_t));
            if (nms > max_records) nms = max_records;
            uint32_t base = get_live_dump_base();
            rk_dwt_start();
            uint8_t *scratch = rk_stream_scratch();
            uint32_t *rec = (uint32_t *)(void *)scratch;
            for (uint32_t k = 0; k < nms; k++) {
                uint32_t *r = rec + k * 8u;
                r[0] = XTASK_GET_TICK();
                r[1] = rk_dwt_cycles();
                r[2] = REG32(base + 0x5cu);
                r[3] = (read_cur_nf() & 0xffffu) | (rk_agc_code() << 16) | ((uint32_t)g_search_held << 24);
                r[4] = REG32(RXDFE_POWER(0)) & 0xffffffu;
                r[5] = REG32(RXDFE_POWER(1)) & 0xffffffu;
                r[6] = REG32(RXDFE_POWER(2)) & 0xffffffu;
                r[7] = REG32(RXDFE_POWER(3)) & 0xffffffu;
                VTASK_DELAY(1);
            }
            send_rsp(opened, CMD_RX_DIAG, ST_OK, scratch, nms * 32u);
            break;
        }
#ifdef RK_USB_TX_POOL
        case CMD_USB_TX_POOL: {
            uint32_t out[4] = {0};
            uint32_t st = rk_usb_pool_set(opened, req->a0, out);
            send_rsp(opened, CMD_USB_TX_POOL, st, out, sizeof(out));
            break;
        }
#endif
        default:
            send_rsp(opened, req->cmd, ST_UNKNOWN, NULL, 0u);
            break;
        }
    }
}

__attribute__((section(".text.entry")))
int rk_omc_hook(void)
{
    map_shareram_mpu_r12();

    extern uint32_t __bss_start, __bss_end;
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) *p = 0u;

    int ret = STOCK_OMC_INIT();
    AP_LOG(4, "[RECKED-AP] L1 hook entered via the init slot, omc_init ret=%d, ap_log ok\r\n", ret);

    struct kal_task_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.name       = "recked_sdr";
    attr.stack_size = 0x1000u;
    attr.priority   = RK_TASK_PRIO;
    attr.entry      = rk_sdr_task;

    int rc = KAL_TASK_CREATE(&g_task_handle, &attr);
    AP_LOG(4, "[RECKED-AP] L2 kal_task_create rc=%d\r\n", rc);
    return ret;
}
