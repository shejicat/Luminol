/* MP4 Lite & 5K/6K OG Low-Bitrate plugin: mp4l.s5p (strict FAT32 8.3)
 *
 * V0.6.0 features:
 *   1) Unified Low-Bitrate master switch ("启用低码率 (Lite)"):
 *      Automatically applies the right target bitrate based on active resolution:
 *        - 4K / C4K 4:2:0 (50 / 35 / 25 / 20 / 15 Mbps), filtered by 4K scope
 *          ("全部 4K" / "仅 4K 8bit" / "仅 4K HEVC")
 *        - 5.4K / 5.9K / 6K OG HEVC (100 / 80 / 60 / 50 / 35 / 25 Mbps)
 *      Synchronously scales all 3 coupled rate-control tables:
 *        - 0x065AF25C  RCP descriptor (w[6], w[7], w[18])
 *        - 0x065A6742  rc12 hardware rate-control window (max_kbps, avg_kbps)
 *        - 0x065A3D40  rc74c H.264 rate-control budget struct (7 fields)
 *      Leaves 1080p and 4K 10-bit 4:2:2 MOV (profile_id >= 0x2000) 100% stock.
 *   2) Optional 5.4K 3:2 Open Gate (5376x3584 29.97p 10-bit HEVC, NTSC QID 0x00F0)
 *      slot unlock: replaces redundant 8-bit NTSC MOV slot 0x0092/0x8092
 *      (untouched by v_patch.c!) with 0x00F0/0x80F0 after verifying 0x00CE
 *      anchors and NTSC system frequency (0x08CC59EC == 0), and cleanly
 *      restores 0x0092/0x8092 on toggle-off or power-off.
 *      (Note: 0x00EF is PAL 25.00p w[3]=2; 0x00F0 is NTSC 29.97p w[3]=3.)
 *   3) LiveView top-right amber HUD badge (y=76, right-aligned, clear of top bar
 *      and bottom controls): reads the camera's live active Rec Quality QID
 *      (exact mirror of firmware 0x066B492A(0) + 0x08AA45E0 descriptor table)
 *      so it always shows the exact current resolution (4K/C4K/5.4K/5.9K/6K)
 *      and target bitrate, and auto-hides on 1080p / 4:2:2 / excluded modes.
 *
 * Power-off: first hook installed is 0x0644F9BE; restores 5.4K slot back to
 * stock 0x0092/0x8092 (if applied), removes every hook, and chains back.
 * Zero SD I/O in power-off path.
 */
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_MP4L              0x4C34504Du /* "MP4L" */
#define VA_POWER_OFF_DRAM_SLEEP  0x0644F9BEu
#define VA_RCP_SELECT            0x065AF25Cu
#define VA_RC12_SELECT           0x065A6742u
#define VA_RC74C_SELECT          0x065A3D40u

/* Live Rec Quality QID RAM addresses (exact mirror of firmware 0x066B492A(0)) */
#define VA_SYS_FREQ_FLAG         0x08CC59ECu /* uint8: 0=NTSC 59.94Hz, 1=PAL 50Hz */
#define VA_QID_CINE24_FLAG       0x08CC59E6u /* uint8: 1=Cinema 24.00Hz mode */
#define VA_QID_CINE24_VAL        0x08CC5A06u /* uint16: active QID in 24.00Hz */
#define VA_VIDEO_FMT_SEL         0x08CC4B76u /* uint8: 0=AVCHD, 5=MP4, 6=MOV, 7, 8 */
#define VA_QID_DEFAULT           0x08CC5534u /* uint16 */
#define VA_QID_FMT0              0x08CC5536u /* uint16 */
#define VA_QID_MP4               0x08CC5538u /* uint16 (fmt == 5) */
#define VA_QID_MOV               0x08CC553Au /* uint16 (fmt == 6) */
#define VA_QID_FMT7              0x08CC561Au /* uint16 (fmt == 7) */
#define VA_QID_FMT8              0x08CC57E8u /* uint16 (fmt == 8) */
#define VA_QID_DESC_TBL          0x08AA45E0u /* 40B/entry, terminated by 0x8100 */
#define QID_DESC_STRIDE          40u
#define QID_DESC_MAX_ENTRIES     260u

/* 5.4K 3:2 Open Gate NTSC 29.97p (0x00F0) in-place slot swap (0x0092 -> 0x00F0) */
#define VA_54K_ANCHOR_G1         0x06F15E8Cu /* Expected 0x00CE */
#define VA_54K_ANCHOR_G2         0x07089604u /* Expected 0x00CE */
#define VA_54K_ANCHOR_G3         0x08A68C4Cu /* Expected 0x00CE */
#define VA_54K_ANCHOR_G4         0x08A6844Cu /* Expected 0x00CE */

#define VA_54K_G1_LO             0x06F15E54u /* 0x0092 <-> 0x00F0 */
#define VA_54K_G1_HI             0x06F15E56u /* 0x8092 <-> 0x80F0 */
#define VA_54K_G2_LO             0x07089524u /* 0x0092 <-> 0x00F0 */
#define VA_54K_G2_HI             0x0708952Cu /* 0x8092 <-> 0x80F0 */
#define VA_54K_G3_LO             0x08A68B6Cu /* 0x0092 <-> 0x00F0 */
#define VA_54K_G3_HI             0x08A68B74u /* 0x8092 <-> 0x80F0 */
#define VA_54K_G4_LO             0x08A6836Cu /* 0x0092 <-> 0x00F0 */
#define VA_54K_G4_VIS            0x08A6836Eu /* 0x0104 visibility */
#define VA_54K_G4_HI             0x08A68374u /* 0x8092 <-> 0x80F0 */

#define QID_STOCK_C4K60_8B       0x0092u
#define QID_STOCK_C4K60_8B_HI    0x8092u
#define QID_54K_OG_30P           0x00F0u
#define QID_54K_OG_30P_HI        0x80F0u

#define RCP_DESC_BYTES           116u
#define RCP_SLOT_STRIDE          128u /* 32B-aligned per slot */
#define RCP_W_BITRATE            0x18u
#define RCP_W_BITRATE2           0x1Cu
#define RCP_W_WIDTH              0x20u
#define RCP_W_HEIGHT             0x24u
#define RCP_W_PERIOD             0x28u
#define RCP_W_AVE_BITRATE        0x48u

#define RC12_DESC_BYTES          12u
#define RC12_SLOT_STRIDE         32u  /* 32B-aligned per slot */

