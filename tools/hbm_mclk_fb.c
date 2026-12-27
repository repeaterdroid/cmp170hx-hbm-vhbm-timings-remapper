// SPDX-License-Identifier: GPL-2.0-only
/*
 * hbm_mclk_fb - CMP 170HX (GA100) HBM clock + refresh + dynamic P-state CL=37 <-> CL=46 switch
 * using NVIDIA's FB-stop sequence.
 *
 * Drop-in replacement for 170tune's hbm_mclk / hbm_mclk20 (same CLI, same `get` line prefix, exit codes 0-5):
 *   1. FB stop: assert FB_STOP (0x10a7e0 bit 2), wait for ACK (0x10a7c4) - all memory traffic held
 *   2. Software refresh all live FBPAs so all HBM banks are precharged & refreshed
 *   3. Shorten refresh now if new refresh is shorter (or step 6->16 before dropping out of high-CL)
 *   4. PLL: multicast COEFF write (0x98bc98) + PRI fence, wait until EVERY live FBPA PLL is locked
 *   5. Lengthen refresh now if new refresh is longer
 *   6. Synchronize 3-way HBM2e P-state timing tier + recalibrate PHY DDLL at the newly locked frequency:
 *        - NDIV <  60 (IDLE 20..22): CMP 170HX Strap-7 CL=37, in-stack HBM2e DLL OFF (MRS1=0x00100019), no DDLL_CAL
 *        - NDIV >= 60 (BUSY 64..91): 3-way A100 read-capture pipeline + CL=46/WL=11 (MRS2=0x00200062) + DDLL_CAL
 *   7. FB start: software refresh on every live FBPA (0x310), PRI fence, clear FB_STOP, wait for ACK release
 *
 * Environment optional override:
 *   HBM_LOOSE_BDFS="0c:00.0,1f:00.0,20:00.0"  (uses Loose Tier-1 + W2R/R2W=8/8 instead of Tight x1.0625 + 5/5)
 *
 * Build: gcc -O2 -Wall -Wextra -o hbm_mclk20 hbm_mclk_fb.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define BAR0_SIZE        0x1000000UL
#define MAX_GPUS         32
#define PCI_DEVICES      "/sys/bus/pci/devices"

#define FBPA_BASE        0x00900000u
#define FBPA_STRIDE      0x00004000u
#define FBPA_MAX         24u
#define FBPA_CFG1        0x0204u
#define REFRESH_PLM      0x0168u
#define REFRESH          0x02a0u
#define REFRESH_MASK     0x00007ff8u   /* field = bits 3..14 (fbpa_regs "REFRESH") */
#define CONFIG4_RRD_MASK 0x001f8000u   /* field = bits 15..20 (RRD) */
#define SOFTWARE_REF     0x0310u
#define PLL_PLM          0x3c7cu
#define PLL_CFG          0x3c90u
#define PLL_COEFF        0x3c98u
#define PLL_ENABLE       0x1u
#define PLL_LOCK         0x20u
#define PLL_BIT7         0x80u
#define PLL_BYPASS       0x400u
#define NDIV_SHIFT       8
#define NDIV_MASK        0xffu
#define PLDIV_MASK       0x3f0000u
#define PLL_CFG_MC2      0x0098bc90u
#define PLL_COEFF_MC2    0x0098bc98u
#define PRI_FENCE        0x001211fcu
#define FB_STOP_OUTPUT   0x0010a7c0u
#define FB_STOP_INPUT    0x0010a7c4u
#define FB_STOP_SET      0x0010a7e0u
#define FB_STOP_CLEAR    0x0010a7e4u
#define FB_STOP          (1u << 2)
#define GFW_BOOT         0x00118234u
#define GSP_RISCV_STAT   0x00111240u
#define PLM_HOST_WRITE   0x10u

/* Broadcast FBPA / FBIO / MRS / DDLL registers for 3-way CL=37 <-> CL=46 P-state switching */
#define FBPA_BCAST_PLM   0x009a0168u
#define FBPA_CFG0_B      0x009a0200u
#define FBPA_CFG_210     0x009a0210u
#define FBPA_RD_PIPE     0x009a0248u
#define FBPA_RD_TURN     0x009a0250u
#define FBPA_DQS_GATE    0x009a0254u
#define FBPA_PRECHG      0x009a0280u
#define FBPA_CONFIG0     0x009a0290u
#define FBPA_CONFIG1     0x009a0294u
#define FBPA_CONFIG2     0x009a0298u
#define FBPA_CONFIG3     0x009a029cu
#define FBPA_MRS1        0x009a0330u
#define FBPA_MRS2        0x009a0334u
#define FBPA_MRS3        0x009a0338u
#define FBPA_EXT_3E4     0x009a03e4u
#define FBIO_BCAST       0x009a0590u
#define DDLL_ST0         0x009a0674u
#define DDLL_ST1         0x009a0678u
#define DDLL_CAL         0x009a11dcu

