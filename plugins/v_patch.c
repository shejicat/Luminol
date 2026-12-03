/* Unified Video Enhancer Plugin (15-Slot Sorted Unlocker + MP4/6K Lite): v_patch.s5p
 *
 * V2.1.0 upgrades:
 *   1) Full 15-Slot Configurable NTSC MOV Pool (out of 17 total MOV menu rows):
 *      - Only 2 system-critical entries remain protected: 0x00CE (runtime anchor at [14])
 *        and 0x00BE (FHD 60p 4:2:2 fallback, kept at [13] right above 0x00CE).
 *      - All 6 stock 10-bit modes (C4K 30/24 150M, 4K 60p 200M, 4K 30/24 150M, FHD 30p 100M)
 *        are now toggleable in L2 "原厂档", so users can uncheck unused stock modes to free
 *        up to 15 total slots for any combination of the 25 supported modes!
 *      - One-click "恢复默认槽位" restores the exact LumiMod/Luminol default 14/15 set
 *        (6 stock 10-bit + 8 Luminol unlocked modes) and persists it cleanly.
 *   2) Automatic Strict Descending Sort (High->Low Resolution, High->Low Bitrate,
 *      High->Low Frame Rate) in BOTH the camera's native MOV Rec Quality list AND the
 *      Luminol UI pages:
 *        6K OG -> 5.9K -> 5.4K OG -> C4K -> 4K -> 4K-A -> FHD (0x00BE / 0x00CE / bottom).
 *   3) Short, crisp L2 tab labels (zero truncation on left rail):
 *        "低码率" / "高分OG" / "ALL-I" / "升格档" / "4K-A" / "原厂档" / "状态页"
 *      Every mode-selection page displays live "已用解锁槽位 (X / 15)" at row 0.
 *   4) Low-Bitrate Lite (on-demand 3-hook mount, 0 encoder hooks when OFF):
 *      - Fixed 4K-A (3328x2496 4:2:0) missing from 4K Lite match & HUD!
 *      - Covers all 4:2:0 4K / C4K / 4K-A (MP4 & MOV) + 5.4K / 5.9K / 6K OG HEVC.
 *      - Leaves 10-bit 4:2:2 H.264 MOV (pid >= 0x2000, separate encoder path without rc12)
 *        and 1080p 100% untouched stock.
 *
 * Power-off: first hook installed is 0x0644F9BE; restores all 16 writable MOV rows,
 * all 0x067E6DD8 entries, and 0x068261B6 back to 100% factory stock, removes every hook,
 * and chains back. Zero SD I/O in power-off path.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"

#define FOURCC_VPAT              0x54415056u /* "VPAT" */
#define VA_POWER_OFF_DRAM_SLEEP  0x0644F9BEu
#define VA_RCP_SELECT            0x065AF25Cu
#define VA_RC12_SELECT           0x065A6742u
#define VA_RC74C_SELECT          0x065A3D40u

/* Live Rec Quality QID & Screen State RAM addresses (verified in 03_program.bin V2.90) */
#define VA_LV_DISP_MODE          0x08AA0CA7u /* uint8: 2=Playback, !=2=LiveView/Rec */
#define VA_UI_STATE              0x08A9288Cu /* uint16: 0x1xxx=LV, UIQMenu=0x5016/501D/..., 0x3xxx=PB, MainMenu=0x5001/500C/500D/501A/5020+ */
#define VA_OSD_LV_DISP_STYLE     0x08CC54C1u /* uint8: 0x01/0x03/0x0F/0x10=OSD ON; 0x00/0x0E=clean LV; 0x0D/0x11+=panel/off */
#define VA_OSD_STATE_BASE        0x0B392E90u /* +0..+2 PB1 menu/overlay flags */
#define VA_OSD_SCREEN_ID         0x0B392E98u /* uint16: PB1 screen id (0x1001=LV, 0x3001=PB) */
#define VA_OSD_MOVIE_REC         0x0B3939D8u /* uint8: 1=actively recording video */
#define VA_OSD_VIDEO_MODE_U8     0x0B397588u /* uint8: bit2 (0x04)=Video dial (Creative Video/S&Q/Video C1-C3); 0=Photo dial */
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

/* Direct-RAM Video Unlocker constants (MC801 V2.90) */
#define VA_ANCHOR_G3_ACTIVE_TPL  0x08A68C4Cu /* Expected 0x00CE */
#define VA_ANCHOR_G4_LIVE_MENU   0x08A6844Cu /* Expected 0x00CE */
#define VA_REC_LIMIT_PATCH       0x068261B6u /* 0x4628 (stock) -> 0x2000 (movs r0, #0) */
#define VA_FMT_JUMP_TBL_BASE     0x067E6DD8u /* + (qid - 2) * 4: 0x03FA -> 0x03FC */
#define G3_FROM_G2_DELTA         0x019DF648u /* 0x08A68B6C - 0x07089524 */
#define G4_FROM_G3_SUB           0x00000800u /* 0x08A68B6C - 0x08A6836C */

#define PHYS_SLOT_COUNT          16u /* All 17 MOV slots except fixed anchor [14] 0x00CE */
#define USER_SLOT_MAX            15u /* 15 user slots + [13] fixed fallback 0x00BE */
#define UNLOCK_MODE_COUNT        25u

/* Rate-control descriptor constants */
#define RCP_DESC_BYTES           116u
#define RCP_SLOT_STRIDE          128u /* 32B-aligned */
#define RCP_W_BITRATE            0x18u
#define RCP_W_BITRATE2           0x1Cu
#define RCP_W_WIDTH              0x20u
#define RCP_W_HEIGHT             0x24u
#define RCP_W_PERIOD             0x28u
#define RCP_W_AVE_BITRATE        0x48u

#define RC12_DESC_BYTES          12u
#define RC12_SLOT_STRIDE         32u  /* 32B-aligned */

#define RC74C_DESC_BYTES         0x74Cu
#define RC74C_SLOT_STRIDE        0x760u /* 32B-aligned */

#define RC_SLOT_COUNT            4u
#define PROBE_MAX                20u
#define LOG_BUF_BYTES            2048u

#define TARGET_COUNT             5u
#define SCOPE_COUNT              3u
#define TARGET_6K_COUNT          6u

#define LITE_MAX_PROFILE_ID      0x2000u
#define LITE_4K_HEIGHT           2160u
#define LITE_4KA_WIDTH           3328u
#define LITE_4KA_HEIGHT          2496u
#define LITE_4K_MIN_SRC_BPS      70000000u
#define LITE_6K_MIN_WIDTH        4992u
#define LITE_6K_MIN_HEIGHT       3312u
#define LITE_6K_MIN_SRC_BPS      150000000u

typedef const uint8_t *(*rc_select_fn_t)(uint32_t profile_id);
typedef void (*pwr_off_fn_t)(void);

typedef struct {
    uint32_t addr;
    uint16_t allowed0;
    uint16_t allowed1;
} VpAnchor;

typedef struct {
    uint16_t stock_qid;
    uint16_t reserved;
    uint32_t g1_lo; /* 0x06F15E30 whitelist entry (HI = g1_lo + 2) */
    uint32_t g2_lo; /* 0x07089524 ROM template (HI = +8; G3 = +delta; G4 = G3 - 0x800) */
} VpPhysSlot;

typedef struct {
    uint16_t    qid;
    uint8_t     needs_fmt_patch; /* 1 if 0x067E6DD8 is stock 0x03FA -> needs 0x03FC */
    uint8_t     default_on;      /* 1 for LumiMod/Luminol default 14/15 set */
    const char *label;
} VpModeDef;

typedef struct {
    uint32_t profile_id;
    uint32_t desc_va;
    uint32_t bps;
    uint32_t ave_bps;
    uint32_t width;
    uint32_t height;
    uint32_t period;
    uint32_t hits;
} VpProbeRec;

/* Core 11 MC801 V2.90 signature anchors in 03_program.bin */
static const VpAnchor k_core_anchors[11] = {
    { 0x066B493Au, 0x2801u, 0x2801u },
    { 0x066B493Eu, 0xB2E0u, 0xB2E0u },
    { 0x066B4952u, 0x486Bu, 0x486Bu },
    { 0x066B4956u, 0xBD10u, 0xBD10u },
    { 0x06F15E8Cu, 0x00CEu, 0x00CEu },
    { 0x06F15E98u, 0xFFFFu, 0xFFFFu },
    { 0x07089604u, 0x00CEu, 0x00CEu },
    { 0x07089634u, 0xFFFFu, 0xFFFFu },
    { 0x068261B4u, 0x460Du, 0x460Du },
    { 0x068261B6u, 0x4628u, 0x2000u },
    { 0x068261B8u, 0xE8BDu, 0xE8BDu },
};

/* All 16 writable physical positions in the 17-row NTSC MOV menu (row [14] 0x00CE is
 * the untouched runtime anchor; phys[13] always receives fallback 0x00BE so phys[0..12]
 * give 13 uninterrupted sorted top rows above FHD, plus phys[14..15] below 0x00CE). */
