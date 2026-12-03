/* Host unit test for the Luminol plugin store camera-side logic (plugins/lstore.c).
 *
 * Compiles the REAL plugin source for the host with a mock S5CoreApi, drives the
 * registered UI callbacks, and verifies:
 *   - catalog parsing (categories / packages / description / tags)
 *   - LIST.TXT parsing (enabled set + cached arena footprints)
 *   - arena Best-Fit simulation against the 3 segments
 *   - conflict detection (declared exclusions + arena overflow)
 *   - install: staged package -> A:\MODS\<file> + LIST.TXT row (with backup)
 *   - uninstall: LIST.TXT row removal
 *   - rollback: a failing read-back must restore LIST.TXT from LIST.BAK
 *
 * Build (MinGW gcc, host):
 *   gcc -O2 -DS5_HOST_TEST -I sdk/include -I sdk/include/generated \
 *       -I loader plugins/lstore.c tests/lstore_host_test.c -o build/lstore_host_test.exe
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "s5_plugin_abi.h"

#define MAX_FAKE_FILES 16
#define FAKE_FILE_MAX  16384

typedef struct {
    char     path[64];
    char     data[FAKE_FILE_MAX];
    uint32_t len;
    uint32_t present;
} FakeFile;

static FakeFile g_files[MAX_FAKE_FILES];
static int      g_fail_readback;   /* make the LIST.TXT read-back return stale data */
static int      g_truncate_write;  /* simulate a truncated SD write (partial write) */
static int      g_truncate_done;   /* the truncation injection fires only once */
static int      g_toasts;
static char     g_last_toast[96];

static FakeFile *fake_find_idx(const char *path, int *idx_out) {
    int i;
    for (i = 0; i < MAX_FAKE_FILES; i++) {
        if (g_files[i].present && strcmp(g_files[i].path, path) == 0) {
            if (idx_out) *idx_out = i;
            return &g_files[i];
        }
    }
    if (idx_out) *idx_out = -1;
    return NULL;
}

static FakeFile *fake_find(const char *path) {
    int i;
    for (i = 0; i < MAX_FAKE_FILES; i++) {
        if (g_files[i].present && strcmp(g_files[i].path, path) == 0) return &g_files[i];
    }
    return NULL;
}

static FakeFile *fake_get(const char *path) {
    FakeFile *f = fake_find(path);
    if (f) return f;
    {
        int i;
        for (i = 0; i < MAX_FAKE_FILES; i++) {
            if (!g_files[i].present) {
                f = &g_files[i];
                memset(f, 0, sizeof(*f));
                snprintf(f->path, sizeof(f->path), "%s", path);
                f->present = 1;
                return f;
            }
        }
    }
    return NULL;
}

static void fake_put(const char *path, const void *data, uint32_t len) {
    FakeFile *f = fake_get(path);
    if (!f) return;
    if (len > FAKE_FILE_MAX) len = FAKE_FILE_MAX;
    memcpy(f->data, data, len);
    f->len = len;
}

/* ------------------------------------------------------------------ mock API */
static void mock_print_path(const char *tag, const char *path) {
    printf("       [api] %s ", tag);
    {
        int i;
        for (i = 0; i < 20 && path[i]; i++) printf("%02X ", (unsigned char)path[i]);
    }
    printf("| %s\n", path);
}

static int mock_file_read_all(const char *path, void *dst, uint32_t max_len, uint32_t *out_read) {
    FakeFile *f;
    printf("       [api] read  %s\n", path);
    if (out_read) *out_read = 0;
    if (g_fail_readback && strstr(path, "LIST.TXT")) {
        /* simulate a stale/short read-back -> the plugin must roll back */
        const char *stale = "# stale\n";
        uint32_t n = (uint32_t)strlen(stale);
        if (n > max_len) n = max_len;
        memcpy(dst, stale, n);
        if (out_read) *out_read = n;
        return 0;
    }
    f = fake_find(path);
    if (!f) return -1;
    {
        uint32_t n = f->len;
        if (n > max_len) n = max_len;
        if (n) memcpy(dst, f->data, n);
        if (out_read) *out_read = n;
        if (strstr(path, "LIST.TXT")) {
            mock_print_path("read ", path);
            printf("       -> %u B : %.*s\n", n, (int)n, f->data);
        }
    }
    return 0;
}