#define CL42_NDIV_MIN    60u

/* Low-clock tier (NDIV < 60): CMP 170HX Strap-7 CL=37 (DLL OFF <= 648 MHz, DLL ON > 648 MHz) */
#define C170_CONFIG0     0x18569143u
#define C170_CONFIG1     0x3926c525u
#define C170_CONFIG2     0x88190911u
#define C170_CONFIG3     0x24002d6bu
#define C170_RRD_FIELD   (5u << 15)
#define C170_EXT_3E4     0x00000005u
#define C170_RD_PIPE     0x0a2c7444u
#define C170_RD_TURN     0x0bb800b1u
#define C170_DQS_GATE    0x02baff4eu
#define C170_MRS1_DLLOFF 0x00100019u  /* MR1[7]=0 (HBM2e in-stack DLL OFF <= 648 MHz), WR=25 */
#define C170_MRS1_DLLON  0x00100099u  /* MR1[7]=1 (HBM2e in-stack DLL ON > 648 MHz), WR=25 */
#define DLL_OFF_NDIV_MAX 24u
#define C170_MRS2        0x00200019u
#define C170_MRS3        0x003000ebu

/* High-clock tier (NDIV >= 60, BUSY 64..91):
 * - Default Tight-Scaled A100 (x1.0625) + FAW=24 + W2R/R2W=5/5 + CL=46/WL=11:
 *     RC=82 (RAS 53 + RP 29), RFC=802, RD_RCD=33, WR_RCD=23, WR=30, CDLR=11, W2R=5, R2W=5, FAW=24, RRD=7
 * - Optional Loose Tier-1 + W2R/R2W=8/8 + CL=46/WL=11 (for razor-edge top NDIVs via HBM_LOOSE_BDFS):
 *     RC=95 (RAS 61 + RP 34), RFC=940, RD_RCD=39, WR_RCD=26, WR=31, CDLR=13, W2R=8, R2W=8, FAW=30, RRD=8
 */
#define A100_CONFIG0_TIGHT 0x1d6b2252u
#define A100_CONFIG1_TIGHT 0x397845aeu
#define A100_CONFIG2_55    0x551e0b11u
#define A100_CONFIG3       0x240031adu
#define A100_RRD_TIGHT     (7u << 15)
#define A100_EXT_3E4_TIGHT 0x00000007u
#define A100_MRS1_TIGHT    0x0010009eu
#define A100_MRS3_TIGHT    0x003000f5u

#define A100_CONFIG0_LOOSE 0x227bac5fu
#define A100_CONFIG1_LOOSE 0x39a9c5aeu
#define A100_CONFIG2_88L   0x881f0d11u
#define A100_CONFIG3_LOOSE 0x24003dadu
#define A100_RRD_LOOSE     (8u << 15)
#define A100_EXT_3E4_LOOSE 0x00000008u
#define A100_MRS1_LOOSE    0x0010009fu
#define A100_MRS3_LOOSE    0x003000fdu

#define A100_RD_PIPE     0x0a347444u
#define A100_RD_TURN     0x0bb800d1u
#define A100_DQS_GATE    0x0322ff51u
#define A100_MRS2        0x00200062u

#define NDIV_MIN 20
#define NDIV_MAX 91
#define REF_MAX  4095u
#define REF_MIN  6

static volatile uint32_t *bar;
static uint32_t rd(uint32_t off) { return bar[off / 4]; }
static void wr(uint32_t off, uint32_t v) { bar[off / 4] = v; }
static int readable(uint32_t v) { return v != 0xffffffffu && (v & 0xfff00000u) != 0xbad00000u; }
static int plm_open(uint32_t plm) { return (plm & 0xfff00000u) != 0xbad00000u && !!(plm & PLM_HOST_WRITE); }
static uint32_t ndiv_of(uint32_t c) { return (c >> NDIV_SHIFT) & NDIV_MASK; }

static uint32_t fbpas;
static uint32_t first;
static int use_loose_row = 0;
static int fb_stopped;
static const char *why = "";
static uint32_t why_reg, why_val;

