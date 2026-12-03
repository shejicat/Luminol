/* Luminol Plugin Store - camera-side store UI (lstore.s5p)
 *
 * Strict FAT32 8.3: lstore.c -> lstore.s5p
 *
 * WHY THE DOWNLOAD RUNS ON THE PC
 * ------------------------------
 * registry/s5_v29.json exposes 73 verified firmware symbols and NOT ONE network primitive
 * (no socket/HTTP/TLS), and the USB service mode (04DA:2370) only carries EEPROM/RAM/NAND
 * service frames -- never file payloads.  The DC-S5 body cannot download anything by itself.
 * The online part therefore runs on the PC (tools/lstore.py): it fetches the catalog,
 * downloads and verifies the .s5p package and stages it into A:\PKGS\.
 *
 * This plugin is the in-camera half of the store:
 *   - Category browse : L1 "插件商店" -> L2 "分类" -> category page -> plugin detail page
 *   - Plugin details  : name/version, package file, arena footprint, description, tags, state
 *   - Conflict detect : 3-segment arena Best-Fit simulation + declared exclusions
 *                       + missing packages + plugin count limit
 *   - Install/uninstall:
 *         install  = A:\PKGS\<file> -> A:\MODS\<file> + append to LIST.TXT
 *                    (backup LIST.BAK + read-back verify + rollback on mismatch)
 *         uninstall= remove the row from LIST.TXT (keeps the .s5p; PC side has --purge)
 *
 * CARD LAYOUT (all strict 8.3)
 *   A:\PKGS\CATALOG.TXT   flat catalog written by `lstore.py export --target G:\`
 *   A:\PKGS\<stem>.s5p    staged packages downloaded by `lstore.py install`
 *   A:\MODS\LIST.TXT      explicit plugin load list (order = init = hook chain = UI order)
 *   A:\MODS\LIST.BAK      backup written before every LIST.TXT rewrite
 *   A:\MODS\<stem>.s5p    installed plugins
 *
 * CATALOG.TXT FORMAT (one record per line, '|' separated, written by tools/lstore.py)
 *   LUMINOL-STORE 1
 *   CORE abi=2 arena=1298432 max=16
 *   CAT|<catid>|<category name>
 *   PKG|<id>|<file>|<catid>|<name>|<version>|<size>|<sha256>|<crc32>|<abi>|<payload>|<bss>|<relocs>
 *   DESC|<id>|<description>
 *   TAGS|<id>|<tag1,tag2>
 *   CONF|<id>|<conflicting plugin id>
 *   AFTER|<id>|<suggested anchor plugin id>
 *
 * RED LINES HONOURED HERE (docs/LOCAL_PLUGIN_DEV_GUIDE.md)
 *   #1  power-off cleanup hook installed FIRST in s5_plugin_init; no SD I/O inside it
 *   #2  never writes 0x0F000000..0x0F9FFFFF nor any of the 49 protected ranges
 *   #4  strict 8.3 paths only
 *   #5  SD I/O happens ONLY inside explicit user-triggered menu actions or at boot/refresh
 *       (never inside a render/format callback -- all sizes are cached at refresh time)
 *   #6  single-threaded: every UI call happens on the Core 0 UI thread
 *   Zero-FPU (integer only), no libc, no heap, static buffers only, stack <= 1024 B
 */
#include "s5_plugin_abi.h"

#define FOURCC_LSTR             0x5254534Cu /* "LSTR" */
#define VA_POWER_OFF_DRAM_SLEEP 0x0644F9BEu

#define MAX_PKG     12u
#define MAX_CAT      6u
#define MAX_CONFL    4u
#define MAX_ENABLED 16u

#define CATBUF_SIZE  3072u
#define LISTBUF_SIZE 1536u
#define NEWBUF_SIZE  2048u
#define XFER_SIZE   65536u   /* largest staged package we can copy in one shot */

#define PATH_CATALOG  "A:\\PKGS\\CATALOG.TXT"
#define PATH_LIST     "A:\\MODS\\LIST.TXT"
#define PATH_LIST_BAK "A:\\MODS\\LIST.BAK"
#define PATH_PKG_DIR  "A:\\PKGS\\"
#define PATH_MOD_DIR  "A:\\MODS\\"
#define PATH_SERVER   "A:\\PKGS\\SERVER.TXT"

typedef void (*pwr_off_fn)(void);

/* ============================================================================
 * Static state (.bss)
 * ============================================================================ */
typedef struct {
    char     id[12];
    char     file[12];
    char     cat[10];
    char     name[40];
    char     ver[10];
    char     desc[96];
    char     tags[48];
    char     anchor[12];
    char     conflict[MAX_CONFL][12];
    uint32_t size;
    uint32_t crc32;
    uint32_t abi;
    uint32_t payload;
    uint32_t bss;
    uint32_t relocs;
    uint8_t  has_desc;
    uint8_t  has_tags;
    uint8_t  has_anchor;
    uint8_t  conflict_cnt;
} LsPkg;

typedef struct {
    char id[10];
    char name[24];
} LsCat;

static const S5CoreApi *s_api      = 0;
static pwr_off_fn       s_next_pwr = 0;
static S5HookId         s_id_pwr   = S5_HOOK_INVALID_ID;

static LsPkg    s_pkgs[MAX_PKG];
static uint32_t s_pkg_cnt;
static LsCat    s_cats[MAX_CAT];
static uint32_t s_cat_cnt;

static char     s_enabled[MAX_ENABLED][12];
static uint32_t s_enabled_size[MAX_ENABLED];   /* arena commit bytes (payload+bss) */
static uint32_t s_enabled_peak[MAX_ENABLED];   /* arena peak bytes (payload+relocs*4) */
static uint8_t  s_enabled_ok[MAX_ENABLED];     /* 0 = package file missing on the card */
static uint32_t s_enabled_cnt;

static char s_catbuf[CATBUF_SIZE];
static char s_server[96];        /* store server base URL, written by the PC (A:\\PKGS\\SERVER.TXT) */
static char s_listraw[LISTBUF_SIZE];      /* working copy used by the parser */
static uint32_t s_listraw_len;
static char s_listpristine[LISTBUF_SIZE]; /* untouched copy taken BEFORE any write */
static uint32_t s_listpristine_len;
static char s_listbuf[LISTBUF_SIZE];      /* scratch for read-back verification */
static char s_newbuf[NEWBUF_SIZE];
static char s_xfer[XFER_SIZE];
static char s_hdr[32];
static char s_path[40];
static char s_toast[64];

static uint32_t s_catalog_ok;
static uint32_t s_arena_used;
static uint32_t s_arena_free;
static uint32_t s_conflict_cnt;
static char     s_conflict_note[48];

static S5UiItemSpec s_specs[176];

/* ============================================================================
 * Freestanding helpers (no libc)
 * ============================================================================ */