static const VpPhysSlot k_phys_slots[PHYS_SLOT_COUNT] = {
    { 0x0092u, 0u, 0x06F15E54u, 0x07089524u }, /* phys[ 0] menu row  0 */
    { 0x0094u, 0u, 0x06F15E58u, 0x07089534u }, /* phys[ 1] menu row  1 */
    { 0x0095u, 0u, 0x06F15E5Cu, 0x07089544u }, /* phys[ 2] menu row  2 */
    { 0x0096u, 0u, 0x06F15E60u, 0x07089554u }, /* phys[ 3] menu row  3 */
    { 0x0097u, 0u, 0x06F15E64u, 0x07089564u }, /* phys[ 4] menu row  4 */
    { 0x009Bu, 0u, 0x06F15E74u, 0x07089574u }, /* phys[ 5] menu row  5 */
    { 0x009Fu, 0u, 0x06F15E68u, 0x07089584u }, /* phys[ 6] menu row  6 */
    { 0x00A1u, 0u, 0x06F15E78u, 0x07089594u }, /* phys[ 7] menu row  7 */
    { 0x00A5u, 0u, 0x06F15E6Cu, 0x070895A4u }, /* phys[ 8] menu row  8 */
    { 0x00A8u, 0u, 0x06F15E7Cu, 0x070895B4u }, /* phys[ 9] menu row  9 */
    { 0x00A7u, 0u, 0x06F15E70u, 0x070895C4u }, /* phys[10] menu row 10 */
    { 0x00BEu, 0u, 0x06F15E80u, 0x070895D4u }, /* phys[11] menu row 11 */
    { 0x00C0u, 0u, 0x06F15E84u, 0x070895E4u }, /* phys[12] menu row 12 */
    { 0x00CCu, 0u, 0x06F15E88u, 0x070895F4u }, /* phys[13] menu row 13 -> holds 0x00BE */
    /* menu row 14 (0x06F15E8C / 0x07089604) = 0x00CE FIXED ANCHOR, NEVER TOUCHED */
    { 0x00D1u, 0u, 0x06F15E90u, 0x07089614u }, /* phys[14] menu row 15 */
    { 0x00D2u, 0u, 0x06F15E94u, 0x07089624u }, /* phys[15] menu row 16 */
};

/* Unused-slot bottom fillers ordered lowest-res first so unused slots never break
 * the top-to-bottom High->Low Resolution/Bitrate/FPS sort order! */
static const uint16_t k_fallback_pool[USER_SLOT_MAX] = {
    0x00D1u, 0x00D2u, 0x00C0u, 0x00A7u, 0x00A5u,
    0x009Fu, 0x0097u, 0x0095u, 0x0092u, 0x00CCu,
    0x00A8u, 0x00A1u, 0x009Bu, 0x0096u, 0x0094u,
};

/* All 25 selectable modes in STRICT canonical descending sort order:
 *   1) Resolution: 6K OG > 5.9K > 5.4K OG > C4K > 4K > 4K-A > FHD
 *   2) Bitrate:    400M > 200M > 150M > 100M
 *   3) Frame Rate: 59.94p > 47.95p > 29.97p > 23.98p
 * Default ON = 14 / 15 (exact LumiMod/Luminol v_patch default: 6 stock 10b + 8 unlocked). */
static const VpModeDef k_modes[UNLOCK_MODE_COUNT] = {
    /* 6K / 5.9K / 5.4K OG */
    { 0x00EDu, 0u, 1u, "6K OG 200M 24p"        }, /*  0: verified (default ON) */
    { 0x00F4u, 0u, 0u, "5.9K 200M 30p"         }, /*  1: verified (s5-unlocker) */
    { 0x00F1u, 0u, 1u, "5.9K 200M 24p"         }, /*  2: verified (default ON) */
    { 0x00F0u, 0u, 0u, "5.4K OG 30p [实验]"    }, /*  3: experimental */

    /* C4K (4096x2160) */
    { 0x0090u, 1u, 1u, "C4K 400M 30p ALL-I"    }, /*  4: verified (default ON) */
    { 0x0098u, 1u, 1u, "C4K 400M 24p ALL-I"    }, /*  5: verified (default ON) */
    { 0x008Bu, 0u, 0u, "C4K 200M 60p [实验]"   }, /*  6: experimental */
    { 0x008Du, 1u, 0u, "C4K 200M 48p [实验]"   }, /*  7: experimental */
    { 0x0094u, 0u, 1u, "C4K 150M 30p 原厂"     }, /*  8: stock 10b 422 (default ON) */
    { 0x0096u, 0u, 1u, "C4K 150M 24p 原厂"     }, /*  9: stock 10b 422 (default ON) */

    /* 4K (3840x2160) */
    { 0x00A3u, 1u, 1u, "4K 400M 30p ALL-I"     }, /* 10: verified (default ON) */
    { 0x00A9u, 1u, 1u, "4K 400M 24p ALL-I"     }, /* 11: verified (default ON) */
    { 0x009Bu, 0u, 1u, "4K 200M 60p 原厂"      }, /* 12: stock 10b 420 (default ON) */
    { 0x009Du, 1u, 0u, "4K 200M 48p [实验]"    }, /* 13: experimental */
    { 0x00A1u, 0u, 1u, "4K 150M 30p 原厂"      }, /* 14: stock 10b 422 (default ON) */
    { 0x00A8u, 0u, 1u, "4K 150M 24p 原厂"      }, /* 15: stock 10b 422 (default ON) */

    /* 4K-A (3328x2496) */
    { 0x00B5u, 1u, 1u, "4K-A 400M 30p ALL-I"   }, /* 16: verified (default ON) */
    { 0x00B8u, 1u, 1u, "4K-A 400M 24p ALL-I"   }, /* 17: verified (default ON) */
    { 0x00AEu, 1u, 0u, "4K-A 200M 60p [实验]"  }, /* 18: experimental */
    { 0x00B0u, 1u, 0u, "4K-A 200M 48p [实验]"  }, /* 19: experimental */
    { 0x00B4u, 1u, 0u, "4K-A 150M 30p [实验]"  }, /* 20: experimental */
    { 0x00B7u, 1u, 0u, "4K-A 150M 24p [实验]"  }, /* 21: experimental */

    /* FHD (1920x1080) */
    { 0x00BCu, 1u, 0u, "FHD 200M 60p [实验]"   }, /* 22: experimental */
    { 0x00C8u, 1u, 0u, "FHD 100M 48p [实验]"   }, /* 23: experimental */
    { 0x00CCu, 0u, 1u, "FHD 100M 30p 原厂"     }, /* 24: stock 10b 422 (default ON) */
};

/* Page-to-mode index mappings (every page strictly sorted High->Low!) */
static const uint8_t k_pg_og_modes[5]    = { 0u, 1u, 2u, 3u, 6u };
static const uint8_t k_pg_alli_modes[6]  = { 4u, 5u, 10u, 11u, 16u, 17u };
static const uint8_t k_pg_hfr_modes[4]   = { 7u, 13u, 22u, 23u };
static const uint8_t k_pg_4ka_modes[4]   = { 18u, 19u, 20u, 21u };
static const uint8_t k_pg_stock_modes[6] = { 8u, 9u, 12u, 14u, 15u, 24u };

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

/* ---- runtime handles & state ---- */
static const S5CoreApi *s_api = 0;
static S5HookId         s_id_pwr   = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rcp   = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rc12  = S5_HOOK_INVALID_ID;
static S5HookId         s_id_rc74c = S5_HOOK_INVALID_ID;
static pwr_off_fn_t     s_next_pwr   = 0;
static rc_select_fn_t   s_next_rcp   = 0;
static rc_select_fn_t   s_next_rc12  = 0;
static rc_select_fn_t   s_next_rc74c = 0;
static S5UiHandle       s_id_hud     = S5_UI_INVALID_HANDLE;

/* ---- persisted user settings ---- */
static int32_t  s_lite_en   = 0;
static int32_t  s_4k_target = 0;
static int32_t  s_4k_scope  = 0;
static int32_t  s_6k_target = 3;
static int32_t  s_rec_limit = 1;
static int32_t  s_mode_on[UNLOCK_MODE_COUNT];
static uint32_t s_mode_idx_ctx[UNLOCK_MODE_COUNT];

/* ---- dynamic slot & patch tracking ---- */
static uint8_t  s_anchors_ok       = 0u;
static uint8_t  s_core_anchors_ok  = 0u;
static uint8_t  s_rec_limit_active = 0u;
static uint8_t  s_slot_count_used  = 0u;
static uint8_t  s_g4_patched_any   = 0u;
static uint8_t  s_phys_dirty       = 0u;
static uint16_t s_phys_cur_qid[PHYS_SLOT_COUNT];
static uint8_t  s_mode_fmt_patched[UNLOCK_MODE_COUNT];

/* ---- private 32B-aligned rotating descriptor slots for Lite ---- */
static uint8_t  s_rcp_slots[RC_SLOT_COUNT][RCP_SLOT_STRIDE]     __attribute__((aligned(32)));
static uint8_t  s_rc12_slots[RC_SLOT_COUNT][RC12_SLOT_STRIDE]   __attribute__((aligned(32)));
static uint8_t  s_rc74c_slots[RC_SLOT_COUNT][RC74C_SLOT_STRIDE] __attribute__((aligned(32)));
static uint32_t s_rcp_slot_idx   = 0u;
static uint32_t s_rc12_slot_idx  = 0u;
static uint32_t s_rc74c_slot_idx = 0u;

static VpProbeRec s_probe_rec[PROBE_MAX];
static uint32_t   s_probe_n      = 0u;
static uint32_t   s_overlay_hits = 0u;
static uint32_t   s_rc12_hits    = 0u;
static uint32_t   s_rc74c_hits   = 0u;

static char s_log[LOG_BUF_BYTES];
static char s_hud_txt[48];