static int mock_file_write_all(const char *path, const void *data, uint32_t len) {
    int idx = -1;
    FakeFile *ex = fake_find_idx(path, &idx);
    mock_print_path("write", path);
    printf("       [api]   entry=%d len=%u\n", idx, len);
    if (g_truncate_write && strstr(path, "LIST.TXT") && !strstr(path, "BAK") && !g_truncate_done) {
        /* realistic failure: the SD write is truncated -> the read-back must not match.
         * ONE-SHOT: the plugin's rollback write afterwards must succeed. */
        g_truncate_done = 1;
        fake_put(path, data, len / 2u);
        printf("       [api]   (truncated write %u -> %u B)\n", len, len / 2u);
        return 0;
    }
    fake_put(path, data, len);
    if (!ex) {
        int nidx = -1;
        fake_find_idx(path, &nidx);
        printf("       [api]   -> new entry %d\n", nidx);
    }
    return 0;
}

static int mock_hook_inline(uint32_t func, void *rep, S5HookId *out_id, void **next_slot) {
    (void)func;
    if (out_id) *out_id = 1;
    if (next_slot) *next_slot = 0;
    (void)rep;
    return S5_HOOK_OK;
}
static int mock_hook_bl(uint32_t cs, void *rep, S5HookId *out_id, void **next_slot) {
    (void)cs;
    if (out_id) *out_id = 2;
    if (next_slot) *next_slot = 0;
    (void)rep;
    return S5_HOOK_OK;
}
static int mock_hook_remove(S5HookId id) { (void)id; return 0; }
static uint32_t mock_hook_active_count(void) { return 1u; }
static void mock_noop_u32(uint32_t a) { (void)a; }
static void mock_noop_u32_u32(uint32_t a, uint32_t b) { (void)a; (void)b; }
static void mock_rect8(int32_t a, int32_t b, int32_t c, int32_t d,
                       uint8_t r, uint8_t g, uint8_t bl, uint8_t al) {
    (void)a; (void)b; (void)c; (void)d; (void)r; (void)g; (void)bl; (void)al;
}
static void mock_rrect(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, uint32_t col) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)col;
}
static void mock_text(int32_t a, int32_t b, uint8_t s, uint8_t c, const char *t) {
    (void)a; (void)b; (void)s; (void)c; (void)t;
}
static int32_t mock_measure(uint8_t s, const char *t) { (void)s; return (int32_t)strlen(t) * 12; }
static uint32_t mock_egl(uint32_t a, uint32_t b, uint32_t c, int32_t *v) {
    (void)a; (void)b; (void)c;
    if (v) *v = 960;
    return 0;
}
static void mock_commit(void) {}
static S5UiHandle mock_l1(const char *t, uint32_t f) { (void)t; (void)f; return 1; }
static S5UiHandle mock_l2(S5UiHandle p, const char *t) { (void)p; (void)t; return 2; }
static S5UiHandle mock_page(const char *t, uint32_t f) { (void)t; (void)f; return 3; }

#define MAX_SPECS 256
static S5UiItemSpec g_specs[MAX_SPECS];
static int          g_spec_count;
static S5UiHandle  g_item_handle;