#define RC74C_DESC_BYTES         0x74Cu
#define RC74C_SLOT_STRIDE        0x760u /* 32B-aligned per slot */

#define SLOT_COUNT               4u
#define PROBE_MAX                20u
#define LOG_BUF_BYTES            2048u

#define TARGET_COUNT             5u
#define SCOPE_COUNT              3u
#define TARGET_6K_COUNT          6u

#define LITE_MAX_PROFILE_ID      0x2000u
#define LITE_4K_HEIGHT           2160u
#define LITE_4K_MIN_SRC_BPS      70000000u
#define LITE_6K_MIN_WIDTH        4992u
#define LITE_6K_MIN_HEIGHT       3312u /* matches 5.9K/5.4K/6K/5K-OG, skips 5120x2880 noise */
#define LITE_6K_MIN_SRC_BPS      150000000u

typedef const uint8_t *(*rc_select_fn_t)(uint32_t profile_id);
typedef void (*pwr_off_fn_t)(void);

static const S5CoreApi *s_api = 0;
static S5HookId         s_id_pwr   = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rcp   = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rc12  = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rc74c = S5_HOOK_INVALID_ID;
static pwr_off_fn_t     s_next_pwr   = 0;
static rc_select_fn_t   s_next_rcp   = 0;
static rc_select_fn_t   s_next_rc12  = 0;
static rc_select_fn_t   s_next_rc74c = 0;

/* ---- user settings (persisted by the Luminol UI framework) ---- */
static int32_t s_enabled    = 0; /* unified Low-Bitrate master switch (4K + 5K/6K) */
static int32_t s_target     = 0; /* 4K target bitrate index */
static int32_t s_scope      = 0; /* 0=all 4K, 1=H.264 8bit, 2=HEVC */
static int32_t s_6k_target  = 3; /* 5K/6K target bitrate index (default 50 Mbps) */
static int32_t s_54k_unlock = 0; /* unlock 5.4K 3:2 OG (0x00F0 in 0x0092 slot) */
static int32_t s_probe      = 1; /* record probe observations */

static uint8_t s_54k_applied_core = 0u;
static uint8_t s_54k_applied_g3   = 0u;
static uint8_t s_54k_applied_g4   = 0u;

static const uint32_t s_target_bps[TARGET_COUNT] = {
    50000000u, 35000000u, 25000000u, 20000000u, 15000000u,
};
static const char *const s_target_labels[TARGET_COUNT] = {
    "50 Mbps", "35 Mbps", "25 Mbps", "20 Mbps", "15 Mbps",
};
static const char *const s_scope_labels[SCOPE_COUNT] = {
    "全部 4K", "仅 4K 8bit", "仅 4K HEVC",
};
static const uint32_t s_6k_target_bps[TARGET_6K_COUNT] = {
    100000000u, 80000000u, 60000000u, 50000000u, 35000000u, 25000000u,
};
static const char *const s_6k_target_labels[TARGET_6K_COUNT] = {
    "100 Mbps", "80 Mbps", "60 Mbps", "50 Mbps", "35 Mbps", "25 Mbps",
};

static const uint32_t s_rc74c_scale_offs[7] = {
    0x014u, 0x018u, 0x1ACu, 0x204u, 0x300u, 0x304u, 0x308u,
};

/* ---- private 32B-aligned rotating descriptor slots ---- */
static uint8_t  s_rcp_slots[SLOT_COUNT][RCP_SLOT_STRIDE]     __attribute__((aligned(32)));
static uint8_t  s_rc12_slots[SLOT_COUNT][RC12_SLOT_STRIDE]   __attribute__((aligned(32)));
static uint8_t  s_rc74c_slots[SLOT_COUNT][RC74C_SLOT_STRIDE] __attribute__((aligned(32)));

static uint32_t s_rcp_slot_idx   = 0u;
static uint32_t s_rc12_slot_idx  = 0u;
static uint32_t s_rc74c_slot_idx = 0u;

typedef struct {
    uint32_t profile_id;
    uint32_t desc_va;
    uint32_t bps;
    uint32_t ave_bps;
    uint32_t width;
    uint32_t height;
    uint32_t period;
    uint32_t hits;
} Mp4lProbeRec;

static Mp4lProbeRec s_probe_rec[PROBE_MAX];
static uint32_t     s_probe_n = 0u;
static uint32_t     s_overlay_hits = 0u;
static uint32_t     s_rc12_hits    = 0u;
static uint32_t     s_rc74c_hits   = 0u;

/* Last descriptor actually overridden - shown in the LiveView HUD. */
static uint32_t     s_last_src_bps = 0u;
static uint32_t     s_last_dst_bps = 0u;
static uint32_t     s_last_is_6k   = 0u;

static S5UiHandle   s_id_hud = S5_UI_INVALID_HANDLE;

static char     s_log[LOG_BUF_BYTES];
static char     s_hud_txt[48];

/* ============================ tiny freestanding helpers ==================== */

static void mp4l_copy_words(void *dst, const void *src, uint32_t n_bytes)
{
    uint32_t       *dw = (uint32_t *)dst;
    const uint32_t *sw = (const uint32_t *)src;
    uint32_t        words = n_bytes >> 2;
    uint32_t        i;
    for (i = 0u; i < words; ++i)
        dw[i] = sw[i];
}

static uint32_t mp4l_rd32(const uint8_t *p)
{
    const uint32_t *w = (const uint32_t *)(const void *)p;
    return *w;
}

static void mp4l_wr32(uint8_t *p, uint32_t v)
{
    uint32_t *w = (uint32_t *)(void *)p;
    *w = v;
}