/* Live HUD diagnostic transition ring (dumped in VPAT.LOG for exact HW verification) */
#define HUD_HIST_MAX 16u
typedef struct {
    uint16_t ui;
    uint16_t pb1_scr;
    uint8_t  dm;
    uint8_t  lv_disp;
    uint8_t  vid;
    uint8_t  rec;
    uint8_t  f0;
    uint8_t  f1;
    uint8_t  f2;
    uint8_t  drew;
} VpHudSnap;
static VpHudSnap s_hud_hist[HUD_HIST_MAX];
static uint32_t  s_hud_hist_n    = 0u;
static uint16_t  s_last_non_lv_ui = 0u;
static uint8_t   s_last_lv_disp   = 0u;
static uint8_t   s_last_vid_flag  = 0u;

/* ============================ low-level helpers ============================ */

static void vp_copy_words(void *dst, const void *src, uint32_t n_bytes)
{
    uint32_t       *dw = (uint32_t *)dst;
    const uint32_t *sw = (const uint32_t *)src;
    uint32_t        words = n_bytes >> 2;
    uint32_t        i;
    for (i = 0u; i < words; ++i)
        dw[i] = sw[i];
}

static uint32_t vp_rd32(const uint8_t *p)
{
    return *(const uint32_t *)(const void *)p;
}

static void vp_wr32(uint8_t *p, uint32_t v)
{
    *(uint32_t *)(void *)p = v;
}

static uint8_t vp_rd8_va(uint32_t va)
{
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static uint16_t vp_rd16_va(uint32_t va)
{
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static uint32_t vp_rd32_va(uint32_t va)
{
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static void vp_wr16_va(uint32_t va, uint16_t val, int is_code)
{
    volatile uint16_t *p = (volatile uint16_t *)(uintptr_t)va;
    *p = val;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 2u);
    if (is_code && s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(va & ~3u, 8u);
}

static void vp_wr32_va(uint32_t va, uint32_t val, int is_code)
{
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)va;
    *p = val;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 4u);
    if (is_code && s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(va & ~3u, 8u);
}

static uint32_t vp_put_str(char *buf, uint32_t cap, uint32_t pos, const char *s)
{
    uint32_t i = 0u;
    while (s && s[i] && pos + 1u < cap)
        buf[pos++] = s[i++];
    if (pos < cap)
        buf[pos] = '\0';
    return pos;
}

static uint32_t vp_put_u32(char *buf, uint32_t cap, uint32_t pos, uint32_t v)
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

static uint32_t vp_put_hex32(char *buf, uint32_t cap, uint32_t pos, uint32_t v)
{
    static const char k_hex[] = "0123456789ABCDEF";
    int32_t shift;
    pos = vp_put_str(buf, cap, pos, "0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        if (pos + 1u >= cap)
            return pos;
        buf[pos++] = k_hex[(v >> (uint32_t)shift) & 0xFu];
    }
    if (pos < cap)
        buf[pos] = '\0';
    return pos;
}

/* Pure volatile RAM mirror of firmware 0x066B492A(0) (live Rec Quality QID). */
static uint16_t vp_read_live_qid(void)
{
    uint16_t qid;
    uint8_t  fmt;

    if (vp_rd8_va(VA_QID_CINE24_FLAG) == 1u)
        return (uint16_t)(vp_rd16_va(VA_QID_CINE24_VAL) & 0x7FFFu);

    qid = vp_rd16_va(VA_QID_DEFAULT);
    fmt = vp_rd8_va(VA_VIDEO_FMT_SEL);
    if (fmt == 0u)
        qid = vp_rd16_va(VA_QID_FMT0);
    else if (fmt == 5u)
        qid = vp_rd16_va(VA_QID_MP4);
    else if (fmt == 6u)
        qid = vp_rd16_va(VA_QID_MOV);
    else if (fmt == 7u)
        qid = vp_rd16_va(VA_QID_FMT7);
    else if (fmt == 8u)
        qid = vp_rd16_va(VA_QID_FMT8);

    return (uint16_t)(qid & 0x7FFFu);
}

/* Scan 0x08AA45E0 descriptor table (40B/entry) matching firmware 0x066B2848. */
static uint32_t vp_lookup_qid_desc(uint16_t qid)
{
    uint32_t i;
    uint32_t va = VA_QID_DESC_TBL;

    if (qid == 0u || vp_rd32_va(VA_QID_DESC_TBL + QID_DESC_STRIDE) == 0u)
        return 0u;
    for (i = 0u; i < QID_DESC_MAX_ENTRIES; ++i) {
        uint32_t w0 = vp_rd32_va(va);
        if (w0 == 0x8100u)
            return 0u;
        if (w0 == (uint32_t)qid)
            return va;
        va += QID_DESC_STRIDE;
    }
    return 0u;
}

/* ============================ sorted 15-slot unlocker ====================== */

static void vp_check_anchors(void)
{
    uint32_t i;
    uint8_t  core_ok = 0u;
    uint8_t  g3_ok;
    uint8_t  g4_ok;

    for (i = 0u; i < 11u; ++i) {
        uint16_t cur = vp_rd16_va(k_core_anchors[i].addr);
        if (cur == k_core_anchors[i].allowed0 || cur == k_core_anchors[i].allowed1)
            core_ok++;
    }
    g3_ok = (vp_rd16_va(VA_ANCHOR_G3_ACTIVE_TPL) == 0x00CEu) ? 1u : 0u;
    g4_ok = (vp_rd16_va(VA_ANCHOR_G4_LIVE_MENU)  == 0x00CEu) ? 1u : 0u;

    s_core_anchors_ok = (core_ok == 11u) ? 1u : 0u;
    s_anchors_ok      = (uint8_t)(core_ok + g3_ok + g4_ok);
}

static void vp_write_phys_slot(uint32_t phys_i, uint16_t qid, int set_vis)
{
    const VpPhysSlot *sl = &k_phys_slots[phys_i];
    uint16_t qid_hi = (uint16_t)(qid | 0x8000u);
    uint32_t g3_lo  = sl->g2_lo + G3_FROM_G2_DELTA;
    uint32_t g4_lo  = g3_lo - G4_FROM_G3_SUB;

    vp_wr16_va(sl->g1_lo,      qid,    0);
    vp_wr16_va(sl->g1_lo + 2u, qid_hi, 0);
    vp_wr16_va(sl->g2_lo,      qid,    0);
    vp_wr16_va(sl->g2_lo + 8u, qid_hi, 0);

    if (vp_rd16_va(VA_ANCHOR_G3_ACTIVE_TPL) == 0x00CEu) {
        vp_wr16_va(g3_lo,      qid,    0);
        vp_wr16_va(g3_lo + 8u, qid_hi, 0);
    }
    if (vp_rd16_va(VA_ANCHOR_G4_LIVE_MENU) == 0x00CEu) {
        vp_wr16_va(g4_lo,      qid,    0);
        if (set_vis)
            vp_wr16_va(g4_lo + 2u, 0x0104u, 0);
        vp_wr16_va(g4_lo + 8u, qid_hi, 0);
        s_g4_patched_any = 1u;
    }
    s_phys_cur_qid[phys_i] = qid;
}

static uint32_t vp_fmt_tbl_va(uint16_t qid)
{
    return VA_FMT_JUMP_TBL_BASE + ((uint32_t)qid - 2u) * 4u;
}

static void vp_sync_rec_limit(void)
{
    if (!s_core_anchors_ok)
        return;
    if (s_rec_limit) {
        vp_wr16_va(VA_REC_LIMIT_PATCH, 0x2000u, 1);
        s_rec_limit_active = 1u;
    } else if (s_rec_limit_active) {
        vp_wr16_va(VA_REC_LIMIT_PATCH, 0x4628u, 1);
        s_rec_limit_active = 0u;
    }
}

static uint32_t vp_count_modes_enabled(void)
{
    uint32_t i;
    uint32_t n = 0u;
    for (i = 0u; i < UNLOCK_MODE_COUNT; ++i) {
        if (s_mode_on[i])
            n++;
    }
    return n;
}

/* Rebuild all 16 writable NTSC MOV slots in strict canonical descending order:
 *   phys[0..12]  <- top 13 selected modes (6K -> 5.9K -> 5.4K -> C4K -> 4K -> 4K-A -> FHD)
 *   phys[13]     <- 0x00BE (FHD 60p 4:2:2 fixed fallback, sits cleanly in FHD section)
 *   [row 14]     <- 0x00CE (FHD 30p 8b untouched anchor)
 *   phys[14..15] <- remaining selected modes #14..15 (or lowest-res unused stock QIDs) */
static void vp_sync_slots(void)
{
    uint16_t user_qids[USER_SLOT_MAX];
    uint8_t  mode_active[UNLOCK_MODE_COUNT];
    uint32_t count = 0u;
    uint32_t m;
    uint32_t i;

    vp_check_anchors();
    if (!s_core_anchors_ok)
        return;

    vp_sync_rec_limit();

    for (m = 0u; m < UNLOCK_MODE_COUNT; ++m)
        mode_active[m] = 0u;

    /* 1) Collect active modes in strict descending order (k_modes is pre-sorted). */
    for (m = 0u; m < UNLOCK_MODE_COUNT; ++m) {
        if (s_mode_on[m] && count < USER_SLOT_MAX) {
            user_qids[count++] = k_modes[m].qid;
            mode_active[m]     = 1u;
        }
    }
    s_slot_count_used = (uint8_t)count;

    /* 2) Pad any remaining bottom slots (< 15) with lowest-res unique stock QIDs. */
    for (i = 0u; i < USER_SLOT_MAX && count < USER_SLOT_MAX; ++i) {
        uint16_t cand = k_fallback_pool[i];
        uint32_t j;
        int      dup = 0;
        for (j = 0u; j < count; ++j) {
            if (user_qids[j] == cand) {
                dup = 1;
                break;
            }
        }
        if (!dup)
            user_qids[count++] = cand;
    }

    /* 3) Sync 0x067E6DD8 MOV format jump table for active/inactive modes. */
    for (m = 0u; m < UNLOCK_MODE_COUNT; ++m) {
        if (!k_modes[m].needs_fmt_patch)
            continue;
        uint32_t fva = vp_fmt_tbl_va(k_modes[m].qid);
        if (mode_active[m]) {
            uint32_t cur = vp_rd32_va(fva);
            if (cur == 0x000003FAu || cur == 0x000003FCu) {
                vp_wr32_va(fva, 0x000003FCu, 1);
                s_mode_fmt_patched[m] = 1u;
            }
        } else if (s_mode_fmt_patched[m]) {
            if (vp_rd32_va(fva) == 0x000003FCu)
                vp_wr32_va(fva, 0x000003FAu, 1);
            s_mode_fmt_patched[m] = 0u;
        }
    }

    /* 4) Write sorted table into G1..G4 across all 16 physical slots. */
    s_g4_patched_any = 0u;
    for (i = 0u; i < 13u; ++i)
        vp_write_phys_slot(i, user_qids[i], 1);
    vp_write_phys_slot(13u, 0x00BEu, 1); /* fixed fallback right above 0x00CE */
    vp_write_phys_slot(14u, user_qids[13u], 1);
    vp_write_phys_slot(15u, user_qids[14u], 1);
    s_phys_dirty = 1u;
}

static void vp_restore_all_unlocks(void)
{
    uint32_t i;
    uint32_t m;

    if (!s_core_anchors_ok)
        return;

    if (s_phys_dirty) {
        for (i = 0u; i < PHYS_SLOT_COUNT; ++i)
            vp_write_phys_slot(i, k_phys_slots[i].stock_qid, 0);
        s_phys_dirty = 0u;
    }
    for (m = 0u; m < UNLOCK_MODE_COUNT; ++m) {
        if (s_mode_fmt_patched[m]) {
            uint32_t fva = vp_fmt_tbl_va(k_modes[m].qid);
            if (vp_rd32_va(fva) == 0x000003FCu)
                vp_wr32_va(fva, 0x000003FAu, 1);
            s_mode_fmt_patched[m] = 0u;
        }
    }
    if (s_rec_limit_active) {
        vp_wr16_va(VA_REC_LIMIT_PATCH, 0x4628u, 1);
        s_rec_limit_active = 0u;
    }
    s_slot_count_used = 0u;
    s_g4_patched_any  = 0u;
}

/* ============================ Lite bitrate engine ========================== */

static uint32_t vp_scale_u32(uint32_t val, uint32_t dst_bps, uint32_t src_bps)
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

static int vp_match_lite_target(uint32_t profile_id, const uint8_t *raw_rcp,
                                uint32_t *out_src_bps, uint32_t *out_dst_bps)
{
    uint32_t w;
    uint32_t h;
    uint32_t w6;
    uint32_t w18;
    uint32_t dst;

    if (!s_lite_en || !raw_rcp || profile_id >= LITE_MAX_PROFILE_ID)
        return 0;

    w   = vp_rd32(raw_rcp + RCP_W_WIDTH);
    h   = vp_rd32(raw_rcp + RCP_W_HEIGHT);
    w6  = vp_rd32(raw_rcp + RCP_W_BITRATE);
    w18 = vp_rd32(raw_rcp + RCP_W_AVE_BITRATE);
    if (w18 == 0u)
        return 0;

    /* 1) 4K / C4K (h==2160) & 4K-A (3328x2496) 4:2:0 branch */
    if ((h == LITE_4K_HEIGHT || (w == LITE_4KA_WIDTH && h == LITE_4KA_HEIGHT)) &&
        w6 >= LITE_4K_MIN_SRC_BPS) {
        uint32_t scope = (uint32_t)s_4k_scope % SCOPE_COUNT;
        if (scope == 1u && profile_id >= 0x1000u)
            return 0;
        if (scope == 2u && profile_id < 0x1000u)
            return 0;
        dst = s_target_bps[(uint32_t)s_4k_target % TARGET_COUNT];
        if (dst < w6) {
            *out_src_bps = w6;
            *out_dst_bps = dst;
            return 1;
        }
        return 0;
    }

    /* 2) 5.4K / 5.9K / 6K OG HEVC branch */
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

static void vp_probe_note(uint32_t id, const uint8_t *d, uint32_t bps,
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

static const uint8_t *vp_rcp_select(uint32_t profile_id)
{
    const uint8_t *d;
    uint32_t       src_bps = 0u;
    uint32_t       dst_bps = 0u;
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

    vp_probe_note(profile_id, d,
                  vp_rd32(d + RCP_W_BITRATE),
                  vp_rd32(d + RCP_W_AVE_BITRATE),
                  vp_rd32(d + RCP_W_WIDTH),
                  vp_rd32(d + RCP_W_HEIGHT),
                  vp_rd32(d + RCP_W_PERIOD));

    if (vp_match_lite_target(profile_id, d, &src_bps, &dst_bps) == 0)
        return d;

    idx = s_rcp_slot_idx;
    s_rcp_slot_idx = (idx + 1u) & (RC_SLOT_COUNT - 1u);
    slot = s_rcp_slots[idx];
    vp_copy_words(slot, d, RCP_DESC_BYTES);

    w7  = vp_rd32(d + RCP_W_BITRATE2);
    w18 = vp_rd32(d + RCP_W_AVE_BITRATE);
    new_w18 = vp_scale_u32(w18, dst_bps, src_bps);
    if (new_w18 >= dst_bps)
        new_w18 = (dst_bps > 1000000u) ? (dst_bps - 1000000u) : dst_bps;

    vp_wr32(slot + RCP_W_BITRATE, dst_bps);
    vp_wr32(slot + RCP_W_AVE_BITRATE, new_w18);
    if (w7 != 0u)
        vp_wr32(slot + RCP_W_BITRATE2, vp_scale_u32(w7, dst_bps, src_bps));

    s_overlay_hits++;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RCP_DESC_BYTES);
    return slot;
}

static const uint8_t *vp_rc12_select(uint32_t profile_id)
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
    if (!d || !s_lite_en || !s_next_rcp)
        return d;

    raw_rcp = s_next_rcp(profile_id);
    if (vp_match_lite_target(profile_id, raw_rcp, &src_bps, &dst_bps) == 0)
        return d;

    max_k = vp_rd32(d + 0u);
    avg_k = vp_rd32(d + 4u);
    if (max_k == 0u && avg_k == 0u)
        return d;

    idx = s_rc12_slot_idx;
    s_rc12_slot_idx = (idx + 1u) & (RC_SLOT_COUNT - 1u);
    slot = s_rc12_slots[idx];
    vp_copy_words(slot, d, RC12_DESC_BYTES);

    new_max = vp_scale_u32(max_k, dst_bps, src_bps);
    new_avg = vp_scale_u32(avg_k, dst_bps, src_bps);
    if (new_max != 0u && new_avg > new_max)
        new_avg = new_max;

    vp_wr32(slot + 0u, new_max);
    vp_wr32(slot + 4u, new_avg);

    s_rc12_hits++;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RC12_DESC_BYTES);
    return slot;
}

static const uint8_t *vp_rc74c_select(uint32_t profile_id)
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
    if (!d || !s_lite_en || profile_id >= 0x1000u || !s_next_rcp)
        return d;

    raw_rcp = s_next_rcp(profile_id);
    if (vp_match_lite_target(profile_id, raw_rcp, &src_bps, &dst_bps) == 0)
        return d;

    idx = s_rc74c_slot_idx;
    s_rc74c_slot_idx = (idx + 1u) & (RC_SLOT_COUNT - 1u);
    slot = s_rc74c_slots[idx];
    vp_copy_words(slot, d, RC74C_DESC_BYTES);

    for (i = 0u; i < 7u; ++i) {
        uint32_t off = s_rc74c_scale_offs[i];
        uint32_t val = vp_rd32(slot + off);
        if (val != 0u)
            vp_wr32(slot + off, vp_scale_u32(val, dst_bps, src_bps));
    }

    s_rc74c_hits++;
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)slot, RC74C_DESC_BYTES);
    return slot;
}