static int problem(int rc, const char *r, uint32_t reg, uint32_t val)
{
    why = r; why_reg = reg; why_val = val;
    return rc;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void udelay(unsigned us)
{
    uint64_t end = now_ns() + (uint64_t)us * 1000u;
    while (now_ns() < end)
        __asm__ volatile("pause");
}

static uint32_t fbpa(unsigned i) { return FBPA_BASE + i * FBPA_STRIDE; }

#define LOCK_PATH   "/run/hbm_mclk.lock"
#define LOCK_WAIT_S 60

static int take_lock(void)
{
    uint64_t end = now_ns() + LOCK_WAIT_S * 1000000000ull;
    int fd = open(LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);

    if (fd < 0) {
        fprintf(stderr, "FAIL: open %s: %s - nothing changed\n", LOCK_PATH, strerror(errno));
        return 5;
    }
    while (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno != EWOULDBLOCK && errno != EINTR) {
            fprintf(stderr, "FAIL: flock %s: %s - nothing changed\n", LOCK_PATH, strerror(errno));
            return 5;
        }
        if (now_ns() >= end) {
            fprintf(stderr, "FAIL: another HBM switch held %s for %d s - nothing changed\n", LOCK_PATH, LOCK_WAIT_S);
            return 5;
        }
        usleep(2000);
    }
    return 0;
}

static void pri_fence(void)
{
    wr(PRI_FENCE, 0);
    (void)rd(0x0);
}

static void sw_refresh_all(void)
{
    unsigned i;

    for (i = 0; i < FBPA_MAX; i++)
        if (fbpas & (1u << i))
            wr(fbpa(i) + SOFTWARE_REF, 1);
    pri_fence();
}

static void pll_write(uint32_t reg, uint32_t v)
{
    wr(reg, v);
    pri_fence();
    udelay(1);
}

static int discover(void)
{
    unsigned i;

    fbpas = 0;
    for (i = 0; i < FBPA_MAX; i++) {
        uint32_t g = rd(fbpa(i) + FBPA_CFG1), plm;

        if (!readable(g) || !g)
            continue;
        plm = rd(fbpa(i) + REFRESH_PLM);
        if (!plm_open(plm))
            return problem(2, "refresh PLM closed", fbpa(i) + REFRESH_PLM, plm);
        plm = rd(fbpa(i) + PLL_PLM);
        if (!plm_open(plm))
            return problem(2, "FBPA PLL PLM closed", fbpa(i) + PLL_PLM, plm);
        if (!fbpas)
            first = fbpa(i);
        fbpas |= 1u << i;
    }
    if (!fbpas)
        return problem(1, "no live FBPA", FBPA_BASE + FBPA_CFG1, 0);
    return 0;
}

static int fb_wait(int stopped)
{
    uint32_t v = 0;
    uint64_t end = now_ns() + 2000000ull;

    do {
        v = rd(FB_STOP_INPUT);
        if (!readable(v))
            return problem(4, "FB stop ACK unreadable", FB_STOP_INPUT, v);
        if (!!(v & FB_STOP) == stopped)
            return 0;
    } while (now_ns() < end);
    return problem(4, stopped ? "FB stop ACK timeout" : "FB resume ACK timeout", FB_STOP_INPUT, v);
}

static int fb_stop(void)
{
    uint32_t req = rd(FB_STOP_OUTPUT), ack = rd(FB_STOP_INPUT);

    if (!readable(req) || !readable(ack))
        return problem(5, "FB stop state unreadable", FB_STOP_OUTPUT, req);
    if (req & FB_STOP)
        return problem(5, "FB stop already asserted by another owner", FB_STOP_OUTPUT, req);
    if (ack & FB_STOP)
        return problem(5, "FB stop ACK already set", FB_STOP_INPUT, ack);
    fb_stopped = 1;
    wr(FB_STOP_SET, FB_STOP);
    req = rd(FB_STOP_OUTPUT);
    if (!readable(req) || !(req & FB_STOP))
        return problem(4, "FB stop request did not latch", FB_STOP_OUTPUT, req);
    return fb_wait(1);
}

static int fb_start(void)
{
    uint32_t req;
    int rc;

    sw_refresh_all();
    wr(FB_STOP_CLEAR, FB_STOP);
    req = rd(FB_STOP_OUTPUT);
    if (!readable(req) || (req & FB_STOP))
        return problem(4, "FB resume request did not clear", FB_STOP_OUTPUT, req);
    rc = fb_wait(0);
    if (!rc)
        fb_stopped = 0;
    return rc;
}