static uint8_t mp4l_rd8_va(uint32_t va)
{
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static uint16_t mp4l_rd16_va(uint32_t va)
{
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static uint32_t mp4l_rd32_va(uint32_t va)
{
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static void mp4l_wr16_va(uint32_t va, uint16_t val)
{
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)va;
    *p = val;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 2u);
}

/* Pure volatile RAM mirror of firmware 0x066B492A(0) (live Rec Quality QID). */
static uint16_t mp4l_read_live_qid(void)
{
    uint16_t qid;
    uint8_t  fmt;

    if (mp4l_rd8_va(VA_QID_CINE24_FLAG) == 1u)
        return (uint16_t)(mp4l_rd16_va(VA_QID_CINE24_VAL) & 0x7FFFu);

    qid = mp4l_rd16_va(VA_QID_DEFAULT);
    fmt = mp4l_rd8_va(VA_VIDEO_FMT_SEL);
    if (fmt == 0u)
        qid = mp4l_rd16_va(VA_QID_FMT0);
    else if (fmt == 5u)
        qid = mp4l_rd16_va(VA_QID_MP4);
    else if (fmt == 6u)
        qid = mp4l_rd16_va(VA_QID_MOV);
    else if (fmt == 7u)
        qid = mp4l_rd16_va(VA_QID_FMT7);
    else if (fmt == 8u)
        qid = mp4l_rd16_va(VA_QID_FMT8);

    return (uint16_t)(qid & 0x7FFFu);
}

/* Scan 0x08AA45E0 descriptor table (40B/entry) matching firmware 0x066B2848.
 * Entry 0 is QID 0; entry 1 (0x08AA4608) is non-zero (0x0002) on real camera.
 * Returns VA of matching 40B entry, or 0 if unpopulated / not found. */
static uint32_t mp4l_lookup_qid_desc(uint16_t qid)
{
    uint32_t i;
    uint32_t va = VA_QID_DESC_TBL;

    if (qid == 0u || mp4l_rd32_va(VA_QID_DESC_TBL + QID_DESC_STRIDE) == 0u)
        return 0u;
    for (i = 0u; i < QID_DESC_MAX_ENTRIES; ++i) {
        uint32_t w0 = mp4l_rd32_va(va);
        if (w0 == 0x8100u)
            return 0u;
        if (w0 == (uint32_t)qid)
            return va;
        va += QID_DESC_STRIDE;
    }
    return 0u;
}

/* Exact overflow-free 32-bit proportional scaling (Zero-FPU, zero libgcc 64-bit div).
 * Since num <= den and den in [70..400], val = q*den + r guarantees:
 *   q * num <= val <= UINT32_MAX, and r * num < 400 * 100 = 40,000.
 * Non-zero inputs are clamped to >= 1 so no encoder budget ever collapses to 0. */
static uint32_t mp4l_scale_u32(uint32_t val, uint32_t dst_bps, uint32_t src_bps)
{
    uint32_t num;
    uint32_t den;
    uint32_t q;
    uint32_t r;
    uint32_t out;

    if (val == 0u || src_bps == 0u)
        return 0u;
    num = dst_bps / 1000000u;
    den = src_bps / 1000000u;
    if (den == 0u || num >= den)
        return val;
    q = val / den;
    r = val - q * den;
    out = q * num + (r * num) / den;
    return (out != 0u) ? out : 1u;
}

/* Pure stateless predicate shared by all 3 hooks (RCP / rc12 / rc74c).
 * Unified master switch s_enabled automatically dispatches by resolution:
 * Returns 1 for 4K/C4K match, 2 for 5.4K/5.9K/6K OG match, 0 for stock. */
static int mp4l_match_target(uint32_t profile_id, const uint8_t *raw_rcp,
                             uint32_t *out_src_bps, uint32_t *out_dst_bps)
{
    uint32_t w;
    uint32_t h;
    uint32_t w6;
    uint32_t w18;
    uint32_t dst;

    if (!s_enabled || !raw_rcp || profile_id >= LITE_MAX_PROFILE_ID)
        return 0;

    w   = mp4l_rd32(raw_rcp + RCP_W_WIDTH);
    h   = mp4l_rd32(raw_rcp + RCP_W_HEIGHT);
    w6  = mp4l_rd32(raw_rcp + RCP_W_BITRATE);
    w18 = mp4l_rd32(raw_rcp + RCP_W_AVE_BITRATE);
    if (w18 == 0u)
        return 0;

    /* 1) 4K / C4K 4:2:0 branch */
    if (h == LITE_4K_HEIGHT && w6 >= LITE_4K_MIN_SRC_BPS) {
        uint32_t scope = (uint32_t)s_scope % SCOPE_COUNT;
        if (scope == 1u && profile_id >= 0x1000u)
            return 0; /* 仅 4K 8bit (H.264) */
        if (scope == 2u && profile_id < 0x1000u)
            return 0; /* 仅 4K HEVC (10-bit) */
        dst = s_target_bps[(uint32_t)s_target % TARGET_COUNT];
        if (dst < w6) {
            *out_src_bps = w6;
            *out_dst_bps = dst;
            return 1;
        }
        return 0;
    }

    /* 2) 5.4K / 5.9K / 6K OG HEVC low-bitrate branch */
    if (profile_id >= 0x1000u &&
        w >= LITE_6K_MIN_WIDTH && h >= LITE_6K_MIN_HEIGHT && w6 >= LITE_6K_MIN_SRC_BPS) {
        dst = s_6k_target_bps[(uint32_t)s_6k_target % TARGET_6K_COUNT];
        if (dst < w6) {
            *out_src_bps = w6;
            *out_dst_bps = dst;
            return 2;
        }
    }
    return 0;
}

static void mp4l_sync_hud(void)
{
    if (s_api && s_api->ui_set_hud_visible && s_id_hud != S5_UI_INVALID_HANDLE)
        (void)s_api->ui_set_hud_visible(s_id_hud, s_enabled ? 1 : 0);
}

/* ============================ 5.4K 3:2 OG slot patch ======================= */

static void mp4l_apply_54k_slot(int enable)
{
    if (enable) {
        uint16_t cur_g1;
        /* Only patch NTSC MOV tables when system frequency is NTSC (0). */
        if (mp4l_rd8_va(VA_SYS_FREQ_FLAG) != 0u)
            return;
        if (mp4l_rd16_va(VA_54K_ANCHOR_G1) != 0x00CEu ||
            mp4l_rd16_va(VA_54K_ANCHOR_G2) != 0x00CEu)
            return;
        cur_g1 = mp4l_rd16_va(VA_54K_G1_LO);
        if (cur_g1 != QID_STOCK_C4K60_8B && cur_g1 != QID_54K_OG_30P)
            return;

        mp4l_wr16_va(VA_54K_G1_LO, QID_54K_OG_30P);
        mp4l_wr16_va(VA_54K_G1_HI, QID_54K_OG_30P_HI);
        mp4l_wr16_va(VA_54K_G2_LO, QID_54K_OG_30P);
        mp4l_wr16_va(VA_54K_G2_HI, QID_54K_OG_30P_HI);
        s_54k_applied_core = 1u;

        if (mp4l_rd16_va(VA_54K_ANCHOR_G3) == 0x00CEu) {
            mp4l_wr16_va(VA_54K_G3_LO, QID_54K_OG_30P);
            mp4l_wr16_va(VA_54K_G3_HI, QID_54K_OG_30P_HI);
            s_54k_applied_g3 = 1u;
        }
        if (mp4l_rd16_va(VA_54K_ANCHOR_G4) == 0x00CEu) {
            mp4l_wr16_va(VA_54K_G4_LO,  QID_54K_OG_30P);
            mp4l_wr16_va(VA_54K_G4_VIS, 0x0104u);
            mp4l_wr16_va(VA_54K_G4_HI,  QID_54K_OG_30P_HI);
            s_54k_applied_g4 = 1u;
        }
    } else {
        if ((s_54k_applied_g4 || s_54k_applied_core) &&
            mp4l_rd16_va(VA_54K_ANCHOR_G4) == 0x00CEu &&
            mp4l_rd16_va(VA_54K_G4_LO) == QID_54K_OG_30P) {
            mp4l_wr16_va(VA_54K_G4_LO, QID_STOCK_C4K60_8B);
            mp4l_wr16_va(VA_54K_G4_HI, QID_STOCK_C4K60_8B_HI);
        }
        s_54k_applied_g4 = 0u;
        if (s_54k_applied_g3) {
            if (mp4l_rd16_va(VA_54K_ANCHOR_G3) == 0x00CEu) {
                mp4l_wr16_va(VA_54K_G3_LO, QID_STOCK_C4K60_8B);
                mp4l_wr16_va(VA_54K_G3_HI, QID_STOCK_C4K60_8B_HI);
            }
            s_54k_applied_g3 = 0u;
        }
        if (s_54k_applied_core) {
            mp4l_wr16_va(VA_54K_G2_LO, QID_STOCK_C4K60_8B);
            mp4l_wr16_va(VA_54K_G2_HI, QID_STOCK_C4K60_8B_HI);
            mp4l_wr16_va(VA_54K_G1_LO, QID_STOCK_C4K60_8B);
            mp4l_wr16_va(VA_54K_G1_HI, QID_STOCK_C4K60_8B_HI);
            s_54k_applied_core = 0u;
        }
    }
}

static uint32_t mp4l_put_str(char *buf, uint32_t cap, uint32_t pos, const char *s)
{
    uint32_t i = 0u;
    while (s && s[i] && pos + 1u < cap) {
        buf[pos++] = s[i++];
    }
    if (pos < cap)
        buf[pos] = '\0';
    return pos;
}

static uint32_t mp4l_put_hex32(char *buf, uint32_t cap, uint32_t pos, uint32_t v)
{
    static const char k_hex[] = "0123456789abcdef";
    int32_t shift;
    pos = mp4l_put_str(buf, cap, pos, "0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        if (pos + 1u >= cap)
            return pos;
        buf[pos++] = k_hex[(v >> (uint32_t)shift) & 0xFu];
    }
    if (pos < cap)
        buf[pos] = '\0';
    return pos;
}

static uint32_t mp4l_put_u32(char *buf, uint32_t cap, uint32_t pos, uint32_t v)
{
    char     tmp[11];
    uint32_t n = 0u;
    uint32_t i;
    if (v == 0u) {
        if (pos + 1u < cap) {
            buf[pos++] = '0';
            buf[pos] = '\0';
        }
        return pos;
    }
    while (v && n < 10u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    for (i = n; i > 0u; --i) {
        if (pos + 1u >= cap)
            return pos;
        buf[pos++] = tmp[i - 1u];
    }
    if (pos < cap)
        buf[pos] = '\0';
    return pos;
}

static uint32_t mp4l_put_mbps(char *buf, uint32_t cap, uint32_t pos, uint32_t bps)
{
    pos = mp4l_put_u32(buf, cap, pos, bps / 1000000u);
    return mp4l_put_str(buf, cap, pos, " Mbps");
}

/* ============================ probe bookkeeping ============================ */

static void mp4l_probe_note(uint32_t id, const uint8_t *d, uint32_t bps,
                            uint32_t ave_bps, uint32_t w, uint32_t h, uint32_t period)
{
    uint32_t va = (uint32_t)(uintptr_t)d;
    uint32_t i;

    for (i = 0u; i < s_probe_n; ++i) {
        if (s_probe_rec[i].profile_id == id && s_probe_rec[i].desc_va == va) {
            s_probe_rec[i].hits++;
            s_probe_rec[i].bps     = bps;
            s_probe_rec[i].ave_bps = ave_bps;
            s_probe_rec[i].width   = w;
            s_probe_rec[i].height  = h;
            s_probe_rec[i].period  = period;
            return;
        }
    }
    if (s_probe_n >= PROBE_MAX)
        return;
    s_probe_rec[s_probe_n].profile_id = id;
    s_probe_rec[s_probe_n].desc_va    = va;
    s_probe_rec[s_probe_n].bps        = bps;
    s_probe_rec[s_probe_n].ave_bps    = ave_bps;
    s_probe_rec[s_probe_n].width      = w;
    s_probe_rec[s_probe_n].height     = h;
    s_probe_rec[s_probe_n].period     = period;
    s_probe_rec[s_probe_n].hits       = 1u;
    s_probe_n++;
}

/* ============================ the 3 synchronized hooks ===================== */

static const uint8_t *mp4l_rcp_select(uint32_t profile_id)
{
    const uint8_t *d;
    uint32_t       src_bps = 0u;
    uint32_t       dst_bps = 0u;
    int            kind;
    uint32_t       w7;
    uint32_t       w18;
    uint32_t       new_w18;
    uint32_t       idx;
    uint8_t       *slot;

    if (!s_next_rcp)
        return 0;
    d = s_next_rcp(profile_id);
    if (!d)
        return d;

    if (s_probe) {
        mp4l_probe_note(profile_id, d,
                        mp4l_rd32(d + RCP_W_BITRATE),
                        mp4l_rd32(d + RCP_W_AVE_BITRATE),
                        mp4l_rd32(d + RCP_W_WIDTH),
                        mp4l_rd32(d + RCP_W_HEIGHT),
                        mp4l_rd32(d + RCP_W_PERIOD));
    }

    kind = mp4l_match_target(profile_id, d, &src_bps, &dst_bps);
    if (kind == 0)
        return d;

    idx = s_rcp_slot_idx;
    s_rcp_slot_idx = (idx + 1u) & (SLOT_COUNT - 1u);
    slot = s_rcp_slots[idx];
    mp4l_copy_words(slot, d, RCP_DESC_BYTES);

    w7  = mp4l_rd32(d + RCP_W_BITRATE2);
    w18 = mp4l_rd32(d + RCP_W_AVE_BITRATE);
    new_w18 = mp4l_scale_u32(w18, dst_bps, src_bps);
    if (new_w18 >= dst_bps)
        new_w18 = (dst_bps > 1000000u) ? (dst_bps - 1000000u) : dst_bps;

    mp4l_wr32(slot + RCP_W_BITRATE, dst_bps);
    mp4l_wr32(slot + RCP_W_AVE_BITRATE, new_w18);
    if (w7 != 0u)
        mp4l_wr32(slot + RCP_W_BITRATE2, mp4l_scale_u32(w7, dst_bps, src_bps));

    s_overlay_hits++;
    s_last_src_bps = src_bps;
    s_last_dst_bps = dst_bps;
    s_last_is_6k   = (kind == 2) ? 1u : 0u;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RCP_DESC_BYTES);
    return slot;
}

static const uint8_t *mp4l_rc12_select(uint32_t profile_id)
{
    const uint8_t *d;
    const uint8_t *raw_rcp;
    uint32_t       src_bps = 0u;
    uint32_t       dst_bps = 0u;
    uint32_t       max_k;
    uint32_t       avg_k;
    uint32_t       new_max;
    uint32_t       new_avg;
    uint32_t       idx;
    uint8_t       *slot;

    if (!s_next_rc12)
        return 0;
    d = s_next_rc12(profile_id);
    if (!d || !s_enabled || !s_next_rcp)
        return d;

    raw_rcp = s_next_rcp(profile_id);
    if (mp4l_match_target(profile_id, raw_rcp, &src_bps, &dst_bps) == 0)
        return d;

    max_k = mp4l_rd32(d + 0u);
    avg_k = mp4l_rd32(d + 4u);
    if (max_k == 0u && avg_k == 0u)
        return d;

    idx = s_rc12_slot_idx;
    s_rc12_slot_idx = (idx + 1u) & (SLOT_COUNT - 1u);
    slot = s_rc12_slots[idx];
    mp4l_copy_words(slot, d, RC12_DESC_BYTES);

    new_max = mp4l_scale_u32(max_k, dst_bps, src_bps);
    new_avg = mp4l_scale_u32(avg_k, dst_bps, src_bps);
    if (new_max != 0u && new_avg > new_max)
        new_avg = new_max;

    mp4l_wr32(slot + 0u, new_max);
    mp4l_wr32(slot + 4u, new_avg);

    s_rc12_hits++;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RC12_DESC_BYTES);
    return slot;
}