/* On-demand mounting/unmounting of the 3 encoder hooks (0 hooks when Lite is OFF). */
static void vp_remove_lite_hooks(void)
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
    s_next_rc74c = 0;
    s_next_rc12  = 0;
    s_next_rcp   = 0;
}

static int vp_install_lite_hooks(void)
{
    if (!s_api)
        return -1;
    if (s_id_rcp != S5_HOOK_INVALID_ID)
        return 0;
    if (s_api->hook_inline(VA_RCP_SELECT, (void *)vp_rcp_select,
                           &s_id_rcp, (void **)&s_next_rcp) != S5_HOOK_OK) {
        vp_remove_lite_hooks();
        return -1;
    }
    if (s_api->hook_inline(VA_RC12_SELECT, (void *)vp_rc12_select,
                           &s_id_rc12, (void **)&s_next_rc12) != S5_HOOK_OK) {
        vp_remove_lite_hooks();
        return -2;
    }
    if (s_api->hook_inline(VA_RC74C_SELECT, (void *)vp_rc74c_select,
                           &s_id_rc74c, (void **)&s_next_rc74c) != S5_HOOK_OK) {
        vp_remove_lite_hooks();
        return -3;
    }
    return 0;
}

static void vp_sync_hud(void)
{
    if (s_api && s_api->ui_set_hud_visible && s_id_hud != S5_UI_INVALID_HANDLE)
        (void)s_api->ui_set_hud_visible(s_id_hud, s_lite_en ? 1 : 0);
}

/* ============================ power-off teardown =========================== */