static int set_refresh(uint32_t target, int before)
{
    unsigned i;

    for (i = 0; i < FBPA_MAX; i++) {
        uint32_t a = fbpa(i) + REFRESH, v, old;

        if (!(fbpas & (1u << i)))
            continue;
        v = rd(a);
        if (!readable(v))
            return problem(4, "refresh read failed", a, v);
        old = v & REFRESH_MASK;
        if (target == old || (target < old) != before)
            continue;
        wr(a, (v & ~REFRESH_MASK) | target);
        v = rd(a);
        if (!readable(v) || (v & REFRESH_MASK) != target)
            return problem(4, "refresh readback mismatch", a, v);
    }
    return 0;
}

static void recal_ddll_locked(uint32_t fbio0, int restore_fbio)
{
    uint32_t ddll = rd(DDLL_CAL);

    wr(DDLL_CAL, ddll | 0x40u);
    pri_fence();
    udelay(160);
    (void)rd(DDLL_ST0);
    (void)rd(DDLL_ST1);
    wr(DDLL_CAL, ddll & ~0x40u);
    if (restore_fbio)
        wr(FBIO_BCAST, fbio0 & ~0x80000000u);
    pri_fence();
}

static void apply_cl_tier(int to_cl42, int run_ddll, int dll_off)
{
    uint32_t a_cfg0 = use_loose_row ? A100_CONFIG0_LOOSE : A100_CONFIG0_TIGHT;
    uint32_t a_cfg1 = use_loose_row ? A100_CONFIG1_LOOSE : A100_CONFIG1_TIGHT;
    uint32_t a_cfg2 = use_loose_row ? A100_CONFIG2_88L   : A100_CONFIG2_55;
    uint32_t a_cfg3 = use_loose_row ? A100_CONFIG3_LOOSE : A100_CONFIG3;
    uint32_t a_rrd  = use_loose_row ? A100_RRD_LOOSE     : A100_RRD_TIGHT;
    uint32_t a_3e4  = use_loose_row ? A100_EXT_3E4_LOOSE : A100_EXT_3E4_TIGHT;
    uint32_t a_mrs1 = use_loose_row ? A100_MRS1_LOOSE    : A100_MRS1_TIGHT;
    uint32_t a_mrs3 = use_loose_row ? A100_MRS3_LOOSE    : A100_MRS3_TIGHT;

    uint32_t t_cfg0 = to_cl42 ? a_cfg0        : C170_CONFIG0;
    uint32_t t_cfg1 = to_cl42 ? a_cfg1        : C170_CONFIG1;
    uint32_t t_cfg2 = to_cl42 ? a_cfg2        : C170_CONFIG2;
    uint32_t t_cfg3 = to_cl42 ? a_cfg3        : C170_CONFIG3;
    uint32_t t_rrd  = to_cl42 ? a_rrd         : C170_RRD_FIELD;
    uint32_t t_3e4  = to_cl42 ? a_3e4         : C170_EXT_3E4;
    uint32_t t_248  = to_cl42 ? A100_RD_PIPE  : C170_RD_PIPE;
    uint32_t t_250  = to_cl42 ? A100_RD_TURN  : C170_RD_TURN;
    uint32_t t_254  = to_cl42 ? A100_DQS_GATE : C170_DQS_GATE;
    uint32_t t_mrs1 = to_cl42 ? a_mrs1        : (dll_off ? C170_MRS1_DLLOFF : C170_MRS1_DLLON);
    uint32_t t_mrs2 = to_cl42 ? A100_MRS2     : C170_MRS2;
    uint32_t t_mrs3 = to_cl42 ? a_mrs3        : C170_MRS3;
    uint32_t fbio0  = rd(FBIO_BCAST);
    uint32_t cfg200 = rd(FBPA_CFG0_B);
    uint32_t cfg210 = rd(FBPA_CFG_210);
    unsigned i;

    sw_refresh_all();
    udelay(3);

    wr(FBIO_BCAST, fbio0 | 0x80000000u);
    wr(FBPA_PRECHG, 0u);
    wr(FBPA_CFG0_B, cfg200 & ~0x00000800u);
    wr(FBPA_CFG_210, cfg210 & ~0x80000000u);
    pri_fence();
    udelay(2);

    wr(FBPA_MRS1, t_mrs1);
    wr(FBPA_MRS2, t_mrs2);
    wr(FBPA_MRS3, t_mrs3);
    pri_fence();

    wr(FBPA_CFG0_B, cfg200 | 0x00000800u);
    wr(FBPA_CFG_210, cfg210 | 0x80000000u);
    pri_fence();
    udelay(5);

    wr(FBPA_MRS1, t_mrs1);
    wr(FBPA_MRS2, t_mrs2);
    wr(FBPA_MRS3, t_mrs3);
    pri_fence();
    udelay(25);

    wr(FBPA_CONFIG0,  t_cfg0);
    wr(FBPA_CONFIG1,  t_cfg1);
    wr(FBPA_CONFIG2,  t_cfg2);
    wr(FBPA_CONFIG3,  t_cfg3);
    for (i = 0; i < FBPA_MAX; i++) {
        if (fbpas & (1u << i)) {
            uint32_t a = fbpa(i) + REFRESH;
            uint32_t v = rd(a);
            if (readable(v))
                wr(a, (v & ~CONFIG4_RRD_MASK) | t_rrd);
        }
    }
    wr(FBPA_EXT_3E4,  t_3e4);
    wr(FBPA_RD_PIPE,  t_248);
    wr(FBPA_RD_TURN,  t_250);
    wr(FBPA_DQS_GATE, t_254);
    pri_fence();

    if (run_ddll) {
        recal_ddll_locked(fbio0, 1);
    } else {
        wr(FBIO_BCAST, fbio0 & ~0x80000000u);
        pri_fence();
    }
}