static uint32_t ls_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static void ls_strcpy(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0u;
    if (!cap) return;
    if (!src) { dst[0] = '\0'; return; }
    while (src[i] && (i + 1u) < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void ls_strcat(char *dst, const char *src, uint32_t cap) {
    uint32_t d = ls_strlen(dst);
    uint32_t i = 0u;
    if (!cap || (d + 1u) >= cap) return;
    if (!src) return;
    while (src[i] && (d + i + 1u) < cap) { dst[d + i] = src[i]; i++; }
    dst[d + i] = '\0';
}

static int ls_streq(const char *a, const char *b) {
    uint32_t i = 0u;
    if (!a || !b) return 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return (a[i] == b[i]) ? 1 : 0;
}

static int ls_has_suffix(const char *s, const char *suffix) {
    uint32_t ls = ls_strlen(s);
    uint32_t lx = ls_strlen(suffix);
    if (lx > ls) return 0;
    return ls_streq(s + (ls - lx), suffix);
}

/* Compare the first n bytes of a against b. */
static uint32_t ls_prefix_eq(const char *a, const char *b, uint32_t n) {
    uint32_t i;
    for (i = 0u; i < n; i++) {
        if (!a[i] || a[i] != b[i]) return 0u;
    }
    return 1u;
}

/* Append a decimal number to a bounded buffer and NUL-terminate it.
 * The terminator matters: callers append more text with ls_strcat(), which uses strlen(). */
static void ls_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    while (v > 0u && n < 10u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && (*pos + 1u) < cap) { dst[(*pos)++] = tmp[--n]; }
    if (*pos < cap) dst[*pos] = '\0';
}

static uint32_t ls_hexval(char c) {
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint32_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint32_t)(c - 'A' + 10);
    return 0xFFFFFFFFu;
}

static uint32_t ls_parse_u32(const char *s) {
    uint32_t v = 0u;
    uint32_t i = 0u;
    if (!s) return 0u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        for (i = 2u; s[i]; i++) {
            uint32_t h = ls_hexval(s[i]);
            if (h == 0xFFFFFFFFu) break;
            v = (v << 4) | h;
        }
        return v;
    }
    while (s[i] >= '0' && s[i] <= '9') { v = v * 10u + (uint32_t)(s[i] - '0'); i++; }
    return v;
}

/* Append a C string to a bounded buffer at *pos. */
static void ls_put(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    uint32_t i = 0u;
    if (!s) return;
    while (s[i] && (*pos + 1u) < cap) { buf[(*pos)++] = s[i]; i++; }
}

/* Copy field `idx` (0-based) of a '|' separated record into dst (bounded).
 * The record is NOT modified.  Returns 1 when the field exists. */
static uint32_t ls_field(const char *rec, uint32_t idx, char *dst, uint32_t cap) {
    uint32_t cur = 0u;
    uint32_t i = 0u;
    uint32_t n = 0u;
    if (!dst || !cap) return 0u;
    dst[0] = '\0';
    if (!rec) return 0u;
    while (cur < idx) {
        while (rec[i] && rec[i] != '|') i++;
        if (!rec[i]) return 0u;
        i++;
        cur++;
    }
    while (rec[i] && rec[i] != '|' && (n + 1u) < cap) { dst[n++] = rec[i]; i++; }
    dst[n] = '\0';
    return 1u;
}

/* Number of '|' separated fields in a record. */
static uint32_t ls_field_count(const char *rec) {
    uint32_t n = 1u;
    uint32_t i = 0u;
    if (!rec) return 0u;
    while (rec[i]) {
        if (rec[i] == '|') n++;
        i++;
    }
    return n;
}

/* Trim trailing CR / space / tab in place; returns the new length. */
static uint32_t ls_rtrim(char *s) {
    uint32_t n = ls_strlen(s);
    while (n > 0u && (s[n - 1u] == '\r' || s[n - 1u] == ' ' || s[n - 1u] == '\t')) {
        s[--n] = '\0';
    }
    return n;
}

/* Copy the next line out of a raw buffer WITHOUT modifying the raw buffer.
 * Returns 0 when there is no further line. */
static uint32_t ls_next_line(const char *raw, uint32_t len, uint32_t *pos,
                             char *out, uint32_t cap) {
    uint32_t i = *pos;
    uint32_t n = 0u;
    if (!raw || !out || !cap) return 0u;
    out[0] = '\0';
    if (i >= len) return 0u;
    while (i < len && raw[i] != '\n' && (n + 1u) < cap) { out[n++] = raw[i++]; }
    while (i < len && raw[i] != '\n') i++;   /* skip the rest of an over-long line */
    if (i < len) i++;                          /* step over the '\n' */
    out[n] = '\0';
    *pos = i;
    return 1u;
}

/* ============================================================================
 * S5P1 header helpers
 * ============================================================================ */