static void vp_teardown_all(void)
{
    vp_restore_all_unlocks();
    vp_remove_lite_hooks();
    if (s_api && s_id_pwr != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_id_pwr);
        s_id_pwr = S5_HOOK_INVALID_ID;
    }
    s_next_pwr = 0;
}

static void vp_on_deinit(void)
{
    vp_teardown_all();
}

static void vp_hook_power_off(void)
{
    pwr_off_fn_t next = s_next_pwr;
    vp_teardown_all();
    if (next)
        next();
}

/* =============================== LiveView HUD ============================== */

/* Exact Q-Menu screen ID classification (verified on real DC-S5 V2.90 hardware via VPAT.LOG
 * + 03_program @ 0x068B5922..0x068B5986 & UIQMenu.c & 05_postboot1 @ 0x0737C9BC):
 *   - 4x3 Tile Q-Menu (0x068B5922 8-way switch): 0x70C4..0x70C7, 0x70D5..0x70D8 (HW-proven 0x70C5!)
 *   - Legacy/Classic Q-Menu (UIQMenu.c):         0x5002..0x501F (excl. Main Menu 0x500C/0x500D/0x501A)
 *                                                plus low IDs 0x001B / 0x001C / 0x001D.
 *   - Main Menu (0x5001/500C/500D/501A/5020+, 0x0001), Playback (0x3xxx), and all other
 *     Setup/Dialogs (0x4xxx/0x6xxx/0x7xxx) remain strictly hidden. */
static int vp_is_qmenu_screen(uint16_t scr)
{
    if ((scr >= 0x70C4u && scr <= 0x70C7u) ||
        (scr >= 0x70D5u && scr <= 0x70D8u))
        return 1;
    if (scr >= 0x5002u && scr <= 0x501Fu) {
        if (scr == 0x500Cu || scr == 0x500Du || scr == 0x501Au)
            return 0;
        return 1;
    }
    if (scr == 0x001Bu || scr == 0x001Cu || scr == 0x001Du)
        return 1;
    return 0;
}

static int vp_is_main_or_setup_screen(uint16_t scr)
{
    uint16_t hi;
    if (vp_is_qmenu_screen(scr))
        return 0;
    hi = (uint16_t)(scr & 0xF000u);
    if (scr == 0x5001u || scr == 0x500Cu || scr == 0x500Du || scr == 0x501Au ||
        (scr >= 0x5020u && scr <= 0x5FFFu))
        return 1;
    if (hi == 0x3000u || hi == 0x4000u || hi == 0x6000u || hi == 0x7000u)
        return 1;
    return 0;
}

static void vp_hud_record(uint16_t ui, uint16_t pb1_scr, uint8_t dm, uint8_t lv_disp,
                          uint8_t vid, uint8_t rec, uint8_t f0, uint8_t f1, uint8_t f2,
                          uint8_t drew)
{
    uint32_t idx;
    if (s_hud_hist_n > 0u) {
        const VpHudSnap *prev = &s_hud_hist[(s_hud_hist_n - 1u) % HUD_HIST_MAX];
        if (prev->ui == ui && prev->pb1_scr == pb1_scr && prev->dm == dm &&
            prev->lv_disp == lv_disp && prev->vid == vid && prev->rec == rec &&
            prev->f0 == f0 && prev->f1 == f1 && prev->f2 == f2 && prev->drew == drew)
            return;
    }
    idx = s_hud_hist_n % HUD_HIST_MAX;
    s_hud_hist[idx].ui      = ui;
    s_hud_hist[idx].pb1_scr = pb1_scr;
    s_hud_hist[idx].dm      = dm;
    s_hud_hist[idx].lv_disp = lv_disp;
    s_hud_hist[idx].vid     = vid;
    s_hud_hist[idx].rec     = rec;
    s_hud_hist[idx].f0      = f0;
    s_hud_hist[idx].f1      = f1;
    s_hud_hist[idx].f2      = f2;
    s_hud_hist[idx].drew    = drew;
    s_hud_hist_n++;
}