static int pll_wait(uint32_t coeff)
{
    unsigned i, poll;

    for (i = 0; i < FBPA_MAX; i++) {
        uint32_t reg = 0, v = 0;

        if (!(fbpas & (1u << i)))
            continue;
        for (poll = 0; poll < 200000; poll++) {
            reg = fbpa(i) + PLL_CFG;
            v = rd(reg);
            if (!readable(v) || (v & (PLL_LOCK | PLL_ENABLE | PLL_BYPASS | PLL_BIT7)) != (PLL_LOCK | PLL_ENABLE))
                continue;
            reg = fbpa(i) + PLL_COEFF;
            v = rd(reg);
            if (v == coeff)
                break;
        }
        if (poll == 200000)
            return problem(3, "PLL lock/coefficient timeout", reg, v);
    }
    return 0;
}

static int set_clock(uint32_t old, uint32_t coeff)
{
    unsigned i;

    if (coeff == old)
        return 0;
    pll_write(PLL_COEFF_MC2, coeff);
    for (i = 0; i < 500; i++)
        (void)rd(first + PLL_CFG);
    return pll_wait(coeff);
}

static void realtime(int on)
{
    static struct sched_param saved;
    static int policy = -1;
    struct sched_param p = { .sched_priority = 99 };

    if (on) {
        policy = sched_getscheduler(0);
        sched_getparam(0, &saved);
        mlockall(MCL_CURRENT | MCL_FUTURE);
        if (sched_setscheduler(0, SCHED_FIFO, &p))
            fprintf(stderr, "warning: SCHED_FIFO not available (%s); stop window may be longer\n", strerror(errno));
    } else if (policy >= 0) {
        sched_setscheduler(0, policy, &saved);
        munlockall();
    }
}

static int cmd_get(void)
{
    uint32_t coeff, cfg, plm, ref, cfg1;
    int rc;

    rc = discover();
    if (rc) {
        printf("NDIV ? (%s, reg 0x%08x = 0x%08x)\n", why, why_reg, why_val);
        return rc == 2 ? 2 : 3;
    }
    coeff = rd(first + PLL_COEFF);
    cfg = rd(first + PLL_CFG);
    plm = rd(first + PLL_PLM);
    ref = rd(first + REFRESH);
    cfg1 = rd(FBPA_CONFIG1);
    if (!readable(coeff)) {
        printf("NDIV ? (COEFF PRI error 0x%08x)  PLM 0x%08x\n", coeff, plm);
        return 3;
    }
    printf("NDIV %u  (%u MHz)  COEFF 0x%08x  lock %u  PLM 0x%08x%s  REFRESH %u  CL %u  FBPAs %d\n",
           ndiv_of(coeff), ndiv_of(coeff) * 27, coeff, (cfg >> 5) & 1u, plm,
           (plm & PLM_HOST_WRITE) ? " (host-write enabled)" : " (host-write BLOCKED - unlock not applied?)",
           (ref & REFRESH_MASK) >> 3, readable(cfg1) ? (cfg1 & 0x7fu) : 0u, __builtin_popcount(fbpas));
    return 0;
}