static const uint8_t *mp4l_rc74c_select(uint32_t profile_id)
{
    const uint8_t *d;
    const uint8_t *raw_rcp;
    uint32_t       src_bps = 0u;
    uint32_t       dst_bps = 0u;
    uint32_t       idx;
    uint32_t       i;
    uint8_t       *slot;

    if (!s_next_rc74c)
        return 0;
    d = s_next_rc74c(profile_id);
    /* Firmware 0x06547C3A only scales rc74c for H.264 profiles (< 0x1000). */
    if (!d || !s_enabled || profile_id >= 0x1000u || !s_next_rcp)
        return d;

    raw_rcp = s_next_rcp(profile_id);
    if (mp4l_match_target(profile_id, raw_rcp, &src_bps, &dst_bps) == 0)
        return d;

    idx = s_rc74c_slot_idx;
    s_rc74c_slot_idx = (idx + 1u) & (SLOT_COUNT - 1u);
    slot = s_rc74c_slots[idx];
    mp4l_copy_words(slot, d, RC74C_DESC_BYTES);

    for (i = 0u; i < 7u; ++i) {
        uint32_t off = s_rc74c_scale_offs[i];
        uint32_t val = mp4l_rd32(slot + off);
        if (val != 0u)
            mp4l_wr32(slot + off, mp4l_scale_u32(val, dst_bps, src_bps));
    }

    s_rc74c_hits++;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RC74C_DESC_BYTES);
    return slot;
}