static void vp_hud_render(void *ctx, int32_t surf_w, int32_t surf_h)
{
    uint32_t pos = 0u;
    uint32_t cap = (uint32_t)sizeof(s_hud_txt);
    uint8_t  disp_mode;
    uint8_t  lv_disp;
    uint8_t  vid_flag;
    uint8_t  rec_flag;
    uint8_t  pb1_f0;
    uint8_t  pb1_f1;
    uint8_t  pb1_f2;
    uint16_t ui_state;
    uint16_t pb1_scr;
    uint16_t live_qid;
    uint32_t desc_va;
    int32_t  sw;
    int32_t  sh;
    int32_t  tw;
    int32_t  bw;
    int32_t  rm;
    int32_t  x;
    int32_t  y;
    int      is_lv;
    int      is_qmenu;
    (void)ctx;

    if (!s_api || !s_api->gfx_measure_text || !s_api->gfx_fill_rrect || !s_api->gfx_draw_text)
        return;
    if (!s_lite_en)
        return;
    if (s_api->ui_is_open && s_api->ui_is_open())
        return;

    /* 1. Read native GUI screen, PB1 OSD state, DISP. overlay style, and Video/Photo mode flags. */
    disp_mode = vp_rd8_va(VA_LV_DISP_MODE);
    ui_state  = vp_rd16_va(VA_UI_STATE);
    lv_disp   = vp_rd8_va(VA_OSD_LV_DISP_STYLE);
    vid_flag  = vp_rd8_va(VA_OSD_VIDEO_MODE_U8);
    rec_flag  = vp_rd8_va(VA_OSD_MOVIE_REC);
    pb1_scr   = vp_rd16_va(VA_OSD_SCREEN_ID);
    pb1_f0    = vp_rd8_va(VA_OSD_STATE_BASE + 0u);
    pb1_f1    = vp_rd8_va(VA_OSD_STATE_BASE + 1u);
    pb1_f2    = vp_rd8_va(VA_OSD_STATE_BASE + 2u);

    s_last_lv_disp  = lv_disp;
    s_last_vid_flag = vid_flag;
    if (ui_state != 0u && (ui_state & 0xF000u) != 0x1000u)
        s_last_non_lv_ui = ui_state;

    /* 2. Hide in Playback / Auto-Review. */
    if (disp_mode == 2u) {
        vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 0u);
        return;
    }

    /* 3. Video mode only: hide in Photo modes (iA/P/A/S/M) unless actively recording video.
     *    ui_state == 0 is allowed for Unicorn offline verification harness. */
    if (ui_state != 0u && (vid_flag & 0x04u) == 0u && rec_flag != 1u) {
        vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 0u);
        return;
    }

    /* 4. Allow ONLY LiveView/Rec (0x1xxx) and verified Q-Menu screens (checking BOTH
     *    03_program VA_UI_STATE and 05_postboot1 VA_OSD_SCREEN_ID, while rejecting any
     *    Main Menu / Setup / Playback screen on either layer). */
    if (vp_is_main_or_setup_screen(ui_state) || vp_is_main_or_setup_screen(pb1_scr)) {
        vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 0u);
        return;
    }
    is_qmenu = (vp_is_qmenu_screen(ui_state) || vp_is_qmenu_screen(pb1_scr));
    is_lv    = ((ui_state == 0u && pb1_scr == 0u) ||
                (ui_state & 0xF000u) == 0x1000u ||
                (pb1_scr  & 0xF000u) == 0x1000u);
    if (!is_lv && !is_qmenu) {
        vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 0u);
        return;
    }

    /* 5. Follow DISP. button in LiveView (verified via 0x066B5248 -> 0x06F15F0C [0x01,0x00,0x0D,0x11]
     *    & 0x066B52F6 level-gauge toggle):
     *      - Official OSD VISIBLE: 0x01 (Mon w/ info), 0x03 (Mon w/ info+level),
     *                              0x0F (VF-style w/ info), 0x10 (VF-style w/ info+level).
     *      - Official OSD HIDDEN:  0x00 / 0x0E (Clean LiveView), 0x0D (Ctrl Panel), 0x11+ (Mon Off).
     *    In Q-Menu, official Q-Menu controls are visible so badge stays shown. */
    if (is_lv && !is_qmenu && (ui_state != 0u || pb1_scr != 0u)) {
        if (lv_disp != 0x01u && lv_disp != 0x03u && lv_disp != 0x0Fu && lv_disp != 0x10u) {
            vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 0u);
            return;
        }
    }

    vp_hud_record(ui_state, pb1_scr, disp_mode, lv_disp, vid_flag, rec_flag, pb1_f0, pb1_f1, pb1_f2, 1u);

    live_qid = vp_read_live_qid();
    desc_va  = vp_lookup_qid_desc(live_qid);

    if (desc_va != 0u) {
        uint32_t    res_cls = vp_rd32_va(desc_va + 8u);
        uint32_t    src_m   = vp_rd32_va(desc_va + 20u);
        uint32_t    is_422  = vp_rd32_va(desc_va + 32u);
        uint32_t    is_10b  = vp_rd32_va(desc_va + 36u);
        uint32_t    dst_m   = 0u;
        const char *tag     = 0;

        if (is_422 == 0u &&
            (res_cls == 5u || res_cls == 6u || res_cls == 8u) &&
            src_m >= 70u) {
            uint32_t scope = (uint32_t)s_4k_scope % SCOPE_COUNT;
            if ((scope == 0u) ||
                (scope == 1u && is_10b == 0u) ||
                (scope == 2u && is_10b != 0u)) {
                dst_m = s_target_bps[(uint32_t)s_4k_target % TARGET_COUNT] / 1000000u;
                if (dst_m < src_m) {
                    if (res_cls == 6u)
                        tag = "C4K LITE ";
                    else if (res_cls == 8u)
                        tag = "4K-A LITE ";
                    else
                        tag = "4K LITE ";
                }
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

        if (!tag)
            return;

        pos = vp_put_str(s_hud_txt, cap, pos, tag);
        pos = vp_put_u32(s_hud_txt, cap, pos, src_m);
        pos = vp_put_str(s_hud_txt, cap, pos, ">");
        pos = vp_put_u32(s_hud_txt, cap, pos, dst_m);
        (void)vp_put_str(s_hud_txt, cap, pos, "M");
    } else {
        /* Fallback when QID table is zeroed (Unicorn test harness). */
        pos = vp_put_str(s_hud_txt, cap, pos, "LITE 4K:");
        pos = vp_put_u32(s_hud_txt, cap, pos,
                         s_target_bps[(uint32_t)s_4k_target % TARGET_COUNT] / 1000000u);
        pos = vp_put_str(s_hud_txt, cap, pos, "M 6K:");
        pos = vp_put_u32(s_hud_txt, cap, pos,
                         s_6k_target_bps[(uint32_t)s_6k_target % TARGET_6K_COUNT] / 1000000u);
        (void)vp_put_str(s_hud_txt, cap, pos, "M");
    }

    sw = (surf_w > 0) ? surf_w : 960;
    sh = (surf_h > 0) ? surf_h : 640;
    tw = s_api->gfx_measure_text(1u, s_hud_txt);
    bw = tw + 18;
    if (bw < 60)
        bw = 60;
    rm = (sw >= 1000) ? 28 : 24;
    x  = sw - bw - rm;
    if (x < 8)
        x = 8;
    /* Shared zero-overlap gap in BOTH LiveView and Q-Menu:
     * On 960x640 LCD: y = 492..518, centered inside the pure black strip between
     * Q-Menu 4x3 tiles (~476..486) and bottom selector box (~525..532), and clear
     * above LiveView exposure/timer strip (~535..640). Scales proportionally on EVF/HDMI. */
    y = (sh * 492) / 640;
    if (y < 68)
        y = 68;
    if (y + 26 > sh - 72)
        y = sh - 98;
    /* Design tokens (UI_UX_DESIGN_SPEC): 1px Lumix Amber border + 78% black pill */
    s_api->gfx_fill_rrect(x, y, bw, 26, 5, 0xF0AD14CCu);
    s_api->gfx_fill_rrect(x + 1, y + 1, bw - 2, 24, 4, 0x000000C8u);
    s_api->gfx_draw_text(x + (bw - tw) / 2, y + 3, 1u, S5_UI_COL_WHITE, s_hud_txt);
}

/* ============================ UI callbacks ================================= */

static int32_t vp_get_i32(void *ctx)
{
    return *(const int32_t *)ctx;
}

static int32_t vp_get_mode(void *ctx)
{
    uint32_t idx = *(const uint32_t *)ctx;
    return (idx < UNLOCK_MODE_COUNT) ? s_mode_on[idx] : 0;
}

static void vp_set_mode(void *ctx, int32_t v)
{
    uint32_t idx = *(const uint32_t *)ctx;
    int32_t  nv  = (v != 0) ? 1 : 0;
    int      interactive;

    if (idx >= UNLOCK_MODE_COUNT)
        return;

    interactive = (s_api && s_api->ui_is_open && s_api->ui_is_open()) ? 1 : 0;

    if (nv == 1 && s_mode_on[idx] == 0 && interactive) {
        if (vp_count_modes_enabled() >= USER_SLOT_MAX) {
            if (s_api && s_api->ui_toast)
                s_api->ui_toast("槽位已满 (15/15)，请先取消其他项", 1800u);
            if (s_api && s_api->ui_invalidate)
                s_api->ui_invalidate();
            return;
        }
    }

    if (nv == 0 && s_mode_on[idx] == 1 && interactive) {
        uint16_t cur_mov = (uint16_t)(vp_rd16_va(VA_QID_MOV) & 0x7FFFu);
        if (cur_mov == k_modes[idx].qid && s_api && s_api->ui_toast)
            s_api->ui_toast("当前档位已取消，请切换视频质量", 1800u);
    }

    s_mode_on[idx] = nv;
    vp_sync_slots();

    if (interactive && s_api && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void vp_set_lite(void *ctx, int32_t v)
{
    int32_t nv = (v != 0) ? 1 : 0;
    (void)ctx;

    if (nv) {
        if (vp_install_lite_hooks() != 0) {
            s_lite_en = 0;
            if (s_api && s_api->ui_toast)
                s_api->ui_toast("码率钩子挂载失败", 1600u);
            vp_sync_hud();
            return;
        }
        s_lite_en = 1;
    } else {
        s_lite_en = 0;
        vp_remove_lite_hooks();
    }
    vp_sync_hud();
}

static void vp_set_rec_limit(void *ctx, int32_t v)
{
    *(int32_t *)ctx = (v != 0) ? 1 : 0;
    vp_check_anchors();
    vp_sync_rec_limit();
}

static void vp_set_4k_target(void *ctx, int32_t v)
{
    if (v < 0) v = 0;
    if (v >= (int32_t)TARGET_COUNT) v = (int32_t)TARGET_COUNT - 1;
    *(int32_t *)ctx = v;
}

static void vp_set_4k_scope(void *ctx, int32_t v)
{
    if (v < 0) v = 0;
    if (v >= (int32_t)SCOPE_COUNT) v = (int32_t)SCOPE_COUNT - 1;
    *(int32_t *)ctx = v;
}

static void vp_set_6k_target(void *ctx, int32_t v)
{
    if (v < 0) v = 0;
    if (v >= (int32_t)TARGET_6K_COUNT) v = (int32_t)TARGET_6K_COUNT - 1;
    *(int32_t *)ctx = v;
}

/* ---- Strictly leaf format_val callbacks (zero nested calls, tiny stack) ---- */

static void vp_fmt_slots(void *ctx, char *buf, uint32_t cap)
{
    uint32_t i;
    uint32_t n = 0u;
    uint32_t p = 0u;
    (void)ctx;
    if (!buf || cap < 9u)
        return;
    for (i = 0u; i < UNLOCK_MODE_COUNT; ++i) {
        if (s_mode_on[i])
            n++;
    }
    if (n > USER_SLOT_MAX)
        n = USER_SLOT_MAX;
    if (n >= 10u)
        buf[p++] = (char)('0' + (n / 10u));
    buf[p++] = (char)('0' + (n % 10u));
    buf[p++] = ' ';
    buf[p++] = '/';
    buf[p++] = ' ';
    buf[p++] = '1';
    buf[p++] = '5';
    buf[p]   = '\0';
}

static void vp_fmt_freq(void *ctx, char *buf, uint32_t cap)
{
    static const char k_ntsc[] = "NTSC 59.94Hz (已匹配)";
    static const char k_pal[]  = "PAL 50Hz (请切NTSC)";
    const char *s;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    s = (*(const volatile uint8_t *)(uintptr_t)VA_SYS_FREQ_FLAG == 0u) ? k_ntsc : k_pal;
    while (s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void vp_fmt_status(void *ctx, char *buf, uint32_t cap)
{
    static const char k_ok_g4[]  = "已生效 ";
    static const char k_ok_mov[] = "已生效(切MOV可见) ";
    static const char k_no[]     = "锚点未匹配";
    const char *s;
    uint32_t pos = 0u;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    if (s_core_anchors_ok) {
        s = s_g4_patched_any ? k_ok_g4 : k_ok_mov;
        while (s[i] && pos + 1u < cap)
            buf[pos++] = s[i++];
        if (pos + 6u < cap) {
            uint8_t u = s_slot_count_used;
            if (u > USER_SLOT_MAX) u = (uint8_t)USER_SLOT_MAX;
            if (u >= 10u)
                buf[pos++] = (char)('0' + (u / 10u));
            buf[pos++] = (char)('0' + (u % 10u));
            buf[pos++] = '/';
            buf[pos++] = '1';
            buf[pos++] = '5';
        }
    } else {
        while (k_no[i] && pos + 1u < cap)
            buf[pos++] = k_no[i++];
    }
    buf[pos] = '\0';
}

static void vp_fmt_4k_target(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    s = s_target_labels[(uint32_t)s_4k_target % TARGET_COUNT];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void vp_fmt_4k_scope(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    s = s_scope_labels[(uint32_t)s_4k_scope % SCOPE_COUNT];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void vp_fmt_6k_target(void *ctx, char *buf, uint32_t cap)
{
    const char *s;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || cap == 0u)
        return;
    s = s_6k_target_labels[(uint32_t)s_6k_target % TARGET_6K_COUNT];
    while (s && s[i] && i + 1u < cap) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

static void vp_fmt_probe_count(void *ctx, char *buf, uint32_t cap)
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
        if (pass == 0u && pos + 3u < cap) {
            buf[pos++] = ' ';
            buf[pos++] = '/';
            buf[pos++] = ' ';
        }
    }
    if (pos < cap)
        buf[pos] = '\0';
}

static void vp_fmt_version(void *ctx, char *buf, uint32_t cap)
{
    static const char k_ver[] = "V2.2.6";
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

/* ============================ actions & log dump =========================== */

static uint32_t vp_build_log(void)
{
    uint32_t pos = 0u;
    uint32_t cap = LOG_BUF_BYTES;
    uint32_t i;

    pos = vp_put_str(s_log, cap, pos, "VPAT V2.2.6 anc=");
    pos = vp_put_u32(s_log, cap, pos, s_anchors_ok);
    pos = vp_put_str(s_log, cap, pos, "/13 slots=");
    pos = vp_put_u32(s_log, cap, pos, s_slot_count_used);
    pos = vp_put_str(s_log, cap, pos, "/15 lim=");
    pos = vp_put_u32(s_log, cap, pos, (uint32_t)s_rec_limit_active);
    pos = vp_put_str(s_log, cap, pos, " lite=");
    pos = vp_put_u32(s_log, cap, pos, (uint32_t)s_lite_en);
    pos = vp_put_str(s_log, cap, pos, " dm=");
    pos = vp_put_u32(s_log, cap, pos, (uint32_t)vp_rd8_va(VA_LV_DISP_MODE));
    pos = vp_put_str(s_log, cap, pos, " ui=");
    pos = vp_put_hex32(s_log, cap, pos, (uint32_t)vp_rd16_va(VA_UI_STATE));
    pos = vp_put_str(s_log, cap, pos, " nui=");
    pos = vp_put_hex32(s_log, cap, pos, (uint32_t)s_last_non_lv_ui);
    pos = vp_put_str(s_log, cap, pos, " disp=");
    pos = vp_put_u32(s_log, cap, pos, (uint32_t)s_last_lv_disp);
    pos = vp_put_str(s_log, cap, pos, " vid=");
    pos = vp_put_u32(s_log, cap, pos, (uint32_t)s_last_vid_flag);
    pos = vp_put_str(s_log, cap, pos, " qid=");
    pos = vp_put_hex32(s_log, cap, pos, (uint32_t)vp_read_live_qid());
    pos = vp_put_str(s_log, cap, pos, " hits=");
    pos = vp_put_u32(s_log, cap, pos, s_overlay_hits);
    pos = vp_put_str(s_log, cap, pos, "/");
    pos = vp_put_u32(s_log, cap, pos, s_rc12_hits);
    pos = vp_put_str(s_log, cap, pos, "/");
    pos = vp_put_u32(s_log, cap, pos, s_rc74c_hits);
    pos = vp_put_str(s_log, cap, pos, "\nmenu:");
    for (i = 0u; i < PHYS_SLOT_COUNT; ++i) {
        pos = vp_put_str(s_log, cap, pos, " ");
        pos = vp_put_hex32(s_log, cap, pos, (uint32_t)s_phys_cur_qid[i]);
    }
    pos = vp_put_str(s_log, cap, pos, "\nhud:");
    {
        uint32_t cnt = (s_hud_hist_n < HUD_HIST_MAX) ? s_hud_hist_n : HUD_HIST_MAX;
        uint32_t st  = (s_hud_hist_n > HUD_HIST_MAX) ? (s_hud_hist_n - HUD_HIST_MAX) : 0u;
        for (i = 0u; i < cnt; ++i) {
            const VpHudSnap *hs = &s_hud_hist[(st + i) % HUD_HIST_MAX];
            pos = vp_put_str(s_log, cap, pos, "\n  ui=");
            pos = vp_put_hex32(s_log, cap, pos, (uint32_t)hs->ui);
            pos = vp_put_str(s_log, cap, pos, " p=");
            pos = vp_put_hex32(s_log, cap, pos, (uint32_t)hs->pb1_scr);
            pos = vp_put_str(s_log, cap, pos, " f=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->f0);
            pos = vp_put_str(s_log, cap, pos, ",");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->f1);
            pos = vp_put_str(s_log, cap, pos, ",");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->f2);
            pos = vp_put_str(s_log, cap, pos, " d=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->lv_disp);
            pos = vp_put_str(s_log, cap, pos, " v=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->vid);
            pos = vp_put_str(s_log, cap, pos, " r=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->rec);
            pos = vp_put_str(s_log, cap, pos, " dm=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->dm);
            pos = vp_put_str(s_log, cap, pos, " dr=");
            pos = vp_put_u32(s_log, cap, pos, (uint32_t)hs->drew);
        }
    }
    pos = vp_put_str(s_log, cap, pos, "\n");

    for (i = 0u; i < s_probe_n; ++i) {
        const VpProbeRec *r = &s_probe_rec[i];
        pos = vp_put_hex32(s_log, cap, pos, r->profile_id);
        pos = vp_put_str(s_log, cap, pos, " ");
        pos = vp_put_u32(s_log, cap, pos, r->bps);
        pos = vp_put_str(s_log, cap, pos, " ");
        pos = vp_put_u32(s_log, cap, pos, r->ave_bps);
        pos = vp_put_str(s_log, cap, pos, " ");
        pos = vp_put_u32(s_log, cap, pos, r->width);
        pos = vp_put_str(s_log, cap, pos, "x");
        pos = vp_put_u32(s_log, cap, pos, r->height);
        pos = vp_put_str(s_log, cap, pos, " x");
        pos = vp_put_u32(s_log, cap, pos, r->hits);
        pos = vp_put_str(s_log, cap, pos, "\n");
    }
    return pos;
}

static void vp_act_reset_defaults(void *ctx)
{
    uint32_t i;
    (void)ctx;

    for (i = 0u; i < UNLOCK_MODE_COUNT; ++i)
        s_mode_on[i] = (int32_t)k_modes[i].default_on;
    s_rec_limit = 1;
    vp_sync_slots();

    /* Mark KV dirty so closing Luminol menu persists the reset toggles to SD. */
    if (s_api && s_api->kv_open_self && s_api->kv_set_i32) {
        S5KvHandle kv = s_api->kv_open_self();
        if (kv >= 0)
            (void)s_api->kv_set_i32(kv, "rst", 1);
    }
    if (s_api) {
        if (s_api->ui_invalidate)
            s_api->ui_invalidate();
        if (s_api->ui_toast)
            s_api->ui_toast("已恢复 Luminol 默认槽位 (14/15)", 1800u);
    }
}

static void vp_act_reapply(void *ctx)
{
    (void)ctx;
    vp_sync_slots();
    if (s_api) {
        if (s_api->ui_invalidate)
            s_api->ui_invalidate();
        if (s_api->ui_toast) {
            if (s_core_anchors_ok && s_g4_patched_any)
                s_api->ui_toast("已重新应用并排序 15 槽位", 1600u);
            else if (s_core_anchors_ok)
                s_api->ui_toast("核心已生效，请切NTSC+MOV", 1800u);
            else
                s_api->ui_toast("固件锚点未匹配，未写入", 1800u);
        }
    }
}

static void vp_act_dump(void *ctx)
{
    uint32_t len;
    int      rc;
    (void)ctx;
    if (!s_api)
        return;
    len = vp_build_log();
    if (len == 0u)
        return;
    rc = s_api->file_write_all("A:\\VPAT.LOG", s_log, len);
    if (rc != 0)
        rc = s_api->file_write_all("B:\\VPAT.LOG", s_log, len);
    if (s_api->ui_toast)
        s_api->ui_toast((rc == 0) ? "VPAT.LOG 已写入" : "写日志失败", 1500u);
}

static void vp_act_clear(void *ctx)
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
    if (s_api && s_api->ui_toast)
        s_api->ui_toast("探针已清空", 1200u);
}

/* ============================ UI registration ============================== */

static void vp_init_item(S5UiItemSpec *it, uint16_t id)
{
    it->plugin_fourcc = FOURCC_VPAT;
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

static void vp_init_slot_info(S5UiItemSpec *it, uint16_t id)
{
    vp_init_item(it, id);
    it->kind       = (uint8_t)S5_UI_INFO;
    it->flags      = (uint8_t)S5_UI_FLAG_LIVE;
    it->refresh_ms = 500u;
    it->label      = "已用解锁槽位";
    it->format_val = vp_fmt_slots;
}

static void vp_init_mode_item(S5UiItemSpec *it, uint16_t item_id, uint32_t mode_idx)
{
    vp_init_item(it, item_id);
    it->kind    = (uint8_t)S5_UI_TOGGLE;
    it->flags   = (uint8_t)(S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON);
    it->label   = k_modes[mode_idx].label;
    it->ctx     = &s_mode_idx_ctx[mode_idx];
    it->get_val = vp_get_mode;
    it->set_val = vp_set_mode;
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api)
{
    S5UiHandle l1;
    S5UiHandle l2_lite;
    S5UiHandle l2_og;
    S5UiHandle l2_alli;
    S5UiHandle l2_hfr;
    S5UiHandle l2_4ka;
    S5UiHandle l2_stock;
    S5UiHandle l2_diag;
    static S5UiItemSpec lite_items[6];
    static S5UiItemSpec og_items[7];
    static S5UiItemSpec alli_items[7];
    static S5UiItemSpec hfr_items[5];
    static S5UiItemSpec m4ka_items[5];
    static S5UiItemSpec stock_items[7];
    static S5UiItemSpec diag_items[7];
    uint32_t i;

    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    if (api->struct_size < sizeof(S5CoreApi))
        return -1;
    s_api = api;

    /* Initialize default mode selections (LumiMod/Luminol default 14/15). */
    for (i = 0u; i < UNLOCK_MODE_COUNT; ++i) {
        s_mode_on[i]          = (int32_t)k_modes[i].default_on;
        s_mode_idx_ctx[i]     = i;
        s_mode_fmt_patched[i] = 0u;
    }
    for (i = 0u; i < PHYS_SLOT_COUNT; ++i)
        s_phys_cur_qid[i] = k_phys_slots[i].stock_qid;

    /* 1) Register DevLink hot-unload / Core shutdown deinit + fallback dram_sleep hook. */
    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) &&
        api->register_deinit) {
        (void)api->register_deinit(vp_on_deinit);
    }
    if (api->hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)vp_hook_power_off,
                         &s_id_pwr, (void **)&s_next_pwr) != S5_HOOK_OK)
        return -2;

    /* 2) Apply default sorted slots immediately (overridden by persisted cfg if saved). */
    vp_sync_slots();

    /* 3) Register unified L1 "视频增强" with 7 short L2 tabs (zero rail scrolling). */
    l1 = api->ui_add_l1_tab("视频增强", FOURCC_VPAT);
    if (l1 >= 0) {
        l2_lite  = api->ui_add_l2_tab(l1, "低码率");
        l2_og    = api->ui_add_l2_tab(l1, "高分OG");
        l2_alli  = api->ui_add_l2_tab(l1, "ALL-I");
        l2_hfr   = api->ui_add_l2_tab(l1, "升格档");
        l2_4ka   = api->ui_add_l2_tab(l1, "4K-A");
        l2_stock = api->ui_add_l2_tab(l1, "原厂档");
        l2_diag  = api->ui_add_l2_tab(l1, "状态页");

        /* Page 1: 低码率 (6 rows) */
        if (l2_lite >= 0) {
            vp_init_item(&lite_items[0], 1u);
            lite_items[0].kind    = (uint8_t)S5_UI_TOGGLE;
            lite_items[0].flags   = (uint8_t)(S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON);
            lite_items[0].label   = "启用低码率 (Lite)";
            lite_items[0].ctx     = &s_lite_en;
            lite_items[0].get_val = vp_get_i32;
            lite_items[0].set_val = vp_set_lite;

            vp_init_item(&lite_items[1], 2u);
            lite_items[1].kind        = (uint8_t)S5_UI_ENUM;
            lite_items[1].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
            lite_items[1].label       = "4K 目标码率";
            lite_items[1].enum_labels = s_target_labels;
            lite_items[1].enum_count  = (uint8_t)TARGET_COUNT;
            lite_items[1].ctx         = &s_4k_target;
            lite_items[1].get_val     = vp_get_i32;
            lite_items[1].set_val     = vp_set_4k_target;
            lite_items[1].format_val  = vp_fmt_4k_target;

            vp_init_item(&lite_items[2], 3u);
            lite_items[2].kind        = (uint8_t)S5_UI_ENUM;
            lite_items[2].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
            lite_items[2].label       = "4K 生效范围";
            lite_items[2].enum_labels = s_scope_labels;
            lite_items[2].enum_count  = (uint8_t)SCOPE_COUNT;
            lite_items[2].ctx         = &s_4k_scope;
            lite_items[2].get_val     = vp_get_i32;
            lite_items[2].set_val     = vp_set_4k_scope;
            lite_items[2].format_val  = vp_fmt_4k_scope;

            vp_init_item(&lite_items[3], 4u);
            lite_items[3].kind        = (uint8_t)S5_UI_ENUM;
            lite_items[3].flags       = (uint8_t)S5_UI_FLAG_PERSIST;
            lite_items[3].label       = "5K/6K 目标码率";
            lite_items[3].enum_labels = s_6k_target_labels;
            lite_items[3].enum_count  = (uint8_t)TARGET_6K_COUNT;
            lite_items[3].ctx         = &s_6k_target;
            lite_items[3].get_val     = vp_get_i32;
            lite_items[3].set_val     = vp_set_6k_target;
            lite_items[3].format_val  = vp_fmt_6k_target;

            vp_init_slot_info(&lite_items[4], 5u);

            vp_init_item(&lite_items[5], 6u);
            lite_items[5].kind       = (uint8_t)S5_UI_INFO;
            lite_items[5].flags      = (uint8_t)S5_UI_FLAG_LIVE;
            lite_items[5].refresh_ms = 500u;
            lite_items[5].label      = "当前系统频率";
            lite_items[5].format_val = vp_fmt_freq;

            for (i = 0u; i < 6u; ++i)
                (void)api->ui_register_item(l2_lite, &lite_items[i]);
        }

        /* Page 2: 高分OG (7 rows) */
        if (l2_og >= 0) {
            vp_init_slot_info(&og_items[0], 7u);

            vp_init_item(&og_items[1], 8u);
            og_items[1].kind    = (uint8_t)S5_UI_TOGGLE;
            og_items[1].flags   = (uint8_t)(S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON);
            og_items[1].label   = "解除录制时长限制";
            og_items[1].ctx     = &s_rec_limit;
            og_items[1].get_val = vp_get_i32;
            og_items[1].set_val = vp_set_rec_limit;

            for (i = 0u; i < 5u; ++i) {
                uint32_t m = k_pg_og_modes[i];
                vp_init_mode_item(&og_items[2u + i], (uint16_t)(100u + m), m);
            }
            for (i = 0u; i < 7u; ++i)
                (void)api->ui_register_item(l2_og, &og_items[i]);
        }

        /* Page 3: ALL-I (7 rows: slot counter + 6 verified 400M ALL-I) */
        if (l2_alli >= 0) {
            vp_init_slot_info(&alli_items[0], 9u);
            for (i = 0u; i < 6u; ++i) {
                uint32_t m = k_pg_alli_modes[i];
                vp_init_mode_item(&alli_items[1u + i], (uint16_t)(100u + m), m);
            }
            for (i = 0u; i < 7u; ++i)
                (void)api->ui_register_item(l2_alli, &alli_items[i]);
        }

        /* Page 4: 升格档 (5 rows: slot counter + 4 experimental HFR/48p/FHD200M) */
        if (l2_hfr >= 0) {
            vp_init_slot_info(&hfr_items[0], 10u);
            for (i = 0u; i < 4u; ++i) {
                uint32_t m = k_pg_hfr_modes[i];
                vp_init_mode_item(&hfr_items[1u + i], (uint16_t)(100u + m), m);
            }
            for (i = 0u; i < 5u; ++i)
                (void)api->ui_register_item(l2_hfr, &hfr_items[i]);
        }

        /* Page 5: 4K-A (5 rows: slot counter + 4 experimental 4K-A modes) */
        if (l2_4ka >= 0) {
            vp_init_slot_info(&m4ka_items[0], 11u);
            for (i = 0u; i < 4u; ++i) {
                uint32_t m = k_pg_4ka_modes[i];
                vp_init_mode_item(&m4ka_items[1u + i], (uint16_t)(100u + m), m);
            }
            for (i = 0u; i < 5u; ++i)
                (void)api->ui_register_item(l2_4ka, &m4ka_items[i]);
        }

        /* Page 6: 原厂档 (7 rows: slot counter + 6 replaceable stock 10-bit modes) */
        if (l2_stock >= 0) {
            vp_init_slot_info(&stock_items[0], 12u);
            for (i = 0u; i < 6u; ++i) {
                uint32_t m = k_pg_stock_modes[i];
                vp_init_mode_item(&stock_items[1u + i], (uint16_t)(100u + m), m);
            }
            for (i = 0u; i < 7u; ++i)
                (void)api->ui_register_item(l2_stock, &stock_items[i]);
        }

        /* Page 7: 状态页 (7 rows) */
        if (l2_diag >= 0) {
            vp_init_item(&diag_items[0], 13u);
            diag_items[0].kind       = (uint8_t)S5_UI_INFO;
            diag_items[0].flags      = (uint8_t)S5_UI_FLAG_LIVE;
            diag_items[0].refresh_ms = 500u;
            diag_items[0].label      = "解锁补丁状态";
            diag_items[0].format_val = vp_fmt_status;

            vp_init_item(&diag_items[1], 14u);
            diag_items[1].kind      = (uint8_t)S5_UI_ACTION;
            diag_items[1].label     = "恢复默认槽位";
            diag_items[1].on_action = vp_act_reset_defaults;

            vp_init_item(&diag_items[2], 15u);
            diag_items[2].kind      = (uint8_t)S5_UI_ACTION;
            diag_items[2].label     = "重新应用槽位";
            diag_items[2].on_action = vp_act_reapply;

            vp_init_item(&diag_items[3], 16u);
            diag_items[3].kind      = (uint8_t)S5_UI_ACTION;
            diag_items[3].label     = "写入 VPAT.LOG";
            diag_items[3].on_action = vp_act_dump;

            vp_init_item(&diag_items[4], 17u);
            diag_items[4].kind      = (uint8_t)S5_UI_ACTION;
            diag_items[4].label     = "清空探针数据";
            diag_items[4].on_action = vp_act_clear;

            vp_init_item(&diag_items[5], 18u);
            diag_items[5].kind       = (uint8_t)S5_UI_INFO;
            diag_items[5].label      = "探针 / 覆盖次数";
            diag_items[5].format_val = vp_fmt_probe_count;

            vp_init_item(&diag_items[6], 19u);
            diag_items[6].kind       = (uint8_t)S5_UI_INFO;
            diag_items[6].label      = "插件版本";
            diag_items[6].format_val = vp_fmt_version;

            for (i = 0u; i < 7u; ++i)
                (void)api->ui_register_item(l2_diag, &diag_items[i]);
        }
    }

    /* 4) LiveView + Q-Menu bottom-right zero-overlap HUD badge (hidden while Lite is OFF). */
    {
        static const S5UiHudSpec hud_spec = {
            FOURCC_VPAT, "低码率状态", 250u, 0u, 0,
            vp_hud_render, 0,
        };
        s_id_hud = api->ui_register_hud(&hud_spec);
        vp_sync_hud();
    }

    s_rcp_slot_idx   = 0u;
    s_rc12_slot_idx  = 0u;
    s_rc74c_slot_idx = 0u;

    api->trace_push('V');
    api->log_str("[v_patch] V2.2.6 ready (15-slot sorted + TileQMenu 0x70C4-C7/D5-D8 + DISP)\n");
    return 0;
}