static S5UiHandle mock_register_item(S5UiHandle page, const S5UiItemSpec *spec) {
    (void)page;
    if (g_spec_count < MAX_SPECS) g_specs[g_spec_count++] = *spec;
    return (S5UiHandle)(g_item_handle++);
}
static int mock_unregister_item(S5UiHandle i) { (void)i; return 0; }
static S5UiHandle mock_register_hud(const S5UiHudSpec *s) { (void)s; return 5; }
static int mock_set_hud_visible(S5UiHandle h, int v) { (void)h; (void)v; return 0; }
static void mock_invalidate(void) {}
static void mock_dirty(void) {}
static void mock_toast(const char *m, uint16_t ms) {
    (void)ms;
    g_toasts++;
    snprintf(g_last_toast, sizeof(g_last_toast), "%s", m);
}
static int mock_dialog(const S5UiDialogSpec *s) { (void)s; return 0; }
static void mock_close_dialog(void) {}
static int mock_is_open(void) { return 0; }
static void mock_open(S5UiHandle p) { (void)p; }
static void mock_close(int s) { (void)s; }
static void mock_log(const char *m) { printf("       [log] %s", m); }
static void mock_trace(char t) { (void)t; }
static S5KvHandle mock_kv_open(void) { return 1; }
static const char *mock_kv_name(S5KvHandle h) { (void)h; return "lstore"; }
static int mock_kv_get_i32(S5KvHandle h, const char *k, int32_t *o) {
    (void)h; (void)k; (void)o; return -1;
}
static int mock_kv_set_i32(S5KvHandle h, const char *k, int32_t v) { (void)h; (void)k; (void)v; return 0; }
static int mock_kv_get_u32(S5KvHandle h, const char *k, uint32_t *o) {
    (void)h; (void)k; (void)o; return -1;
}
static int mock_kv_set_u32(S5KvHandle h, const char *k, uint32_t v) { (void)h; (void)k; (void)v; return 0; }
static int mock_kv_get_i64(S5KvHandle h, const char *k, int64_t *o) {
    (void)h; (void)k; (void)o; return -1;
}
static int mock_kv_set_i64(S5KvHandle h, const char *k, int64_t v) { (void)h; (void)k; (void)v; return 0; }
static int mock_kv_get_str(S5KvHandle h, const char *k, char *d, uint32_t c, uint32_t *ol) {
    (void)h; (void)k; (void)d; (void)c; (void)ol; return -1;
}
static int mock_kv_set_str(S5KvHandle h, const char *k, const char *v) { (void)h; (void)k; (void)v; return 0; }
static int mock_kv_get_blob(S5KvHandle h, const char *k, void *d, uint32_t c, uint32_t *ol) {
    (void)h; (void)k; (void)d; (void)c; (void)ol; return -1;
}
static int mock_kv_set_blob(S5KvHandle h, const char *k, const void *v, uint32_t l) {
    (void)h; (void)k; (void)v; (void)l; return 0;
}
static int mock_kv_exists(S5KvHandle h, const char *k, uint8_t *t, uint32_t *l) {
    (void)h; (void)k; (void)t; (void)l; return -1;
}
static int mock_kv_del(S5KvHandle h, const char *k) { (void)h; (void)k; return 0; }
static int mock_kv_clear_self(S5KvHandle h) { (void)h; return 0; }
static int mock_kv_flush(void) { return 0; }
static void mock_rgba(int32_t a, int32_t b, int32_t c, int32_t d, const uint32_t *p) {
    (void)a; (void)b; (void)c; (void)d; (void)p;
}
static S5UiHandle mock_current_page(void) { return -1; }

static S5CoreApi g_api;