/* ============================ power-off teardown =========================== */

static void mp4l_remove_hooks(void)
{
    if (!s_api)
        return;
    if (s_id_rc74c != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_rc74c);
        s_id_rc74c = S5_HOOK_INVALID_ID;
    }
    if (s_id_rc12 != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_rc12);
        s_id_rc12 = S5_HOOK_INVALID_ID;
    }
    if (s_id_rcp != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_rcp);
        s_id_rcp = S5_HOOK_INVALID_ID;
    }
    if (s_id_pwr != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_pwr);
        s_id_pwr = S5_HOOK_INVALID_ID;
    }
    s_next_rc74c = 0;
    s_next_rc12  = 0;
    s_next_rcp   = 0;
    s_next_pwr   = 0;
}

static void mp4l_hook_power_off(void)
{
    pwr_off_fn_t next = s_next_pwr;
    mp4l_apply_54k_slot(0);
    mp4l_remove_hooks();
    if (next)
        next();
}

/* =============================== LiveView HUD ============================== */

static void mp4l_hud_render(void *ctx, int32_t surf_w, int32_t surf_h)
{
    uint32_t pos = 0u;
    uint32_t cap = (uint32_t)sizeof(s_hud_txt);
    uint16_t live_qid;
    uint32_t desc_va;
    int32_t  sw;
    int32_t  tw;
    int32_t  bw;
    int32_t  x;
    int32_t  y = 76; /* top-right below status bar icons, not touching top edge */
    (void)ctx;
    (void)surf_h;

    if (!s_api || !s_api->gfx_measure_text || !s_api->gfx_fill_rrect || !s_api->gfx_draw_text)
        return;
    if (!s_enabled)
        return;
    if (s_api->ui_is_open && s_api->ui_is_open())
        return;

    live_qid = mp4l_read_live_qid();
    desc_va  = mp4l_lookup_qid_desc(live_qid);

    if (desc_va != 0u) {
        uint32_t res_cls = mp4l_rd32_va(desc_va + 8u);
        uint32_t src_m   = mp4l_rd32_va(desc_va + 20u);
        uint32_t is_422  = mp4l_rd32_va(desc_va + 32u);
        uint32_t is_10b  = mp4l_rd32_va(desc_va + 36u);
        uint32_t dst_m   = 0u;
        const char *tag  = 0;

        if (is_422 == 0u && (res_cls == 5u || res_cls == 6u) && src_m >= 70u) {
            uint32_t scope = (uint32_t)s_scope % SCOPE_COUNT;
            if ((scope == 0u) ||
                (scope == 1u && is_10b == 0u) ||
                (scope == 2u && is_10b != 0u)) {
                dst_m = s_target_bps[(uint32_t)s_target % TARGET_COUNT] / 1000000u;
                if (dst_m < src_m)
                    tag = (res_cls == 6u) ? "C4K LITE " : "4K LITE ";
            }
        } else if (is_422 == 0u && is_10b != 0u &&
                   (res_cls == 10u || res_cls == 11u) && src_m >= 150u) {
            dst_m = s_6k_target_bps[(uint32_t)s_6k_target % TARGET_6K_COUNT] / 1000000u;
            if (dst_m < src_m) {
                if (res_cls == 11u)
                    tag = "5.4K LITE ";
                else if (live_qid >= 0x00F1u && live_qid <= 0x00F4u)
                    tag = "5.9K LITE ";
                else
                    tag = "6K LITE ";
            }
        }

        /* Non-matching mode (e.g. 1080p, 4K 4:2:2, 4K-A, or scope-excluded):
         * hide badge cleanly so it never falsely claims 4K on 1080p. */
        if (!tag)
            return;

        pos = mp4l_put_str(s_hud_txt, cap, pos, tag);
        pos = mp4l_put_u32(s_hud_txt, cap, pos, src_m);
        pos = mp4l_put_str(s_hud_txt, cap, pos, ">");
        pos = mp4l_put_u32(s_hud_txt, cap, pos, dst_m);
        (void)mp4l_put_str(s_hud_txt, cap, pos, "M");
    } else {
        /* Fallback when camera QID RAM/table is unpopulated (e.g. Unicorn test). */
        pos = mp4l_put_str(s_hud_txt, cap, pos, "LITE 4K:");
        pos = mp4l_put_u32(s_hud_txt, cap, pos,
                           s_target_bps[(uint32_t)s_target % TARGET_COUNT] / 1000000u);
        pos = mp4l_put_str(s_hud_txt, cap, pos, "M 6K:");
        pos = mp4l_put_u32(s_hud_txt, cap, pos,
                           s_6k_target_bps[(uint32_t)s_6k_target % TARGET_6K_COUNT] / 1000000u);
        (void)mp4l_put_str(s_hud_txt, cap, pos, "M");
    }

    sw = (surf_w > 0) ? surf_w : 960;
    tw = s_api->gfx_measure_text(1u, s_hud_txt);
    bw = tw + 18;
    if (bw < 60)
        bw = 60;
    x = sw - bw - 14;
    if (x < 8)
        x = 8;
    s_api->gfx_fill_rrect(x, y, bw, 26, 6, 0xF0AD14E8u);
    s_api->gfx_fill_rrect(x + 2, y + 2, bw - 4, 22, 4, 0x101218E6u);
    s_api->gfx_draw_text(x + (bw - tw) / 2, y + 3, 1u, S5_UI_COL_WHITE, s_hud_txt);
}