static uint32_t ls_rd32(const uint8_t *h) {
    return (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
}

static uint32_t ls_read_header(const char *path, uint32_t *out_peak, uint32_t *out_commit,
                               uint32_t *out_crc) {
    uint32_t got = 0u;
    const uint8_t *h = (const uint8_t *)s_hdr;
    uint32_t magic, psize, bss, rcnt, crc;

    if (!s_api) return 0u;
    if (s_api->file_read_all(path, s_hdr, 32u, &got) != 0) return 0u;
    if (got < 32u) return 0u;
    magic = ls_rd32(&h[0]);
    if (magic != S5_PLUGIN_HDR_MAGIC) return 0u;
    psize = ls_rd32(&h[12]);
    bss   = ls_rd32(&h[16]);
    rcnt  = ls_rd32(&h[20]);
    crc   = ls_rd32(&h[24]);
    if (out_peak)   *out_peak   = psize + rcnt * 4u;
    if (out_commit) *out_commit = psize + bss;
    if (out_crc)    *out_crc    = crc;
    return 1u;
}

/* ============================================================================
 * Catalog parsing (A:\PKGS\CATALOG.TXT) -- non destructive field extraction
 * ============================================================================ */
static LsPkg *ls_find_pkg(const char *id) {
    uint32_t i;
    for (i = 0u; i < s_pkg_cnt; i++) {
        if (ls_streq(s_pkgs[i].id, id)) return &s_pkgs[i];
    }
    return 0;
}

static uint32_t ls_pkg_in_cat(uint32_t pkg_idx, uint32_t cat_idx) {
    if (pkg_idx >= s_pkg_cnt || cat_idx >= s_cat_cnt) return 0u;
    return ls_streq(s_pkgs[pkg_idx].cat, s_cats[cat_idx].id) ? 1u : 0u;
}

/* Parse the flat catalog format.  Used for the copy on the card AND for a catalog that was
 * downloaded from the store server, so both paths behave identically. */
static uint32_t ls_parse_catalog(const char *text, uint32_t len) {
    uint32_t pos = 0u;
    uint32_t count = 0u;

    s_pkg_cnt = 0u;
    s_cat_cnt = 0u;

    while (pos < len) {
        char line[192];
        char fld[48];
        uint32_t end = pos;
        while (end < len && text[end] != '\n') end++;
        {
            uint32_t n = end - pos;
            if (n >= sizeof(line)) n = sizeof(line) - 1u;
            {
                uint32_t i;
                for (i = 0u; i < n; i++) line[i] = text[pos + i];
                line[n] = '\0';
            }
        }
        pos = (end < len) ? end + 1u : len;
        (void)ls_rtrim(line);
        if (!line[0]) continue;

        if (ls_prefix_eq(line, "CAT|", 4u)) {
            if (s_cat_cnt < MAX_CAT && ls_field(line, 1u, fld, sizeof(fld)) && fld[0]) {
                ls_strcpy(s_cats[s_cat_cnt].id, fld, sizeof(s_cats[0].id));
                if (ls_field(line, 2u, fld, sizeof(fld)))
                    ls_strcpy(s_cats[s_cat_cnt].name, fld, sizeof(s_cats[0].name));
                s_cat_cnt++;
            }
        } else if (ls_prefix_eq(line, "PKG|", 4u)) {
            if (s_pkg_cnt < MAX_PKG && ls_field_count(line) >= 13u) {
                LsPkg *k = &s_pkgs[s_pkg_cnt];
                if (ls_field(line, 1u, k->id, sizeof(k->id)) &&
                    ls_field(line, 2u, k->file, sizeof(k->file)) &&
                    ls_field(line, 3u, k->cat, sizeof(k->cat)) &&
                    ls_field(line, 4u, k->name, sizeof(k->name)) &&
                    ls_field(line, 5u, k->ver, sizeof(k->ver))) {
                    if (ls_field(line, 6u, fld, sizeof(fld)))   k->size = ls_parse_u32(fld);
                    if (ls_field(line, 8u, fld, sizeof(fld)))   k->crc32 = ls_parse_u32(fld);
                    if (ls_field(line, 9u, fld, sizeof(fld)))   k->abi = ls_parse_u32(fld);
                    if (ls_field(line, 10u, fld, sizeof(fld)))  k->payload = ls_parse_u32(fld);
                    if (ls_field(line, 11u, fld, sizeof(fld)))  k->bss = ls_parse_u32(fld);
                    if (ls_field(line, 12u, fld, sizeof(fld)))  k->relocs = ls_parse_u32(fld);
                    s_pkg_cnt++;
                    count++;
                }
            }
        } else if (ls_prefix_eq(line, "DESC|", 5u)) {
            if (ls_field(line, 1u, fld, sizeof(fld)) && fld[0]) {
                LsPkg *k = ls_find_pkg(fld);
                if (k && ls_field(line, 2u, k->desc, sizeof(k->desc)))
                    k->has_desc = 1u;
            }
        } else if (ls_prefix_eq(line, "TAGS|", 5u)) {
            if (ls_field(line, 1u, fld, sizeof(fld)) && fld[0]) {
                LsPkg *k = ls_find_pkg(fld);
                if (k && ls_field(line, 2u, k->tags, sizeof(k->tags)))
                    k->has_tags = 1u;
            }
        } else if (ls_prefix_eq(line, "CONF|", 5u)) {
            if (ls_field(line, 1u, fld, sizeof(fld)) && fld[0]) {
                LsPkg *k = ls_find_pkg(fld);
                if (k && k->conflict_cnt < MAX_CONFL && ls_field(line, 2u, fld, sizeof(fld))) {
                    ls_strcpy(k->conflict[k->conflict_cnt], fld, sizeof(k->conflict[0]));
                    k->conflict_cnt++;
                }
            }
        } else if (ls_prefix_eq(line, "AFTER|", 6u)) {
            if (ls_field(line, 1u, fld, sizeof(fld)) && fld[0]) {
                LsPkg *k = ls_find_pkg(fld);
                if (k && ls_field(line, 2u, k->anchor, sizeof(k->anchor)))
                    k->has_anchor = 1u;
            }
        }
    }
    return count;
}

static uint32_t ls_refresh_catalog(void) {
    uint32_t got = 0u;

    s_catalog_ok = 0u;
    s_catbuf[0] = '\0';

    if (!s_api) return 0u;
    if (s_api->file_read_all(PATH_CATALOG, s_catbuf, CATBUF_SIZE - 1u, &got) != 0) {
        s_catbuf[0] = '\0';
        return 0u;
    }
    if (got > CATBUF_SIZE - 1u) got = CATBUF_SIZE - 1u;
    s_catbuf[got] = '\0';
    s_catalog_ok = 1u;
    return ls_parse_catalog(s_catbuf, got);
}

/* Read the store server address written by the PC client (A:\\PKGS\\SERVER.TXT). */
static void ls_load_server(void) {
    uint32_t got = 0u;
    s_server[0] = '\0';
    if (!s_api) return;
    if (s_api->file_read_all(PATH_SERVER, s_server, sizeof(s_server) - 1u, &got) != 0) {
        s_server[0] = '\0';
        return;
    }
    if (got > sizeof(s_server) - 1u) got = sizeof(s_server) - 1u;
    s_server[got] = '\0';
    (void)ls_rtrim(s_server);
}

/* ============================================================================
 * LIST.TXT state (+ cached arena footprints: NO SD I/O in render callbacks)
 * ============================================================================ */
/* Capture the CURRENT LIST.TXT into the pristine copy (used for the rebuild, the backup file
 * and the rollback).  Must be called BEFORE any write to LIST.TXT. */
static uint32_t ls_capture_pristine(void) {
    uint32_t got = 0u;
    s_listpristine_len = 0u;
    s_listpristine[0] = '\0';
    if (!s_api) return 0u;
    if (s_api->file_read_all(PATH_LIST, s_listpristine, LISTBUF_SIZE - 1u, &got) != 0) return 0u;
    if (got > LISTBUF_SIZE - 1u) got = LISTBUF_SIZE - 1u;
    s_listpristine[got] = '\0';
    s_listpristine_len = got;
    return got;
}

static uint32_t ls_refresh_list(void) {
    uint32_t got = 0u;
    uint32_t pos = 0u;
    char line[64];

    s_enabled_cnt = 0u;
    s_listraw_len = 0u;
    s_listraw[0] = '\0';
    if (!s_api) return 0u;
    if (s_api->file_read_all(PATH_LIST, s_listraw, LISTBUF_SIZE - 1u, &got) != 0) {
        s_listraw[0] = '\0';
        return 0u;
    }
    s_listraw[LISTBUF_SIZE - 1u] = '\0';
    if (got > LISTBUF_SIZE - 1u) got = LISTBUF_SIZE - 1u;
    s_listraw[got] = '\0';
    s_listraw_len = got;   /* authoritative length (never strlen of a dirty buffer) */

    while (ls_next_line(s_listraw, s_listraw_len, &pos, line, sizeof(line))) {
        char name[12];
        uint32_t n = 0u;
        uint32_t peak = 0u;
        uint32_t commit = 0u;
        (void)ls_rtrim(line);
        while (line[n] == ' ' || line[n] == '\t') n++;
        if (!line[n] || line[n] == '#') continue;
        if (!ls_has_suffix(line + n, ".s5p")) continue;
        if (s_enabled_cnt >= MAX_ENABLED) break;
        ls_strcpy(name, line + n, sizeof(name));
        ls_strcpy(s_enabled[s_enabled_cnt], name, sizeof(s_enabled[0]));

        ls_strcpy(s_path, PATH_MOD_DIR, sizeof(s_path));
        ls_strcat(s_path, name, sizeof(s_path));
        if (ls_read_header(s_path, &peak, &commit, 0)) {
            s_enabled_peak[s_enabled_cnt] = peak;
            s_enabled_size[s_enabled_cnt] = commit;
            s_enabled_ok[s_enabled_cnt] = 1u;
        } else {
            s_enabled_peak[s_enabled_cnt] = 0u;
            s_enabled_size[s_enabled_cnt] = 0u;
            s_enabled_ok[s_enabled_cnt] = 0u;
        }
        s_enabled_cnt++;
    }
    return s_enabled_cnt;
}

static int ls_is_enabled(const char *file) {
    uint32_t i;
    for (i = 0u; i < s_enabled_cnt; i++) {
        if (ls_streq(s_enabled[i], file)) return 1;
    }
    return 0;
}

/* ============================================================================
 * Arena accounting (mirrors sdk/src/s5_plugin_mgr.c Best-Fit)
 * ============================================================================ */
static uint32_t ls_arena_simulate(const uint32_t *peaks, const uint32_t *commits, uint32_t count,
                                  uint32_t *out_used) {
    uint32_t rem[3];
    uint32_t used = 0u;
    uint32_t i;
    rem[0] = S5_PLUGIN_ARENA_SIZE;
    rem[1] = S5_PLUGIN_ARENA1_SIZE;
    rem[2] = S5_PLUGIN_ARENA2_SIZE;
    for (i = 0u; i < count; i++) {
        uint32_t best = 0xFFFFFFFFu;
        int32_t bi = -1;
        uint32_t k;
        for (k = 0u; k < 3u; k++) {
            if (rem[k] >= peaks[i] && rem[k] < best) { best = rem[k]; bi = (int32_t)k; }
        }
        if (bi < 0) { if (out_used) *out_used = used; return 0u; }
        rem[bi] -= commits[i];
        used += commits[i];
    }
    if (out_used) *out_used = used;
    return 1u;
}

/* Would the arena still fit if we appended a package with this footprint? */
static uint32_t ls_arena_fits(uint32_t extra_peak, uint32_t extra_commit, uint32_t *out_used) {
    uint32_t peaks[MAX_ENABLED + 1u];
    uint32_t commits[MAX_ENABLED + 1u];
    uint32_t n = 0u;
    uint32_t i;
    for (i = 0u; i < s_enabled_cnt && n < MAX_ENABLED; i++) {
        peaks[n] = s_enabled_peak[i];
        commits[n] = s_enabled_size[i];
        n++;
    }
    if (extra_commit) {
        peaks[n] = extra_peak;
        commits[n] = extra_commit;
        n++;
    }
    return ls_arena_simulate(peaks, commits, n, out_used);
}

/* ============================================================================
 * Conflict detection
 * ============================================================================ */
static uint32_t ls_conflicts_of(const LsPkg *k) {
    uint32_t n = 0u;
    uint32_t i;
    if (!k) return 0u;
    for (i = 0u; i < k->conflict_cnt; i++) {
        uint32_t j;
        char tmp[12];
        const char *cid = k->conflict[i];
        int hit = 0;
        for (j = 0u; j < s_enabled_cnt && !hit; j++) {
            if (ls_streq(cid, s_enabled[j])) { hit = 1; break; }
            ls_strcpy(tmp, cid, sizeof(tmp));
            if (!ls_has_suffix(tmp, ".s5p")) ls_strcat(tmp, ".s5p", sizeof(tmp));
            if (ls_streq(tmp, s_enabled[j])) hit = 1;
        }
        if (hit) n++;
    }
    return n;
}

static uint32_t ls_scan_conflicts(void) {
    uint32_t i;
    s_conflict_cnt = 0u;
    s_conflict_note[0] = '\0';

    for (i = 0u; i < s_pkg_cnt; i++) {
        if (ls_conflicts_of(&s_pkgs[i]) > 0u) {
            if (s_conflict_cnt == 0u) ls_strcpy(s_conflict_note, s_pkgs[i].id, sizeof(s_conflict_note));
            else {
                ls_strcat(s_conflict_note, ",", sizeof(s_conflict_note));
                ls_strcat(s_conflict_note, s_pkgs[i].id, sizeof(s_conflict_note));
            }
            s_conflict_cnt++;
        }
    }
    {
        uint32_t used = 0u;
        if (!ls_arena_fits(0u, 0u, &used)) {
            ls_strcpy(s_conflict_note, "arena overflow", sizeof(s_conflict_note));
            s_conflict_cnt++;
            s_arena_used = used;
            s_arena_free = 0u;
        } else {
            s_arena_used = used;
            s_arena_free = S5_PLUGIN_ARENA_TOTAL_SIZE - used;
        }
    }
    return s_conflict_cnt;
}

/* ============================================================================
 * LIST.TXT rewriting (backup + write-back verify + rollback)
 * ============================================================================ */
static uint32_t ls_build_list(uint32_t add_idx, uint32_t rem_idx) {
    uint32_t pos = 0u;
    uint32_t cur = 0u;
    uint32_t inserted = 0u;
    const char *anchor_file = 0;
    char line[64];

    if (add_idx < s_pkg_cnt && s_pkgs[add_idx].has_anchor) {
        const LsPkg *a = ls_find_pkg(s_pkgs[add_idx].anchor);
        if (a) anchor_file = a->file;
    }

    while (ls_next_line(s_listpristine, s_listpristine_len, &cur, line, sizeof(line))) {
        (void)ls_rtrim(line);

        if (rem_idx < s_pkg_cnt && ls_streq(line, s_pkgs[rem_idx].file)) continue; /* drop row */

        ls_put(s_newbuf, &pos, NEWBUF_SIZE, line);
        if (pos + 1u < NEWBUF_SIZE) s_newbuf[pos++] = '\n';

        if (!inserted && add_idx < s_pkg_cnt && anchor_file && ls_streq(line, anchor_file)) {
            ls_put(s_newbuf, &pos, NEWBUF_SIZE, s_pkgs[add_idx].file);
            if (pos + 1u < NEWBUF_SIZE) s_newbuf[pos++] = '\n';
            inserted = 1u;
        }
    }
    if (!inserted && add_idx < s_pkg_cnt) {
        ls_put(s_newbuf, &pos, NEWBUF_SIZE, s_pkgs[add_idx].file);
        if (pos + 1u < NEWBUF_SIZE) s_newbuf[pos++] = '\n';
    }
    s_newbuf[pos] = '\0';
    return pos;
}

/* Restore LIST.TXT from the PRISTINE in-RAM copy (s_listraw).
 * The on-disk LIST.BAK is only a convenience for PC-side recovery: it may itself have been
 * damaged by a partial write, so the authoritative rollback source is the text we read
 * before we started writing. */
static void ls_restore_list(void) {
    if (!s_api) return;
    if (s_listpristine_len == 0u) return;
    (void)s_api->file_write_all(PATH_LIST, s_listpristine, s_listpristine_len);
}

/* Write LIST.TXT with backup + read-back verification; rolls back on mismatch.
 * The backup is taken from the PRISTINE copy (s_listraw) -- never from a buffer that was
 * already rewritten in place, otherwise a rollback would truncate the plugin list. */
static int32_t ls_commit_list(uint32_t new_len) {
    uint32_t got = 0u;
    uint32_t i;

    if (!s_api) return -1;
    (void)s_api->file_write_all(PATH_LIST_BAK, s_listpristine, s_listpristine_len);
    if (s_api->file_write_all(PATH_LIST, s_newbuf, new_len) != 0) return -2;

    s_listbuf[0] = '\0';
    if (s_api->file_read_all(PATH_LIST, s_listbuf, LISTBUF_SIZE - 1u, &got) != 0) {
        ls_restore_list();
        return -3;
    }
    /* the Core's file_read_all does NOT clear the tail of the buffer -> compare against the
     * byte count it reports, never against strlen() of a dirty buffer */
    s_listbuf[got] = '\0';
    if (got != new_len) {
        ls_restore_list();
        return -3;
    }
    for (i = 0u; i < new_len; i++) {
        if (s_listbuf[i] != s_newbuf[i]) {
            ls_restore_list();
            return -3;
        }
    }
    return 0;
}

/* ============================================================================
 * UI callbacks (no SD I/O here -- all sizes come from the refresh-time cache)
 * ============================================================================ */
static void ls_toast(const char *msg, uint16_t ms) {
    if (!s_api) return;
    ls_strcpy(s_toast, msg, sizeof(s_toast));
    s_api->ui_toast(s_toast, ms);
}

/* Fetch a file from the configured store server into `dst`.
 * Uses the OPTIONAL Core slot (ABI v2.2) that talks to the camera's own firmware
 * downloader.  Returns the byte count, or a negative error code:
 *   -1 = Core 没有提供机身下载原语(未绑定固件函数)
 *   -2 = 没有配置服务器地址
 *   -3 = 下载失败
 */
static int32_t ls_fetch(const char *path, char *dst, uint32_t cap) {
    char url[192];
    uint32_t pos = 0u;
    int32_t n;

    if (!s_api || s_api->struct_size < sizeof(S5CoreApi) || !s_api->net_download_start)
        return -1;
    if (!s_server[0]) return -2;
    ls_put(url, &pos, sizeof(url), s_server);
    ls_put(url, &pos, sizeof(url), path);
    url[pos] = '\0';
    n = s_api->net_download_start(url, (uint32_t)(uintptr_t)dst, cap);
    if (n <= 0) return -3;
    return n;
}

static void ls_fmt_server(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    if (!s_server[0]) { ls_strcpy(buf, "未配置 (PC: lstore.py server set)", cap); return; }
    ls_strcpy(buf, s_server, cap);
    pos = ls_strlen(buf);
    (void)pos;
}

static void ls_fmt_direct(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (s_api && s_api->struct_size >= sizeof(S5CoreApi) && s_api->net_download_start) {
        ls_strcpy(buf, "可用 (机身直连下载)", cap);
        return;
    }
    ls_strcpy(buf, "未绑定固件下载原语", cap);
}

static void ls_fmt_source(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    ls_strcat(buf, "卡内目录 ", cap);
    ls_u32(buf, &pos, cap, s_pkg_cnt);
    ls_strcat(buf, " 个插件", cap);
}

/* Download the catalog from the store server and replace the in-RAM catalog. */
static void ls_act_sync_remote(void *ctx) {
    int32_t n;
    uint32_t count;
    (void)ctx;

    if (!s_server[0]) {
        ls_toast("未配置服务器地址, 请用 PC 端 lstore.py server set", 2400u);
        return;
    }
    n = ls_fetch("/catalog.json", s_catbuf, CATBUF_SIZE - 1u);
    if (n == -1) {
        ls_toast("机身下载原语未绑定, 请用 PC 端 lstore.py export", 2400u);
        return;
    }
    if (n == -2) {
        ls_toast("未配置服务器地址", 2000u);
        return;
    }
    if (n < 0) {
        ls_toast("下载目录失败", 2000u);
        return;
    }
    s_catbuf[n] = '\0';
    count = ls_parse_catalog(s_catbuf, (uint32_t)n);
    s_catalog_ok = 1u;
    (void)ls_scan_conflicts();
    if (s_api) s_api->ui_invalidate();
    {
        char msg[64];
        uint32_t pos = 0u;
        ls_strcpy(msg, "已同步目录 ", sizeof(msg));
        ls_u32(msg, &pos, sizeof(msg), count);
        ls_strcat(msg, " 个插件", sizeof(msg));
        ls_toast(msg, 1800u);
    }
}

static void ls_fmt_title(void *ctx, char *buf, uint32_t cap) {
    const LsPkg *k = (const LsPkg *)ctx;
    if (!k) { buf[0] = '\0'; return; }
    ls_strcpy(buf, k->name, cap);
    ls_strcat(buf, " v", cap);
    ls_strcat(buf, k->ver, cap);
}

static void ls_fmt_file(void *ctx, char *buf, uint32_t cap) {
    const LsPkg *k = (const LsPkg *)ctx;
    uint32_t pos = 0u;
    if (!k) { buf[0] = '\0'; return; }
    ls_strcpy(buf, k->file, cap);
    pos = ls_strlen(buf);
    ls_strcat(buf, " ", cap);
    ls_u32(buf, &pos, cap, k->size);
    ls_strcat(buf, " B", cap);
}

static void ls_fmt_arena(void *ctx, char *buf, uint32_t cap) {
    const LsPkg *k = (const LsPkg *)ctx;
    uint32_t pos = 0u;
    uint32_t need;
    if (!k) { buf[0] = '\0'; return; }
    need = k->payload + k->bss;
    ls_strcat(buf, "arena ", cap);
    ls_u32(buf, &pos, cap, need);
    ls_strcat(buf, " B / free ", cap);
    ls_u32(buf, &pos, cap, s_arena_free);
    ls_strcat(buf, " B", cap);
}

static void ls_fmt_desc(void *ctx, char *buf, uint32_t cap) {
    const LsPkg *k = (const LsPkg *)ctx;
    if (!k) { buf[0] = '\0'; return; }
    if (k->has_desc) ls_strcpy(buf, k->desc, cap);
    else ls_strcpy(buf, "(no description)", cap);
    if (k->has_tags) {
        ls_strcat(buf, " [", cap);
        ls_strcat(buf, k->tags, cap);
        ls_strcat(buf, "]", cap);
    }
}

static void ls_fmt_state(void *ctx, char *buf, uint32_t cap) {
    const LsPkg *k = (const LsPkg *)ctx;
    uint32_t used = 0u;
    if (!k) { buf[0] = '\0'; return; }
    if (ls_is_enabled(k->file)) { ls_strcpy(buf, "installed (restart)", cap); return; }
    if (ls_conflicts_of(k) > 0u) { ls_strcpy(buf, "conflict: excludes enabled plugin", cap); return; }
    if (k->abi != S5_PLUGIN_ABI_MAJOR) { ls_strcpy(buf, "conflict: ABI mismatch", cap); return; }
    if (!ls_arena_fits(k->payload + k->relocs * 4u, k->payload + k->bss, &used)) {
        ls_strcpy(buf, "conflict: arena full", cap);
        return;
    }
    ls_strcpy(buf, "ready to install", cap);
}

static void ls_fmt_instrow(void *ctx, char *buf, uint32_t cap) {
    const char *file = (const char *)ctx;
    uint32_t pos = 0u;
    uint32_t i;
    uint32_t commit = 0u;
    if (!file) { buf[0] = '\0'; return; }
    for (i = 0u; i < s_enabled_cnt; i++) {
        if (ls_streq(s_enabled[i], file)) { commit = s_enabled_size[i]; break; }
    }
    ls_strcpy(buf, file, cap);
    pos = ls_strlen(buf);
    ls_strcat(buf, " ", cap);
    ls_u32(buf, &pos, cap, commit);
    ls_strcat(buf, " B", cap);
}

static void ls_fmt_arena_used(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    ls_strcat(buf, "used ", cap);
    ls_u32(buf, &pos, cap, s_arena_used);
    ls_strcat(buf, " / ", cap);
    ls_u32(buf, &pos, cap, S5_PLUGIN_ARENA_TOTAL_SIZE);
    ls_strcat(buf, " B", cap);
}

static void ls_fmt_arena_free(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    ls_strcat(buf, "free ", cap);
    ls_u32(buf, &pos, cap, s_arena_free);
    ls_strcat(buf, " B", cap);
}

static void ls_fmt_count(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    ls_strcat(buf, "enabled ", cap);
    ls_u32(buf, &pos, cap, s_enabled_cnt);
    ls_strcat(buf, " / ", cap);
    ls_u32(buf, &pos, cap, S5_PLUGIN_MAX_COUNT);
    ls_strcat(buf, " plugins", cap);
}

static void ls_fmt_conflict(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (s_conflict_cnt == 0u) { ls_strcpy(buf, "no conflict", cap); return; }
    ls_strcpy(buf, s_conflict_note, cap);
}

static void ls_fmt_catalog(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    (void)ctx;
    if (!s_catalog_ok) {
        ls_strcpy(buf, "CATALOG.TXT missing (run PC: lstore.py export)", cap);
        return;
    }
    ls_strcat(buf, "catalog ", cap);
    ls_u32(buf, &pos, cap, s_pkg_cnt);
    ls_strcat(buf, " plugins / ", cap);
    ls_u32(buf, &pos, cap, s_cat_cnt);
    ls_strcat(buf, " categories", cap);
}

static void ls_fmt_missing(void *ctx, char *buf, uint32_t cap) {
    uint32_t i;
    uint32_t n = 0u;
    (void)ctx;
    for (i = 0u; i < s_enabled_cnt; i++) {
        if (!s_enabled_ok[i]) {
            if (n == 0u) ls_strcpy(buf, s_enabled[i], cap);
            else { ls_strcat(buf, ",", cap); ls_strcat(buf, s_enabled[i], cap); }
            n++;
        }
    }
    if (!n) { ls_strcpy(buf, "none", cap); return; }
    ls_strcat(buf, " missing", cap);
}

/* ---- actions (the ONLY place where SD writes happen) ------------------------ */
static int32_t ls_do_install(const LsPkg *k) {
    uint32_t got = 0u;
    uint32_t peak, commit, used = 0u;
    uint32_t new_len;
    int32_t rc;

    if (!k) return -1;
    if (ls_is_enabled(k->file)) {
        ls_toast("already in LIST.TXT, restart to apply", 1600u);
        return 1;
    }
    if (ls_conflicts_of(k) > 0u) {
        ls_toast("excludes an enabled plugin, cannot install", 2000u);
        return -1;
    }
    if (k->abi != S5_PLUGIN_ABI_MAJOR) {
        ls_toast("ABI mismatch, cannot install", 1800u);
        return -1;
    }
    if (k->size > XFER_SIZE) {
        ls_toast("package too large, install from PC", 1800u);
        return -1;
    }

    ls_strcpy(s_path, PATH_PKG_DIR, sizeof(s_path));
    ls_strcat(s_path, k->file, sizeof(s_path));
    if (s_api->file_read_all(s_path, s_xfer, XFER_SIZE, &got) != 0) {
        /* not staged on the card -> try the store server (in-camera download) */
        char rp[32];
        uint32_t rp_pos = 0u;
        int32_t dn;
        ls_put(rp, &rp_pos, sizeof(rp), "/pkg/");
        ls_put(rp, &rp_pos, sizeof(rp), k->file);
        rp[rp_pos] = '\0';
        dn = ls_fetch(rp, s_xfer, XFER_SIZE);
        if (dn == -1) {
            ls_toast("no staged package, download with PC lstore.py", 2400u);
            return -1;
        }
        if (dn == -2) {
            ls_toast("no server configured, use PC lstore.py", 2400u);
            return -1;
        }
        if (dn < 0) {
            ls_toast("download from server failed", 2000u);
            return -1;
        }
        got = (uint32_t)dn;
        /* keep a copy on the card so a later install does not need the network again */
        (void)s_api->file_write_all(s_path, s_xfer, got);
    }
    if (got != k->size) {
        ls_toast("staged size differs from catalog, rejected", 2200u);
        return -1;
    }
    {
        const uint8_t *h = (const uint8_t *)s_xfer;
        uint32_t magic = ls_rd32(&h[0]);
        uint32_t crc = ls_rd32(&h[24]);
        uint32_t psize = ls_rd32(&h[12]);
        uint32_t bss = ls_rd32(&h[16]);
        uint32_t rcnt = ls_rd32(&h[20]);
        if (magic != S5_PLUGIN_HDR_MAGIC) { ls_toast("staged file is not a valid S5P1", 1800u); return -1; }
        if (k->crc32 && crc != k->crc32) { ls_toast("CRC32 differs from catalog, rejected", 2000u); return -1; }
        peak = psize + rcnt * 4u;
        commit = psize + bss;
    }
    if (!ls_arena_fits(peak, commit, &used)) {
        ls_toast("not enough arena space", 2000u);
        return -1;
    }

    ls_strcpy(s_path, PATH_MOD_DIR, sizeof(s_path));
    ls_strcat(s_path, k->file, sizeof(s_path));
    if (s_api->file_write_all(s_path, s_xfer, got) != 0) {
        ls_toast("write to MODS failed", 2000u);
        return -1;
    }

    (void)ls_capture_pristine();
    (void)ls_refresh_list();
    new_len = ls_build_list((uint32_t)(k - s_pkgs), 0xFFFFFFFFu);
    rc = ls_commit_list(new_len);
    if (rc != 0) {
        ls_toast("LIST.TXT verify failed, rolled back", 2400u);
        return -1;
    }
    (void)ls_refresh_list();
    (void)ls_scan_conflicts();
    s_api->ui_invalidate();
    ls_toast("installed, power-cycle to activate", 2000u);
    return 0;
}

static int32_t ls_do_uninstall(const LsPkg *k) {
    uint32_t new_len;
    int32_t rc;

    if (!ls_is_enabled(k->file)) {
        ls_toast("plugin is not enabled", 1500u);
        return 1;
    }
    (void)ls_capture_pristine();
    (void)ls_refresh_list();
    new_len = ls_build_list(0xFFFFFFFFu, (uint32_t)(k - s_pkgs));
    rc = ls_commit_list(new_len);
    if (rc != 0) {
        ls_toast("LIST.TXT verify failed, rolled back", 2400u);
        return -1;
    }
    /* The camera has no file-delete API, so the package file stays in MODS\ (it is no longer
     * loaded).  `lstore.py uninstall --purge` on the PC removes it and frees the card space. */
    (void)ls_refresh_list();
    (void)ls_capture_pristine();
    (void)ls_scan_conflicts();
    s_api->ui_invalidate();
    ls_toast("uninstalled, power-cycle to apply", 2000u);
    return 0;
}

/* Repair LIST.TXT: drop rows whose .s5p is no longer present on the card (they would fail to
 * load and can block the plugin count / arena budget). */
static void ls_act_repair(void *ctx) {
    uint32_t i;
    uint32_t dropped = 0u;
    char keep[MAX_ENABLED][12];
    uint32_t keep_cnt = 0u;
    uint32_t pos = 0u;
    (void)ctx;
    if (!s_api) return;

    /* re-read the card first: the "stale" state is only known after a fresh scan */
    (void)ls_refresh_list();
    for (i = 0u; i < s_enabled_cnt; i++) {
        if (s_enabled_ok[i]) {
            ls_strcpy(keep[keep_cnt], s_enabled[i], sizeof(keep[0]));
            keep_cnt++;
        } else {
            dropped++;
        }
    }
    if (dropped == 0u) {
        ls_toast("LIST.TXT is consistent", 1500u);
        return;
    }
    (void)ls_capture_pristine();
    /* rebuild the list without the missing rows */
    pos = 0u;
    {
        char *p = s_listraw;
        while (*p) {
            char line[64];
            uint32_t n = 0u;
            char *start = p;
            uint32_t k2;
            while (*p && *p != '\n') p++;
            if (*p == '\n') { *p = '\0'; p++; }
            while (start[n] && n < 63u) { line[n] = start[n]; n++; }
            line[n] = '\0';
            (void)ls_rtrim(line);
            if (line[0] && line[0] != '#') {
                int keep_row = 0;
                for (k2 = 0u; k2 < keep_cnt; k2++) {
                    if (ls_streq(line, keep[k2])) { keep_row = 1; break; }
                }
                if (!keep_row) continue;
            }
            ls_put(s_newbuf, &pos, NEWBUF_SIZE, line);
            if (pos + 1u < NEWBUF_SIZE) s_newbuf[pos++] = '\n';
        }
    }
    s_newbuf[pos] = '\0';
    if (ls_commit_list(pos) != 0) {
        ls_toast("repair failed, rolled back", 2200u);
        return;
    }
    (void)ls_refresh_list();
    (void)ls_capture_pristine();
    (void)ls_scan_conflicts();
    s_api->ui_invalidate();
    {
        char msg[48];
        uint32_t p2 = 0u;
        ls_strcpy(msg, "removed ", sizeof(msg));
        ls_u32(msg, &p2, sizeof(msg), dropped);
        ls_strcat(msg, " stale rows", sizeof(msg));
        ls_toast(msg, 1800u);
    }
}

static void ls_act_install(void *ctx) {
    LsPkg *k = (LsPkg *)ctx;
    if (!k) return;
    (void)ls_do_install(k);
}

static void ls_act_remove(void *ctx) {
    LsPkg *k = (LsPkg *)ctx;
    if (!k) return;
    (void)ls_do_uninstall(k);
}

static void ls_act_refresh(void *ctx) {
    (void)ctx;
    (void)ls_load_server();
    (void)ls_refresh_catalog();
    (void)ls_refresh_list();
    (void)ls_capture_pristine();
    (void)ls_scan_conflicts();
    if (s_api) s_api->ui_invalidate();
    ls_toast("catalog and list refreshed", 1500u);
}

static void ls_act_recheck(void *ctx) {
    (void)ctx;
    (void)ls_refresh_list();
    (void)ls_scan_conflicts();
    if (s_api) s_api->ui_invalidate();
    ls_toast("conflicts re-checked", 1500u);
}

/* ============================================================================
 * Power-off teardown (red line #1) -- NO SD I/O HERE
 * ============================================================================ */
static void ls_hook_power_off(void) {
    if (s_next_pwr) s_next_pwr();
}

/* ============================================================================
 * Entry point
 * ============================================================================ */
__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    S5UiHandle l1, l2_cat, l2_inst, l2_cf, l2_srv;
    uint32_t spec_idx = 0u;
    uint32_t i, j;

    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;

    /* 0. MANDATORY power-off teardown hook FIRST (red line #1) */
    if (api->hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)ls_hook_power_off,
                         &s_id_pwr, (void **)&s_next_pwr) != S5_HOOK_OK)
        return -2;

    (void)ls_refresh_catalog();
    (void)ls_refresh_list();
    (void)ls_capture_pristine();
    (void)ls_load_server();
    (void)ls_scan_conflicts();

    l1 = api->ui_add_l1_tab("\xE6\x8F\x92\xE4\xBB\xB6\xE5\x95\x86\xE5\xBA\x97", FOURCC_LSTR); /* 插件商店 */
    if (l1 < 0) return -10;
    l2_cat  = api->ui_add_l2_tab(l1, "\xE5\x88\x86\xE7\xB1\xBB");                        /* 分类 */
    l2_inst = api->ui_add_l2_tab(l1, "\xE5\xB7\xB2\xE5\xAE\x89\xE8\xA3\x85");            /* 已安装 */
    l2_cf   = api->ui_add_l2_tab(l1, "\xE5\x86\xB2\xE7\xAA\x81\xE6\xA3\x80\xE6\xB5\x8B"); /* 冲突检测 */
    l2_srv  = api->ui_add_l2_tab(l1, "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8");            /* 服务器 */
    if (l2_cat < 0 || l2_inst < 0 || l2_cf < 0 || l2_srv < 0) return -11;

    /* --- L2 "分类": catalog summary row + one SUBPAGE row per category ------- */
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 99u;
        sp->kind = S5_UI_INFO;
        sp->flags = S5_UI_FLAG_LIVE;
        sp->refresh_ms = 2000u;
        sp->label = "\xE7\x9B\xAE\xE5\xBD\x95\xE6\xA6\x82\xE8\xA7\x88"; /* 目录概览 */
        sp->ctx = 0;
        sp->format_val = ls_fmt_catalog;
        (void)api->ui_register_item(l2_cat, sp);
    }
    for (i = 0u; i < s_cat_cnt && i < MAX_CAT; i++) {
        S5UiHandle page = api->ui_create_page(s_cats[i].name, FOURCC_LSTR);
        if (page < 0) continue;
        {
            S5UiItemSpec *sp = &s_specs[spec_idx++];
            sp->plugin_fourcc = FOURCC_LSTR;
            sp->item_id = (uint16_t)(100u + i);
            sp->kind = S5_UI_SUBPAGE;
            sp->flags = S5_UI_FLAG_NONE;
            sp->label = s_cats[i].name;      /* pointer into the live struct */
            sp->ctx = &s_cats[i];
            sp->target_page = page;
            (void)api->ui_register_item(l2_cat, sp);
        }

        /* per-category page: one SUBPAGE row per package of that category */
        {
            uint32_t shown = 0u;
            for (j = 0u; j < s_pkg_cnt && shown < 7u; j++) {
                S5UiHandle dpage;
                S5UiItemSpec *sp;
                S5UiItemSpec *d;
                uint32_t row;
                if (!ls_pkg_in_cat(j, i)) continue;
                dpage = api->ui_create_page(s_pkgs[j].name, FOURCC_LSTR);
                if (dpage < 0) continue;
                sp = &s_specs[spec_idx++];
                sp->plugin_fourcc = FOURCC_LSTR;
                sp->item_id = (uint16_t)(200u + j);
                sp->kind = S5_UI_SUBPAGE;
                sp->flags = S5_UI_FLAG_NONE;
                sp->label = s_pkgs[j].name;   /* pointer into the live struct */
                sp->ctx = &s_pkgs[j];
                sp->target_page = dpage;
                (void)api->ui_register_item(page, sp);
                shown++;

                /* detail page rows (7) */
                d = &s_specs[spec_idx];
                for (row = 0u; row < 7u; row++) {
                    d[row].plugin_fourcc = FOURCC_LSTR;
                    d[row].item_id = (uint16_t)(300u + j * 8u + row);
                    d[row].kind = (row == 6u) ? S5_UI_ACTION : S5_UI_INFO;
                    d[row].flags = S5_UI_FLAG_NONE;
                    d[row].ctx = &s_pkgs[j];
                    d[row].target_page = 0;
                    d[row].get_val = 0;
                    d[row].set_val = 0;
                    d[row].format_val = 0;
                    d[row].is_visible = 0;
                }
                d[0].label = "name / version";  d[0].format_val = ls_fmt_title;
                d[1].label = "package";         d[1].format_val = ls_fmt_file;
                d[2].label = "arena footprint";  d[2].format_val = ls_fmt_arena;
                d[3].label = "description";     d[3].format_val = ls_fmt_desc;
                d[4].label = "state";            d[4].format_val = ls_fmt_state;
                d[5].label = "install";          d[5].on_action = ls_act_install;
                d[6].label = "remove";           d[6].on_action = ls_act_remove;
                spec_idx += 7u;
                for (row = 0u; row < 7u; row++) (void)api->ui_register_item(dpage, &d[row]);
            }
        }
    }

    /* --- L2 "已安装" ------------------------------------------------------- */
    for (i = 0u; i < s_enabled_cnt && i < MAX_ENABLED; i++) {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = (uint16_t)(400u + i);
        sp->kind = S5_UI_INFO;
        sp->flags = S5_UI_FLAG_LIVE;
        sp->refresh_ms = 1000u;
        sp->label = s_enabled[i];
        sp->ctx = (void *)s_enabled[i];
        sp->format_val = ls_fmt_instrow;
        (void)api->ui_register_item(l2_inst, sp);
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 499u;
        sp->kind = S5_UI_ACTION;
        sp->flags = S5_UI_FLAG_NONE;
        sp->label = "refresh catalog / list";
        sp->ctx = 0;
        sp->on_action = ls_act_refresh;
        (void)api->ui_register_item(l2_inst, sp);
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 498u;
        sp->kind = S5_UI_ACTION;
        sp->flags = S5_UI_FLAG_NONE;
        sp->label = "repair stale rows";
        sp->ctx = 0;
        sp->on_action = ls_act_repair;
        (void)api->ui_register_item(l2_inst, sp);
    }

    /* --- L2 "冲突检测" ----------------------------------------------------- */
    {
        static const char *const kRows[5] = {
            "arena used", "arena free", "plugin count", "conflicts", "catalog"
        };
        for (i = 0u; i < 5u; i++) {
            S5UiItemSpec *sp = &s_specs[spec_idx++];
            sp->plugin_fourcc = FOURCC_LSTR;
            sp->item_id = (uint16_t)(500u + i);
            sp->kind = S5_UI_INFO;
            sp->flags = S5_UI_FLAG_LIVE;
            sp->refresh_ms = 1000u;
            sp->label = kRows[i];
            sp->ctx = 0;
            sp->format_val = (i == 0u) ? ls_fmt_arena_used
                           : (i == 1u) ? ls_fmt_arena_free
                           : (i == 2u) ? ls_fmt_count
                           : (i == 3u) ? ls_fmt_conflict
                                       : ls_fmt_catalog;
            (void)api->ui_register_item(l2_cf, sp);
        }
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 597u;
        sp->kind = S5_UI_INFO;
        sp->flags = S5_UI_FLAG_LIVE;
        sp->refresh_ms = 2000u;
        sp->label = "missing packages";
        sp->ctx = 0;
        sp->format_val = ls_fmt_missing;
        (void)api->ui_register_item(l2_cf, sp);
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 598u;
        sp->kind = S5_UI_ACTION;
        sp->flags = S5_UI_FLAG_NONE;
        sp->label = "re-check conflicts";
        sp->ctx = 0;
        sp->on_action = ls_act_recheck;
        (void)api->ui_register_item(l2_cf, sp);
    }

    /* --- L2 "服务器": store server address + in-camera download capability --- */
    {
        static const char *const kSrvRows[3] = {
            "server address", "direct download", "catalog source"
        };
        for (i = 0u; i < 3u; i++) {
            S5UiItemSpec *sp = &s_specs[spec_idx++];
            sp->plugin_fourcc = FOURCC_LSTR;
            sp->item_id = (uint16_t)(700u + i);
            sp->kind = S5_UI_INFO;
            sp->flags = S5_UI_FLAG_LIVE;
            sp->refresh_ms = 2000u;
            sp->label = kSrvRows[i];
            sp->ctx = 0;
            sp->format_val = (i == 0u) ? ls_fmt_server
                           : (i == 1u) ? ls_fmt_direct
                                       : ls_fmt_source;
            (void)api->ui_register_item(l2_srv, sp);
        }
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 710u;
        sp->kind = S5_UI_ACTION;
        sp->flags = S5_UI_FLAG_NONE;
        sp->label = "sync catalog from server";
        sp->ctx = 0;
        sp->on_action = ls_act_sync_remote;
        (void)api->ui_register_item(l2_srv, sp);
    }
    {
        S5UiItemSpec *sp = &s_specs[spec_idx++];
        sp->plugin_fourcc = FOURCC_LSTR;
        sp->item_id = 711u;
        sp->kind = S5_UI_ACTION;
        sp->flags = S5_UI_FLAG_NONE;
        sp->label = "reload server address";
        sp->ctx = 0;
        sp->on_action = ls_act_refresh;
        (void)api->ui_register_item(l2_srv, sp);
    }

    api->trace_push('L');
    api->log_str("[lstore] plugin store ready\n");
    return 0;
}