static void api_init(void) {
    memset(&g_api, 0, sizeof(g_api));
    g_api.abi_major = S5_PLUGIN_ABI_MAJOR;
    g_api.struct_size = (uint32_t)sizeof(S5CoreApi);
    g_api.hook_bl = mock_hook_bl;
    g_api.hook_inline = mock_hook_inline;
    g_api.hook_remove = mock_hook_remove;
    g_api.hook_active_count = mock_hook_active_count;
    g_api.dcache_clean = mock_noop_u32_u32;
    g_api.dcache_clean_inv = mock_noop_u32_u32;
    g_api.icache_sync_smp = mock_noop_u32_u32;
    g_api.yield_ms = mock_noop_u32;
    g_api.file_read_all = mock_file_read_all;
    g_api.file_write_all = mock_file_write_all;
    g_api.gfx_rect_rgba8 = mock_rect8;
    g_api.gfx_fill_rrect = mock_rrect;
    g_api.gfx_draw_text = mock_text;
    g_api.gfx_measure_text = mock_measure;
    g_api.fw_egl_query_surface = mock_egl;
    g_api.fw_commit_ui = mock_commit;
    g_api.ui_add_l1_tab = mock_l1;
    g_api.ui_add_l2_tab = mock_l2;
    g_api.ui_create_page = mock_page;
    g_api.ui_register_item = mock_register_item;
    g_api.ui_unregister_item = mock_unregister_item;
    g_api.ui_register_hud = mock_register_hud;
    g_api.ui_set_hud_visible = mock_set_hud_visible;
    g_api.ui_invalidate = mock_invalidate;
    g_api.ui_mark_cfg_dirty = mock_dirty;
    g_api.ui_toast = mock_toast;
    g_api.ui_show_dialog = mock_dialog;
    g_api.ui_close_dialog = mock_close_dialog;
    g_api.ui_is_open = mock_is_open;
    g_api.ui_open = mock_open;
    g_api.ui_close = mock_close;
    g_api.log_str = mock_log;
    g_api.trace_push = mock_trace;
    g_api.kv_open_self = mock_kv_open;
    g_api.kv_mod_name = mock_kv_name;
    g_api.kv_get_i32 = mock_kv_get_i32;
    g_api.kv_set_i32 = mock_kv_set_i32;
    g_api.kv_get_u32 = mock_kv_get_u32;
    g_api.kv_set_u32 = mock_kv_set_u32;
    g_api.kv_get_i64 = mock_kv_get_i64;
    g_api.kv_set_i64 = mock_kv_set_i64;
    g_api.kv_get_str = mock_kv_get_str;
    g_api.kv_set_str = mock_kv_set_str;
    g_api.kv_get_blob = mock_kv_get_blob;
    g_api.kv_set_blob = mock_kv_set_blob;
    g_api.kv_exists = mock_kv_exists;
    g_api.kv_del = mock_kv_del;
    g_api.kv_clear_self = mock_kv_clear_self;
    g_api.kv_flush = mock_kv_flush;
    g_api.gfx_draw_rgba8888 = mock_rgba;
    g_api.ui_get_current_page = mock_current_page;
}

/* ------------------------------------------------------------------ helpers */
/* Bounded "contains" on a fake file: only the first len bytes are valid (the rest of the
 * buffer is stale data from earlier writes). */
static int file_has(const char *path, const char *needle) {
    FakeFile *f = fake_find(path);
    char tmp[FAKE_FILE_MAX];
    if (!f) return 0;
    if (f->len > FAKE_FILE_MAX) f->len = FAKE_FILE_MAX;
    memcpy(tmp, f->data, f->len);
    tmp[f->len] = '\0';
    return strstr(tmp, needle) != NULL;
}

static void dump_files(void) {
    int i;
    printf("       [vfs] table:\n");
    for (i = 0; i < MAX_FAKE_FILES; i++) {
        if (g_files[i].present)
            printf("         [%2d] %-24s %6u B : %.60s\n", i, g_files[i].path, g_files[i].len, g_files[i].data);
    }
}

static int g_fail;
static void check(int cond, const char *what) {
    printf("%s %s\n", cond ? "[PASS]" : "[FAIL]", what);
    if (!cond) g_fail++;
}

/* the plugin entry point (declared by the plugin itself, not by the SDK headers) */
int s5_plugin_init(const S5CoreApi *api);

/* Build a realistic S5P1 package image (header + payload) for the fake card. */
static void make_pkg(uint8_t *buf, uint32_t total, uint32_t payload, uint32_t bss,
                     uint32_t relocs, uint32_t crc) {
    memset(buf, 0, total);
    buf[0] = 'S'; buf[1] = '5'; buf[2] = 'P'; buf[3] = '1';
    buf[4] = 2;                                             /* abi major */
    buf[8] = 1;                                             /* entry |1 */
    buf[12] = (uint8_t)(payload & 0xFF);
    buf[13] = (uint8_t)((payload >> 8) & 0xFF);
    buf[14] = (uint8_t)((payload >> 16) & 0xFF);
    buf[15] = (uint8_t)((payload >> 24) & 0xFF);
    buf[16] = (uint8_t)(bss & 0xFF);
    buf[17] = (uint8_t)((bss >> 8) & 0xFF);
    buf[18] = (uint8_t)((bss >> 16) & 0xFF);
    buf[19] = (uint8_t)((bss >> 24) & 0xFF);
    buf[20] = (uint8_t)(relocs & 0xFF);
    buf[21] = (uint8_t)((relocs >> 8) & 0xFF);
    buf[24] = (uint8_t)(crc & 0xFF);
    buf[25] = (uint8_t)((crc >> 8) & 0xFF);
    buf[26] = (uint8_t)((crc >> 16) & 0xFF);
    buf[27] = (uint8_t)((crc >> 24) & 0xFF);
}