/* ============================ UI callbacks ================================= */

static int32_t mp4l_get_i32(void *ctx)
{
    return *(const int32_t *)ctx;
}

static void mp4l_set_lite_toggle(void *ctx, int32_t v)
{
    *(int32_t *)ctx = (v != 0) ? 1 : 0;
    s_last_src_bps = 0u;
    s_last_dst_bps = 0u;
    mp4l_sync_hud();
}

static void mp4l_set_54k_unlock(void *ctx, int32_t v)
{
    int32_t nv = (v != 0) ? 1 : 0;
    *(int32_t *)ctx = nv;
    mp4l_apply_54k_slot(nv);
}

static void mp4l_set_toggle(void *ctx, int32_t v)
{
    *(int32_t *)ctx = (v != 0) ? 1 : 0;
}

static void mp4l_set_target(void *ctx, int32_t v)
{
    if (v < 0)
        v = 0;
    if (v >= (int32_t)TARGET_COUNT)
        v = (int32_t)TARGET_COUNT - 1;
    *(int32_t *)ctx = v;
    s_last_src_bps = 0u;
    s_last_dst_bps = 0u;
}

static void mp4l_set_scope(void *ctx, int32_t v)
{
    if (v < 0)
        v = 0;
    if (v >= (int32_t)SCOPE_COUNT)
        v = (int32_t)SCOPE_COUNT - 1;
    *(int32_t *)ctx = v;
    s_last_src_bps = 0u;
    s_last_dst_bps = 0u;
}

static void mp4l_set_6k_target(void *ctx, int32_t v)
{
    if (v < 0)
        v = 0;
    if (v >= (int32_t)TARGET_6K_COUNT)
        v = (int32_t)TARGET_6K_COUNT - 1;
    *(int32_t *)ctx = v;
    s_last_src_bps = 0u;
    s_last_dst_bps = 0u;
}

/* Keep UI format_val callbacks strictly leaf functions (no nested/tail calls)
 * for Unicorn verification and zero stack depth. */

static void mp4l_fmt_probe_count(void *ctx, char *buf, uint32_t cap)
{
    uint32_t pos = 0u;
    uint32_t v;
    char     tmp[11];
    uint32_t n;
    uint32_t i;
    uint32_t pass;
    (void)ctx;
    if (!buf || cap == 0u)
        return;

    for (pass = 0u; pass < 2u; ++pass) {
        v = (pass == 0u) ? s_probe_n : s_overlay_hits;
        n = 0u;
        if (v == 0u) {
            if (pos + 1u < cap)
                buf[pos++] = '0';
        } else {
            while (v && n < 10u) {
                tmp[n++] = (char)('0' + (v % 10u));
                v /= 10u;
            }
            for (i = n; i > 0u; --i) {
                if (pos + 1u >= cap)
                    break;
                buf[pos++] = tmp[i - 1u];
            }
        }
        if (pass == 0u) {
            if (pos + 3u < cap) {
                buf[pos++] = ' ';
                buf[pos++] = '/';
                buf[pos++] = ' ';
            }
        }
    }
    if (pos < cap)
        buf[pos] = '\0';
}