static int cmd_set(uint32_t ndiv, long refresh)
{
    uint32_t old, cfg, coeff, boot, gsp, old_ref = 0, target_ref = 0, cur_cfg1;
    int can_cl, cur_cl42, want_cl42;
    uint64_t t0, t1;
    int rc, rb;

    if (ndiv < NDIV_MIN || ndiv > NDIV_MAX) {
        fprintf(stderr, "NDIV %u out of range [%u..%u]\n", ndiv, NDIV_MIN, NDIV_MAX);
        return 1;
    }
    if (refresh != -1 && (refresh < REF_MIN || refresh > (long)REF_MAX)) {
        fprintf(stderr, "REFRESH %ld out of range [%d..%u]\n", refresh, REF_MIN, REF_MAX);
        return 1;
    }
    rc = take_lock();
    if (rc)
        return rc;
    rc = discover();
    if (rc) {
        fprintf(stderr, "FAIL: %s (reg 0x%08x = 0x%08x)\n", why, why_reg, why_val);
        return rc;
    }
    boot = rd(GFW_BOOT);
    gsp = rd(GSP_RISCV_STAT);
    if (!readable(boot) || !readable(gsp) || (boot & 0xff) != 0xff || ((gsp & 7) != 3 && (gsp & 7) != 5)) {
        fprintf(stderr, "FAIL: GPU not booted (GFW 0x%08x, GSP 0x%08x) - nothing changed\n", boot, gsp);
        return 5;
    }
    old = rd(first + PLL_COEFF);
    cfg = rd(first + PLL_CFG);
    if (!readable(old) || !(old & 0xff) || !(old & PLDIV_MASK)) {
        fprintf(stderr, "FAIL: invalid PLL coefficient 0x%08x - nothing changed\n", old);
        return 3;
    }
    if (!readable(cfg) || (cfg & (PLL_LOCK | PLL_ENABLE | PLL_BYPASS | PLL_BIT7)) != (PLL_LOCK | PLL_ENABLE)) {
        fprintf(stderr, "FAIL: PLL not ready (CFG 0x%08x) - nothing changed\n", cfg);
        return 3;
    }
    coeff = (old & ~(NDIV_MASK << NDIV_SHIFT)) | (ndiv << NDIV_SHIFT);
    old_ref = rd(first + REFRESH) & REFRESH_MASK;
    target_ref = refresh == -1 ? old_ref : ((uint32_t)refresh << 3);

    can_cl = plm_open(rd(FBPA_BCAST_PLM));
    cur_cfg1 = rd(FBPA_CONFIG1);
    {
        uint32_t exp_cfg0 = use_loose_row ? A100_CONFIG0_LOOSE : A100_CONFIG0_TIGHT;
        uint32_t exp_cfg2 = use_loose_row ? A100_CONFIG2_88L   : A100_CONFIG2_55;
        cur_cl42 = readable(cur_cfg1) && ((cur_cfg1 & 0x7fu) == 46u) &&
                   (rd(FBPA_CONFIG0) == exp_cfg0) && (rd(FBPA_CONFIG2) == exp_cfg2);
    }
    want_cl42 = (ndiv >= CL42_NDIV_MIN) ? 1 : 0;

    printf("PRE : NDIV %u REFRESH %u CL %u (COEFF 0x%08x) -> NDIV %u REFRESH %u CL %u (COEFF 0x%08x), %d FBPAs\n",
           ndiv_of(old), old_ref >> 3, readable(cur_cfg1) ? (cur_cfg1 & 0x7fu) : 0u, old,
           ndiv, target_ref >> 3, can_cl ? (want_cl42 ? 46u : 37u) : (cur_cfg1 & 0x7fu),
           coeff, __builtin_popcount(fbpas));
    if (coeff == old && target_ref == old_ref && (!can_cl || want_cl42 == cur_cl42)) {
        printf("POST: unchanged\n");
        return 0;
    }

    {
        sigset_t all;
        sigfillset(&all);
        sigprocmask(SIG_BLOCK, &all, NULL);
    }
    realtime(1);
    t0 = now_ns();
    rc = fb_stop();
    if (rc == 5) {
        realtime(0);
        fprintf(stderr, "FAIL: %s (reg 0x%08x = 0x%08x) - nothing changed\n", why, why_reg, why_val);
        return 5;
    }
    if (!rc) {
        sw_refresh_all();
        udelay(2);
    }
    if (!rc && !want_cl42) {
        /* Dropping below NDIV 60: shorten refresh if needed, switch CL->37 (DLL OFF only <= 648 MHz), then drop PLL */
        int dll_off = (ndiv <= DLL_OFF_NDIV_MAX);
        uint32_t want_mrs1 = dll_off ? C170_MRS1_DLLOFF : C170_MRS1_DLLON;

        rc = set_refresh(target_ref, 1);
        if (!rc && (cur_cl42 || (rd(FBPA_CONFIG1) & 0x7fu) >= 42u) && old_ref < (16u << 3) && target_ref >= (16u << 3))
            rc = set_refresh(16u << 3, 0);
        if (!rc && can_cl && (((rd(FBPA_CONFIG1) & 0x7fu) != 37u) || rd(FBPA_MRS1) != want_mrs1))
            apply_cl_tier(0, 0, dll_off);
        if (!rc)
            rc = set_clock(old, coeff);
        if (!rc)
            rc = set_refresh(target_ref, 0);
        if (!rc && can_cl && !dll_off && coeff != old) {
            udelay(10);
            recal_ddll_locked(rd(FBIO_BCAST), 0);
        }
    } else if (!rc && can_cl && !cur_cl42) {
        /*
         * Stepping UP from P8 IDLE (<60, CL=37, tRFC=357, DLL=OFF) -> P0 BUSY (>=60, CL=46, tRFC=802/940, DLL=ON):
         *   1. Load P0 row timings (tRFC=802/940) & enable HBM2e in-stack DLL *while still at 540-594 MHz* (run_ddll=0)
         *      so HBMPLL NEVER runs at >2.1 GHz with C170_CONFIG0's tRFC=357 (157 ns < JEDEC 260-350 ns min) or DLL=OFF!
         *   2. Lock HBMPLL at target P0 frequency and wait 10 us (>20x tDLLK) for in-stack DLL tracking.
         *   3. Apply target REFRESH (shorten or lengthen) now that tRFC=802/940 is active, then run FBIO DDLL_CAL at P0.
         */
        apply_cl_tier(1, 0, 0);
        rc = set_clock(old, coeff);
        if (!rc) {
            udelay(10);
            rc = set_refresh(target_ref, 1);
        }
        if (!rc)
            rc = set_refresh(target_ref, 0);
        if (!rc)
            recal_ddll_locked(rd(FBIO_BCAST), 0);
    } else if (!rc) {
        /* Staying inside P0 (>=60, tRFC=802/940 & CL=46 already loaded): shorten refresh -> PLL -> lengthen -> DDLL_CAL */
        rc = set_refresh(target_ref, 1);
        if (!rc)
            rc = set_clock(old, coeff);
        if (!rc)
            rc = set_refresh(target_ref, 0);
        if (!rc && can_cl && coeff != old)
            recal_ddll_locked(rd(FBIO_BCAST), 0);
    }
    if (rc && fb_stopped) {
        const char *w = why; uint32_t wr_ = why_reg, wv = why_val;
        uint32_t now = rd(first + PLL_COEFF);
        if (now != old) {
            pll_write(PLL_COEFF_MC2, old);
            for (unsigned i = 0; i < 500; i++)
                (void)rd(first + PLL_CFG);
        }
        if (pll_wait(old)) {
            t1 = now_ns();
            realtime(0);
            fprintf(stderr, "FATAL: %s (reg 0x%08x = 0x%08x); rollback could not relock the old PLL "
                    "(COEFF now 0x%08x) - memory traffic LEFT STOPPED to protect data, reboot this node "
                    "(stop window so far %.1f us)\n", w, wr_, wv, rd(first + PLL_COEFF), (t1 - t0) / 1e3);
            return 4;
        }
        if (can_cl && (((rd(FBPA_CONFIG1) & 0x7fu) == 46u) != cur_cl42))
            apply_cl_tier(cur_cl42, cur_cl42, ndiv_of(old) <= DLL_OFF_NDIV_MAX);
        set_refresh(old_ref, 1);
        set_refresh(old_ref, 0);
        why = w; why_reg = wr_; why_val = wv;
    }
    if (fb_stopped) {
        const char *w = why; uint32_t wr_ = why_reg, wv = why_val;
        rb = fb_start();
        if (rb) {
            t1 = now_ns();
            realtime(0);
            fprintf(stderr, "FATAL: FB resume failed: %s (reg 0x%08x = 0x%08x) after %.1f us\n",
                    why, why_reg, why_val, (t1 - t0) / 1e3);
            return 4;
        }
        why = w; why_reg = wr_; why_val = wv;
    }
    t1 = now_ns();
    realtime(0);
    if (rc) {
        fprintf(stderr, "FAIL: %s (reg 0x%08x = 0x%08x); restored NDIV %u REFRESH %u, traffic resumed "
                "(stop window %.1f us)\n", why, why_reg, why_val, ndiv_of(rd(first + PLL_COEFF)),
                (rd(first + REFRESH) & REFRESH_MASK) >> 3, (t1 - t0) / 1e3);
        return rc == 4 ? 4 : 3;
    }
    {
        uint32_t c1 = rd(first + PLL_COEFF), r1 = (rd(first + REFRESH) & REFRESH_MASK) >> 3;
        uint32_t cl_after = rd(FBPA_CONFIG1) & 0x7fu;

        printf("POST: NDIV %u REFRESH %u CL %u (COEFF 0x%08x) lock 1, FB stopped %.1f us\n",
               ndiv_of(c1), r1, cl_after, c1, (t1 - t0) / 1e3);
        if (ndiv_of(c1) != ndiv || (r1 << 3) != target_ref) {
            fprintf(stderr, "FAIL: readback NDIV %u REFRESH %u != requested %u/%u\n", ndiv_of(c1), r1, ndiv,
                    target_ref >> 3);
            return 3;
        }
    }
    return 0;
}