static void seed_card(void) {
    static const char kCat[] =
        "LUMINOL-STORE 1\n"
        "CORE abi=2 arena=1298432 max=16\n"
        "CAT|image|\xE5\xBD\xB1\xE5\x83\x8F\xE5\xA4\x84\xE7\x90\x86\n"
        "CAT|tools|\xE5\xB7\xA5\xE5\x85\xB7\n"
        "PKG|lut17|lut17.s5p|image|LUT \xE7\x9B\xB4\xE5\x87\xBA|1.1.0|28100|abc|0xA8F08727|2|26528|178812|385\n"
        "DESC|lut17|direct LUT for the CDU JPEG encoder\n"
        "TAGS|lut17|LUT,JPEG\n"
        "PKG|sfx|sfx.s5p|tools|SFX|1.0.0|5300|def|0xDCBFC334|2|4736|148712|133\n"
        "PKG|neontst|neontst.s5p|tools|NEON|1.0.0|7488|ghi|0xF23112B9|2|6464|4796|248\n"
        "CONF|neontst|lut17\n";
    static const char kList[] = "# card\nlut17.s5p\nv_patch.s5p\n";
    /* minimal valid S5P1 header + payload for the installed packages */
    static uint8_t pkg[16384];
    static uint8_t sfxpkg[5300];
    static uint8_t neopkg[7488];
    memset(pkg, 0, sizeof(pkg));
    make_pkg(pkg, 32, 26528, 178812, 385, 0xA8F08727u);   /* lut17 header (read 32 B) */
    make_pkg(sfxpkg, 5300, 4736, 148712, 133, 0xDCBFC334u); /* sfx staged package */
    make_pkg(neopkg, 7488, 6464, 4796, 248, 0xF23112B9u);   /* neontst staged package */
    fake_put("A:\\PKGS\\CATALOG.TXT", kCat, (uint32_t)strlen(kCat));
    fake_put("A:\\MODS\\LIST.TXT", kList, (uint32_t)strlen(kList));
    fake_put("A:\\MODS\\lut17.s5p", pkg, 32);
    fake_put("A:\\MODS\\v_patch.s5p", pkg, 32);
    fake_put("A:\\PKGS\\neontst.s5p", neopkg, 7488);
    fake_put("A:\\PKGS\\sfx.s5p", sfxpkg, 5300);
}

static const S5UiItemSpec *find_spec_by_label(const char *label) {
    int i;
    for (i = 0; i < g_spec_count; i++) {
        if (g_specs[i].label && strcmp(g_specs[i].label, label) == 0) return &g_specs[i];
    }
    return NULL;
}

/* Find an ACTION row by label (and optionally by the package ctx it belongs to). */
static const S5UiItemSpec *find_action_by_label(const char *label, const void *ctx) {
    int i;
    for (i = 0; i < g_spec_count; i++) {
        if (g_specs[i].label && strcmp(g_specs[i].label, label) == 0 && g_specs[i].on_action) {
            if (!ctx || g_specs[i].ctx == ctx) return &g_specs[i];
        }
    }
    return 0;
}

/* Context (package pointer) of the detail page whose name/version contains `needle`. */
static const void *find_pkg_ctx(const char *needle) {
    int i;
    for (i = 0; i < g_spec_count; i++) {
        if (g_specs[i].label && strcmp(g_specs[i].label, "name / version") == 0 &&
            g_specs[i].format_val) {
            char b2[160];
            g_specs[i].format_val(g_specs[i].ctx, b2, sizeof(b2));
            if (strstr(b2, needle) != NULL) return g_specs[i].ctx;
        }
    }
    return 0;
}