static void mp4l_fmt_target(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t    i = 0u;
    uint32_t    idx;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    idx = (uint32_t)s_target % TARGET_COUNT;
    s = s_target_labels[idx];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void mp4l_fmt_scope(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t    i = 0u;
    uint32_t    idx;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    idx = (uint32_t)s_scope % SCOPE_COUNT;
    s = s_scope_labels[idx];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void mp4l_fmt_6k_target(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t    i = 0u;
    uint32_t    idx;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    idx = (uint32_t)s_6k_target % TARGET_6K_COUNT;
    s = s_6k_target_labels[idx];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void mp4l_fmt_version(void *ctx, char *buf, uint32_t cap)
{
    static const char k_ver[] = "V0.6.0";
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    while (k_ver[i] && i + 1u < cap) {
        buf[i] = k_ver[i];
        ++i;
    }
    buf[i] = '\0';
}

/* ============================ log dump ===================================== */

static uint32_t mp4l_build_log(void)
{
    uint32_t pos = 0u;
    uint32_t i;
    uint32_t cap = LOG_BUF_BYTES;

    pos = mp4l_put_str(s_log, cap, pos, "MP4L V0.6.0 en=");
    pos = mp4l_put_u32(s_log, cap, pos, (uint32_t)s_enabled);
    pos = mp4l_put_str(s_log, cap, pos, " 4k=");
    pos = mp4l_put_mbps(s_log, cap, pos, s_target_bps[(uint32_t)s_target % TARGET_COUNT]);
    pos = mp4l_put_str(s_log, cap, pos, "(sc=");
    pos = mp4l_put_u32(s_log, cap, pos, (uint32_t)s_scope % SCOPE_COUNT);
    pos = mp4l_put_str(s_log, cap, pos, ") 6k=");
    pos = mp4l_put_mbps(s_log, cap, pos, s_6k_target_bps[(uint32_t)s_6k_target % TARGET_6K_COUNT]);
    pos = mp4l_put_str(s_log, cap, pos, " og54k=");
    pos = mp4l_put_u32(s_log, cap, pos, (uint32_t)s_54k_unlock);
    pos = mp4l_put_str(s_log, cap, pos, " qid=");
    pos = mp4l_put_hex32(s_log, cap, pos, (uint32_t)mp4l_read_live_qid());
    pos = mp4l_put_str(s_log, cap, pos, " hits=");
    pos = mp4l_put_u32(s_log, cap, pos, s_overlay_hits);
    pos = mp4l_put_str(s_log, cap, pos, "/");
    pos = mp4l_put_u32(s_log, cap, pos, s_rc12_hits);
    pos = mp4l_put_str(s_log, cap, pos, "/");
    pos = mp4l_put_u32(s_log, cap, pos, s_rc74c_hits);
    pos = mp4l_put_str(s_log, cap, pos, "\n");
    pos = mp4l_put_str(s_log, cap, pos,
                       "# id       desc       w6_bps     w18_bps    w    h    per hits\n");

    for (i = 0u; i < s_probe_n; ++i) {
        const Mp4lProbeRec *r = &s_probe_rec[i];
        pos = mp4l_put_hex32(s_log, cap, pos, r->profile_id);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_hex32(s_log, cap, pos, r->desc_va);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->bps);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->ave_bps);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->width);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->height);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->period);
        pos = mp4l_put_str(s_log, cap, pos, " ");
        pos = mp4l_put_u32(s_log, cap, pos, r->hits);
        pos = mp4l_put_str(s_log, cap, pos, "\n");
    }
    return pos;
}

static void mp4l_action_dump(void *ctx)
{
    uint32_t len;
    int      rc;
    (void)ctx;
    if (!s_api)
        return;
    len = mp4l_build_log();
    if (len == 0u)
        return;
    rc = s_api->file_write_all("A:\\MP4L.LOG", s_log, len);
    if (rc != 0)
        rc = s_api->file_write_all("B:\\MP4L.LOG", s_log, len);
    if (s_api->ui_toast)
        s_api->ui_toast((rc == 0) ? "MP4L.LOG 已写入" : "写日志失败", 1500u);
}

static void mp4l_action_clear(void *ctx)
{
    uint32_t i;
    (void)ctx;
    for (i = 0u; i < PROBE_MAX; ++i) {
        s_probe_rec[i].profile_id = 0u;
        s_probe_rec[i].desc_va    = 0u;
        s_probe_rec[i].bps        = 0u;
        s_probe_rec[i].ave_bps    = 0u;
        s_probe_rec[i].width      = 0u;
        s_probe_rec[i].height     = 0u;
        s_probe_rec[i].period     = 0u;
        s_probe_rec[i].hits       = 0u;
    }
    s_probe_n      = 0u;
    s_overlay_hits = 0u;
    s_rc12_hits    = 0u;
    s_rc74c_hits   = 0u;
    s_last_src_bps = 0u;
    s_last_dst_bps = 0u;
    s_last_is_6k   = 0u;
    if (s_api && s_api->ui_toast)
        s_api->ui_toast("探针已清空", 1200u);
}

/* ============================ plugin entry ================================= */