struct gpu { char bdf[64]; };
static struct gpu gpus[MAX_GPUS];
static int ngpus;

static unsigned sysfs_hex(const char *bdf, const char *file)
{
    char path[320], buf[32];
    unsigned v = 0;
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s/%s", PCI_DEVICES, bdf, file);
    f = fopen(path, "r");
    if (!f)
        return 0;
    if (fgets(buf, sizeof(buf), f))
        v = (unsigned)strtoul(buf, NULL, 0);
    fclose(f);
    return v;
}

static void scan_gpus(void)
{
    struct dirent *e;
    DIR *d = opendir(PCI_DEVICES);

    if (!d)
        return;
    while ((e = readdir(d)) && ngpus < MAX_GPUS) {
        unsigned dev;

        if (e->d_name[0] == '.' || sysfs_hex(e->d_name, "vendor") != 0x10de)
            continue;
        dev = sysfs_hex(e->d_name, "device");
        if (dev != 0x20c2 && dev != 0x2082 && dev != 0x20b5)
            continue;
        if (strlen(e->d_name) >= sizeof(gpus[0].bdf))
            continue;
        strcpy(gpus[ngpus++].bdf, e->d_name);
    }
    closedir(d);
    for (int i = 0; i < ngpus; i++)
        for (int j = i + 1; j < ngpus; j++)
            if (strcmp(gpus[j].bdf, gpus[i].bdf) < 0) {
                struct gpu t = gpus[i]; gpus[i] = gpus[j]; gpus[j] = t;
            }
}