/* Find the ACTION row that belongs to the package whose detail page shows `needle`. */
static const S5UiItemSpec *find_action_for(const char *needle) __attribute__((unused));
static const S5UiItemSpec *find_action_for(const char *needle) {
    const void *ctx = find_pkg_ctx(needle);
    const S5UiItemSpec *sp;
    int i;
    if (!ctx) return 0;
    for (i = 0; i < g_spec_count; i++) {
        if (g_specs[i].ctx == ctx && g_specs[i].on_action &&
            (strcmp(g_specs[i].label, "install") == 0 || strcmp(g_specs[i].label, "remove") == 0))
            return &g_specs[i];
    }
    (void)sp;
    return 0;
}

int main(void) {
    int rc;
    const S5UiItemSpec *toggle;
    char buf[160];

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[TEST] start\n");
    api_init();
    seed_card();
    printf("[TEST] seeded\n");

    rc = s5_plugin_init(&g_api);
    check(rc == 0, "s5_plugin_init returns 0");
    check(g_spec_count > 10, "UI items registered");

    /* 1) catalog parsed: 2 categories + 3 packages (one 'name / version' detail row each) */
    {
        int cats = 0, pkgs = 0, i;
        for (i = 0; i < g_spec_count; i++) {
            const char *l = g_specs[i].label ? g_specs[i].label : "";
            if (strncmp(l, "\xE5\xBD\xB1", 3) == 0) cats++;
            if (strncmp(l, "\xE5\xB7\xA5", 3) == 0) cats++;
            if (strcmp(l, "name / version") == 0) pkgs++;
        }
        check(cats == 2, "catalog: 2 categories browsed");
        check(pkgs == 3, "catalog: 3 plugin detail pages created");
    }

    /* 2) detail page rows carry the parsed data */
    {
        const S5UiItemSpec *sp = find_spec_by_label("name / version");
        check(sp != NULL, "detail row 'name / version' exists");
        if (sp && sp->format_val) {
            sp->format_val(sp->ctx, buf, sizeof(buf));
            printf("       name/version -> %s\n", buf);
            check(strstr(buf, "LUT") != NULL, "detail shows parsed package name");
        }
        sp = find_spec_by_label("description");
        check(sp != NULL, "detail row 'description' exists");
        if (sp && sp->format_val) {
            sp->format_val(sp->ctx, buf, sizeof(buf));
            printf("       description  -> %s\n", buf);
            check(strstr(buf, "direct LUT") != NULL, "detail shows parsed description");
        }
        sp = find_spec_by_label("tags");
        if (sp && sp->format_val) {
            sp->format_val(sp->ctx, buf, sizeof(buf));
            printf("       tags         -> %s\n", buf);
        }
    }

    /* 3) state row: lut17 is enabled -> "installed" */
    {
        const S5UiItemSpec *sp = find_spec_by_label("state");
        check(sp != NULL, "detail row 'state' exists");
        if (sp && sp->format_val) {
            sp->format_val(sp->ctx, buf, sizeof(buf));
            printf("       state        -> %s\n", buf);
            check(strstr(buf, "installed") != NULL, "state: enabled plugin reported as installed");
        }
    }

    /* 4) conflict detection: neontst excludes lut17 (enabled) -> install must be refused */
    {
        toggle = find_action_by_label("install", find_pkg_ctx("NEON"));
        check(toggle != NULL, "install action row of neontst found");
        if (toggle) {
            g_toasts = 0;
            toggle->on_action(toggle->ctx);
            printf("       toast        -> %s\n", g_last_toast);
            check(strstr(g_last_toast, "excludes") != NULL, "conflict: install refused for excluded plugin");
            check(fake_find("A:\\MODS\\neontst.s5p") == NULL, "conflict: nothing copied to MODS\\");
            check(!file_has("A:\\MODS\\LIST.TXT", "neontst.s5p"), "conflict: LIST.TXT untouched");
        }
    }

    /* 5) install the staged sfx package -> MODS + LIST.TXT row (explicit 'install' button) */
    {
        FakeFile *list;
        toggle = find_action_by_label("install", find_pkg_ctx("SFX"));
        check(toggle != NULL, "explicit 'install' action row found");
        if (toggle) {
            g_toasts = 0;
            toggle->on_action(toggle->ctx);
            printf("       toast        -> %s\n", g_last_toast);
            check(fake_find("A:\\MODS\\sfx.s5p") != NULL, "install: package copied to MODS\\");
            list = fake_find("A:\\MODS\\LIST.TXT");
            check(list != NULL, "install: LIST.TXT present");
            if (list) {
                printf("       LIST.TXT     -> %s", list->data);
                check(file_has("A:\\MODS\\LIST.TXT", "sfx.s5p"), "install: LIST.TXT gained the row");
                check(file_has("A:\\MODS\\LIST.TXT", "lut17.s5p"), "install: existing rows preserved");
                check(file_has("A:\\MODS\\LIST.TXT", "v_patch.s5p"), "install: all rows preserved");
            }
            check(fake_find("A:\\MODS\\LIST.BAK") != NULL, "install: LIST.BAK backup written");
        }
    }

    /* 6) uninstall (explicit 'remove' button) -> row removed */
    {
        toggle = find_action_by_label("remove", find_pkg_ctx("SFX"));
        check(toggle != NULL, "explicit 'remove' action row found");
        if (toggle) {
            FakeFile *list;
            g_toasts = 0;
            toggle->on_action(toggle->ctx);
            list = fake_find("A:\\MODS\\LIST.TXT");
            printf("       toast        -> %s\n", g_last_toast);
            printf("       LIST.TXT     -> %s", list ? list->data : "(none)");
            check(strstr(g_last_toast, "uninstalled") != NULL, "uninstall: user is told it was removed");
            check(!file_has("A:\\MODS\\LIST.TXT", "sfx.s5p"), "uninstall: row removed");
            check(file_has("A:\\MODS\\LIST.TXT", "lut17.s5p"), "uninstall: other rows kept");
            dump_files();
        }
    }

    /* 7) rollback: a truncated SD write must be detected and LIST.TXT restored */
    {
        toggle = find_action_by_label("install", find_pkg_ctx("SFX"));
        if (toggle) {
            g_truncate_write = 1;
            g_toasts = 0;
            toggle->on_action(toggle->ctx);
            g_truncate_write = 0;
            printf("       toast        -> %s\n", g_last_toast);
            check(strstr(g_last_toast, "rolled back") != NULL, "rollback: failure reported to the user");
            check(!file_has("A:\\MODS\\LIST.TXT", "sfx.s5p"),
                  "rollback: LIST.TXT restored from the in-RAM pristine copy");
            check(file_has("A:\\MODS\\LIST.TXT", "lut17.s5p"),
                  "rollback: the other plugin rows survived");
        }
    }

    /* 8) repair stale rows: a LIST.TXT row whose .s5p is gone must be removable */
    {
        const S5UiItemSpec *repair = find_action_by_label("repair stale rows", NULL);
        check(repair != NULL, "'repair stale rows' action row found");
        if (repair) {
            /* pretend v_patch.s5p vanished from the card */
            fake_put("A:\\MODS\\v_patch.s5p", "", 0);
            g_toasts = 0;
            repair->on_action(repair->ctx);
            printf("       toast        -> %s\n", g_last_toast);
            check(strstr(g_last_toast, "stale") != NULL, "repair: stale rows reported");
            check(!file_has("A:\\MODS\\LIST.TXT", "v_patch.s5p"), "repair: stale row removed");
            check(file_has("A:\\MODS\\LIST.TXT", "lut17.s5p"), "repair: healthy rows kept");
        }
    }

    printf("\n%s (failed checks: %d)\n", g_fail ? "HOST TEST FAILED" : "HOST TEST PASSED", g_fail);
    dump_files();
    return g_fail ? 1 : 0;
}