static void mp4l_init_item(S5UiItemSpec *it, uint16_t id)
{
    it->plugin_fourcc = FOURCC_MP4L;
    it->item_id       = id;
    it->kind          = (uint8_t)S5_UI_INFO;
    it->flags         = S5_UI_FLAG_NONE;
    it->label         = "";
    it->enum_labels   = 0;
    it->enum_count    = 0u;
    it->reserved[0]   = 0u;
    it->reserved[1]   = 0u;
    it->reserved[2]   = 0u;
    it->int_min       = 0;
    it->int_max       = 0;
    it->int_step      = 0;
    it->int_fast_step = 0;
    it->int_unit      = 0;
    it->target_page   = S5_UI_INVALID_HANDLE;
    it->refresh_ms    = 0u;
    it->reserved2     = 0u;
    it->ctx           = 0;
    it->get_val       = 0;
    it->set_val       = 0;
    it->on_action     = 0;
    it->format_val    = 0;
    it->is_visible    = 0;
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api)
{
    S5UiHandle   l1;
    S5UiHandle   l2_rate;
    S5UiHandle   l2_diag;
    static S5UiItemSpec rate_items[5];
    static S5UiItemSpec diag_items[5];
    uint32_t     i;

    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;

    if (api->struct_size < sizeof(S5CoreApi))
        return -1;

    /* 1) Power-off cleanup MUST be the first hook of this plugin. */
    if (api->hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)mp4l_hook_power_off,
                         &s_id_pwr, (void **)&s_next_pwr) != S5_HOOK_OK)
        return -2;

    /* 2) Synchronized 3-table rate-control hooks (RCP + rc12 + rc74c). */
    if (api->hook_inline(VA_RCP_SELECT, (void *)mp4l_rcp_select,
                         &s_id_rcp, (void **)&s_next_rcp) != S5_HOOK_OK) {
        mp4l_remove_hooks();
        return -3;
    }
    if (api->hook_inline(VA_RC12_SELECT, (void *)mp4l_rc12_select,
                         &s_id_rc12, (void **)&s_next_rc12) != S5_HOOK_OK) {
        mp4l_remove_hooks();
        return -4;
    }
    if (api->hook_inline(VA_RC74C_SELECT, (void *)mp4l_rc74c_select,
                         &s_id_rc74c, (void **)&s_next_rc74c) != S5_HOOK_OK) {
        mp4l_remove_hooks();
        return -5;
    }

    /* 3) Declarative UI: L1 "MP4 Lite" -> L2 "码率与OG" & L2 "探针与日志" */
    l1 = api->ui_add_l1_tab("MP4 Lite", FOURCC_MP4L);
    if (l1 < 0) {
        mp4l_remove_hooks();
        return -10;
    }
    l2_rate = api->ui_add_l2_tab(l1, "码率与OG");
    if (l2_rate < 0) {
        mp4l_remove_hooks();
        return -11;
    }
    l2_diag = api->ui_add_l2_tab(l1, "探针与日志");
    if (l2_diag < 0) {
        mp4l_remove_hooks();
        return -11;
    }

    /* Page 1: 码率与OG (5 rows, unified switch auto-dispatches 4K vs 5K/6K) */
    mp4l_init_item(&rate_items[0], 1u);
    rate_items[0].kind    = (uint8_t)S5_UI_TOGGLE;
    rate_items[0].flags   = (uint8_t)(S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON);
    rate_items[0].label   = "启用低码率 (Lite)";
    rate_items[0].ctx     = &s_enabled;
    rate_items[0].get_val = mp4l_get_i32;
    rate_items[0].set_val = mp4l_set_lite_toggle;

    mp4l_init_item(&rate_items[1], 2u);
    rate_items[1].kind        = (uint8_t)S5_UI_ENUM;
    rate_items[1].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
    rate_items[1].label       = "4K 目标码率";
    rate_items[1].enum_labels = s_target_labels;
    rate_items[1].enum_count  = (uint8_t)TARGET_COUNT;
    rate_items[1].ctx         = &s_target;
    rate_items[1].get_val     = mp4l_get_i32;
    rate_items[1].set_val     = mp4l_set_target;
    rate_items[1].format_val  = mp4l_fmt_target;

    mp4l_init_item(&rate_items[2], 8u);
    rate_items[2].kind        = (uint8_t)S5_UI_ENUM;
    rate_items[2].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
    rate_items[2].label       = "4K 生效范围";
    rate_items[2].enum_labels = s_scope_labels;
    rate_items[2].enum_count  = (uint8_t)SCOPE_COUNT;
    rate_items[2].ctx         = &s_scope;
    rate_items[2].get_val     = mp4l_get_i32;
    rate_items[2].set_val     = mp4l_set_scope;
    rate_items[2].format_val  = mp4l_fmt_scope;

    mp4l_init_item(&rate_items[3], 10u);
    rate_items[3].kind        = (uint8_t)S5_UI_ENUM;
    rate_items[3].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
    rate_items[3].label       = "5K/6K 目标码率";
    rate_items[3].enum_labels = s_6k_target_labels;
    rate_items[3].enum_count  = (uint8_t)TARGET_6K_COUNT;
    rate_items[3].ctx         = &s_6k_target;
    rate_items[3].get_val     = mp4l_get_i32;
    rate_items[3].set_val     = mp4l_set_6k_target;
    rate_items[3].format_val  = mp4l_fmt_6k_target;

    mp4l_init_item(&rate_items[4], 11u);
    rate_items[4].kind    = (uint8_t)S5_UI_TOGGLE;
    rate_items[4].flags   = (uint8_t)(S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON);
    rate_items[4].label   = "解锁 5.4K 3:2 OG";
    rate_items[4].ctx     = &s_54k_unlock;
    rate_items[4].get_val = mp4l_get_i32;
    rate_items[4].set_val = mp4l_set_54k_unlock;

    for (i = 0u; i < 5u; ++i) {
        if (api->ui_register_item(l2_rate, &rate_items[i]) < 0) {
            mp4l_remove_hooks();
            return -12;
        }
    }

    /* Page 2: 探针与日志 (5 rows, no scrolling) */
    mp4l_init_item(&diag_items[0], 3u);
    diag_items[0].kind    = (uint8_t)S5_UI_TOGGLE;
    diag_items[0].flags   = (uint8_t)S5_UI_FLAG_PERSIST;
    diag_items[0].label   = "记录探针数据";
    diag_items[0].ctx     = &s_probe;
    diag_items[0].get_val = mp4l_get_i32;
    diag_items[0].set_val = mp4l_set_toggle;

    mp4l_init_item(&diag_items[1], 4u);
    diag_items[1].kind      = (uint8_t)S5_UI_ACTION;
    diag_items[1].label     = "写入 MP4L.LOG";
    diag_items[1].on_action = mp4l_action_dump;

    mp4l_init_item(&diag_items[2], 5u);
    diag_items[2].kind      = (uint8_t)S5_UI_ACTION;
    diag_items[2].label     = "清空探针";
    diag_items[2].on_action = mp4l_action_clear;

    mp4l_init_item(&diag_items[3], 6u);
    diag_items[3].kind       = (uint8_t)S5_UI_INFO;
    diag_items[3].label      = "探针 / 覆盖次数";
    diag_items[3].format_val = mp4l_fmt_probe_count;

    mp4l_init_item(&diag_items[4], 7u);
    diag_items[4].kind       = (uint8_t)S5_UI_INFO;
    diag_items[4].label      = "插件版本";
    diag_items[4].format_val = mp4l_fmt_version;

    for (i = 0u; i < 5u; ++i) {
        if (api->ui_register_item(l2_diag, &diag_items[i]) < 0) {
            mp4l_remove_hooks();
            return -12;
        }
    }

    /* 4) LiveView badge (visible whenever 4K or 6K Lite is ON; non-fatal if full). */
    {
        static const S5UiHudSpec hud_spec = {
            FOURCC_MP4L, "MP4 Lite 状态", 250u, 0u, 0,
            mp4l_hud_render, 0,
        };
        s_id_hud = api->ui_register_hud(&hud_spec);
        mp4l_sync_hud();
    }

    s_rcp_slot_idx   = 0u;
    s_rc12_slot_idx  = 0u;
    s_rc74c_slot_idx = 0u;

    api->trace_push('M');
    api->log_str("[mp4l] V0.6.0 ready\n");
    return 0;
}