static int bdf_in_loose_list(const char *bdf, const char *list)
{
    const char *p = list;
    while (p && *p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char tok[64];
        if (len > 0 && len < sizeof(tok)) {
            memcpy(tok, p, len);
            tok[len] = '\0';
            if (strcasestr(bdf, tok))
                return 1;
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *bdf = getenv("GPU_BDF");
    const char *loose_env = getenv("HBM_LOOSE_BDFS");
    char path[320];
    int idx = 0, a = 1, fd, rc;

    while (a < argc && argv[a][0] == '-' && argv[a][1] && !argv[a][2]) {
        if (argv[a][1] == 'g' && a + 1 < argc) { idx = atoi(argv[++a]); a++; }
        else if (argv[a][1] == 'b' && a + 1 < argc) { bdf = argv[++a]; a++; }
        else break;
    }
    if (a >= argc) {
        fprintf(stderr, "usage: %s [-g N | -b BDF] get | set <NDIV> [<REFRESH>]\n", argv[0]);
        return 1;
    }
    scan_gpus();
    if (!bdf) {
        if (!ngpus) { fprintf(stderr, "no GA100 CMP 170HX / A100-flashed 170HX found (10de:20c2 / 10de:2082 / 10de:20b5)\n"); return 1; }
        if (idx < 0 || idx >= ngpus) { fprintf(stderr, "GPU index %d out of range, %d found\n", idx, ngpus); return 1; }
        bdf = gpus[idx].bdf;
    }
    use_loose_row = bdf_in_loose_list(bdf, loose_env ? loose_env : "");

    snprintf(path, sizeof(path), "%s/%s/resource0", PCI_DEVICES, bdf);
    fd = open(path, O_RDWR | O_SYNC);
    if (fd < 0) { fprintf(stderr, "open %s: %s (run as root?)\n", path, strerror(errno)); return 1; }
    bar = mmap(NULL, BAR0_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar == MAP_FAILED) { fprintf(stderr, "mmap %s: %s\n", path, strerror(errno)); close(fd); return 1; }

    if (!strcmp(argv[a], "get") && argc == a + 1)
        rc = cmd_get();
    else if (!strcmp(argv[a], "set") && (argc == a + 2 || argc == a + 3))
        rc = cmd_set((uint32_t)strtoul(argv[a + 1], NULL, 0), argc == a + 3 ? strtol(argv[a + 2], NULL, 0) : -1);
    else {
        fprintf(stderr, "usage: %s [-g N | -b BDF] get | set <NDIV> [<REFRESH>]\n", argv[0]);
        rc = 1;
    }
    munmap((void *)bar, BAR0_SIZE);
    close(fd);
    return rc;
}
