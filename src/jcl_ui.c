#include "jcl_ui.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "freertos/task.h"
#include "jcl_esp_base.h"
#include "jcl_json.h"
#include "jcl_peers.h"
#include "jcl_settings.h"
#include "jcl_status.h"
#include "jcl_no_heap.h"

#if defined(__has_include)
#if __has_include("jcl_config.h") /* the project's overrides */
#include "jcl_config.h"
#endif
#endif

static const char *TAG = "ui";

#define TICK_MS          20
#define LONG_MS          600
#define FACTORY_WARN_MS  3000
#define FACTORY_RESET_MS 10000
#define TAP_SLOP         25
#define SWIPE_MIN        40
#define IDLE_BACK_MS     30000
#define TOAST_MS         2500
#define DIM_PCT          10    /* idle screens */
#define BLACKOUT_PEEK_MS 30000 /* blackout: screens shown after an input */
#define BRIGHT           16 /* LED, 0..255 */
/* bytes; ~1.9 KB measured peak */
#ifndef JCL_UI_STACK
#define JCL_UI_STACK 4096
#endif

typedef enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK, EV_PAGE_NEXT, EV_PAGE_PREV, EV_TAP } ev_t;
typedef enum { S_STATUS, S_MENU, S_GROUP, S_EDIT, S_CONFIRM, S_PEERS } scr_t;

static const jcl_ui_cfg_t *s_cfg;
static StackType_t         s_stack[JCL_UI_STACK];
static StaticTask_t        s_task;

/* s_flags. The screen state itself is JCL_ST_SCREEN_ON in the status register. */
#define UI_F_TOUCH       (1u << 0) /* a touch panel is present           */
#define UI_F_TOAST_ALERT (1u << 1) /* current toast is an error          */
#define UI_F_CHANGED     (1u << 2) /* settings changed (any task sets it) */

static volatile uint8_t            s_flags;

/* clang-format off */
static inline bool ui_has(uint8_t f)          { return __atomic_load_n(&s_flags, __ATOMIC_RELAXED) & f; }
static inline void ui_set(uint8_t f)          { __atomic_fetch_or(&s_flags, f, __ATOMIC_RELAXED); }
static inline void ui_clear(uint8_t f)        { __atomic_fetch_and(&s_flags, (uint8_t)~f, __ATOMIC_RELAXED); }
static inline bool ui_take(uint8_t f)         { return __atomic_fetch_and(&s_flags, (uint8_t)~f, __ATOMIC_RELAXED) & f; }
static inline bool screen_on(void)            { return jcl_status_has(JCL_ST_SCREEN_ON); }
/* clang-format on */

static EXT_RAM_BSS_ATTR jcl_view_t s_view; /* PSRAM where the board has it */
static uint8_t                     s_scr;  /* scr_t */
static int8_t                      s_page, s_sel;
static const char                 *s_groups[16];
static int8_t                      s_n_groups, s_group;
static const jcl_setting_t        *s_items[JCL_SETTINGS_MAX];
static int8_t                      s_n_items;
static const jcl_setting_t        *s_edit;
static int32_t                     s_vals[JCL_VIEW_ROWS];
static int8_t                      s_n_vals;

/*
 * Another node (jcl_peers): the menus are this node's table (same firmware),
 * the values are the other node's, fetched while its screens are open.
 */
#define REMOTE_POLL_MS 3000
typedef enum { OP_NONE, OP_FETCH, OP_SET, OP_IDENTIFY, OP_REBOOT } op_t;
static bool                     s_remote;
static jcl_peer_t               s_peer;
static EXT_RAM_BSS_ATTR int32_t s_rv[JCL_SETTINGS_MAX];
static uint32_t                 s_rhave[(JCL_SETTINGS_MAX + 31) / 32];
static bool                     s_rready;
static char                     s_rerr[48];
static uint8_t                  s_want, s_op; /* op_t: to start, in flight */
static int                      s_fetch_off;
static int64_t                  s_next_fetch;
static const jcl_setting_t     *s_set;
static int32_t                  s_set_v;

static int64_t                  s_last_input;
static int64_t                  s_peek_until; /* blackout: screens shown until then (after an input) */
static bool                     s_dimmed;     /* idle: screens at DIM_PCT */
static char                     s_toast[64];
static int64_t                  s_toast_until;
static volatile int64_t         s_identify_until;
static volatile uint8_t         s_change_src; /* jcl_set_src_t */
static volatile int8_t          s_change_idx = -1;

static int64_t                  now_ms(void) { return esp_timer_get_time() / 1000; }
static bool                     blackout(void) { return s_cfg->key_blackout && jcl_settings_int(s_cfg->key_blackout); }

static bool                     rhave(const jcl_setting_t *s) {
    int i = jcl_settings_index(s);
    return s_rhave[i / 32] & (1u << (i % 32));
}
static bool    avail(const jcl_setting_t *s) { return s_remote ? rhave(s) : jcl_settings_available(s); }
static int32_t cur_val(const jcl_setting_t *s) {
    return s_remote ? s_rv[jcl_settings_index(s)] : jcl_settings_get_int(s);
}

void jcl_ui_toast(const char *msg) {
    snprintf(s_toast, sizeof(s_toast), "%s", msg);
    ui_clear(UI_F_TOAST_ALERT);
    s_toast_until = now_ms() + TOAST_MS;
}

void        jcl_ui_identify(int seconds) { s_identify_until = esp_timer_get_time() + (int64_t)seconds * 1000000; }

static void on_settings(const uint32_t *changed, jcl_set_src_t src, void *ctx) {
    int first = -1;
    for (int i = 0; i < jcl_settings_count() && first < 0; i++) {
        if (changed[i / 32] & (1u << (i % 32))) first = i;
    }
    s_change_idx = (int8_t)first;
    s_change_src = (uint8_t)src;
    ui_set(UI_F_CHANGED);
}

/* ---- LED ----------------------------------------------------------- */

static void led(uint8_t r, uint8_t g, uint8_t b) {
    if (s_cfg->led) s_cfg->led(r, g, b);
}

static void led_update(uint32_t t, int held_ms) {
    if (!s_cfg->led) return;
    bool     slow = (t / 1000) % 2, fast = (t / 100) % 2;
    uint32_t st = jcl_status();
    if (held_ms >= FACTORY_WARN_MS) led(fast ? BRIGHT * 2 : 0, 0, 0);
    else if (st & JCL_ST_IDENTIFY) led(fast ? BRIGHT * 4 : 0, fast ? BRIGHT * 4 : 0, fast ? BRIGHT * 4 : 0);
    else if (!jcl_settings_int(s_cfg->key_led) || blackout()) led(0, 0, 0);
    else if (!(st & JCL_ST_ADOPTED)) led(0, 0, slow ? BRIGHT : 0);                  /* blue blink: unadopted */
    else if (!(st & JCL_ST_WIFI)) led(slow ? BRIGHT : 0, slow ? BRIGHT / 2 : 0, 0); /* amber: no wifi */
    else if (!(st & JCL_ST_SERVER)) led(0, slow ? BRIGHT : 0, slow ? BRIGHT : 0);   /* cyan: no server */
    else led(0, BRIGHT / 2, 0);                                                     /* green: all good */
}

/* ---- views --------------------------------------------------------- */

jcl_view_row_t *jcl_view_add(jcl_view_t *v, const char *label, uint8_t kind) {
    if (v->n_rows >= JCL_VIEW_ROWS) return &v->rows[JCL_VIEW_ROWS - 1];
    jcl_view_row_t *r = &v->rows[v->n_rows++];
    snprintf(r->label, sizeof(r->label), "%s", label);
    r->value[0] = 0;
    r->kind     = kind;
    r->level    = JCL_LVL_OK;
    r->icon     = 0;
    return r;
}

static void vvalue(jcl_view_row_t *r, uint8_t level, const char *fmt, va_list ap) {
    vsnprintf(r->value, sizeof(r->value), fmt, ap);
    r->level = level;
}

void jcl_view_value(jcl_view_row_t *r, uint8_t level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vvalue(r, level, fmt, ap);
    va_end(ap);
}

jcl_view_row_t *jcl_view_info(jcl_view_t *v, const char *label, uint8_t level, const char *fmt, ...) {
    jcl_view_row_t *r = jcl_view_add(v, label, JCL_ROW_INFO);
    va_list         ap;
    va_start(ap, fmt);
    vvalue(r, level, fmt, ap);
    va_end(ap);
    return r;
}

jcl_view_row_t *jcl_view_icon(jcl_view_t *v, uint8_t icon, const char *label, uint8_t level, const char *fmt, ...) {
    jcl_view_row_t *r = jcl_view_add(v, label, JCL_ROW_INFO);
    va_list         ap;
    va_start(ap, fmt);
    vvalue(r, level, fmt, ap);
    va_end(ap);
    r->icon = icon;
    return r;
}

static jcl_view_row_t *row(const char *label, uint8_t kind) { return jcl_view_add(&s_view, label, kind); }

static const char     *list_hint(void) {
    return ui_has(UI_F_TOUCH) ? "Tap to choose, swipe to scroll, tap the title to go back"
                                  : "Press: next      Hold: select";
}

static void build_status(void) {
    s_view.page    = s_page;
    s_view.n_pages = s_cfg->n_pages;
    s_view.sel     = -1;
    snprintf(s_view.hint, sizeof(s_view.hint), "%s",
             ui_has(UI_F_TOUCH) ? "Tap for settings, swipe sideways for more" : "Press: next page      Hold: settings");
    s_cfg->page(s_page, &s_view);
}

static void build_groups(void) {
    s_n_groups = 0;
    for (int i = 0; i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (!avail(s)) continue;
        bool seen = false;
        for (int g = 0; g < s_n_groups; g++) seen |= strcmp(s_groups[g], s->group) == 0;
        if (!seen && s_n_groups < 16) s_groups[s_n_groups++] = s->group;
    }
}

static void build_items(void) {
    s_n_items = 0;
    for (int i = 0; i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (avail(s) && strcmp(s->group, s_groups[s_group]) == 0) s_items[s_n_items++] = s;
    }
}

static bool locked(const jcl_setting_t *s) {
    return (s->flags & (JCL_SETF_NO_LOCAL | JCL_SETF_SECRET)) || s->type == JCL_SET_STR;
}

static void add_val(int32_t v) {
    for (int i = 0; i < s_n_vals; i++)
        if (s_vals[i] == v) return;
    if (s_n_vals < JCL_VIEW_ROWS - 1) s_vals[s_n_vals++] = v;
}

static void build_vals(void) {
    const jcl_setting_t *s   = s_edit;
    int32_t              cur = cur_val(s);
    s_n_vals                 = 0;
    if (s->type == JCL_SET_BOOL || s->type == JCL_SET_ENUM) {
        for (int32_t v = s->min; v <= s->max; v++) add_val(v);
    } else if (s->n_presets) {
        for (int i = 0; i < s->n_presets; i++) add_val(s->presets[i]);
        add_val(cur);
    } else {
        int32_t step = s->step > 0 ? s->step : 1;
        for (int k = -6; k <= 6; k++) {
            int64_t v = (int64_t)cur + (int64_t)k * step;
            if (v >= s->min && v <= s->max) add_val((int32_t)v);
        }
    }
    for (int i = 1; i < s_n_vals; i++) { /* sort */
        int32_t v = s_vals[i];
        int     j = i - 1;
        while (j >= 0 && s_vals[j] > v) {
            s_vals[j + 1] = s_vals[j];
            j--;
        }
        s_vals[j + 1] = v;
    }
}

static void build_view(void) {
    memset(&s_view, 0, sizeof(s_view));
    s_view.sel = s_sel;
    switch (s_scr) {
    case S_STATUS: build_status(); return;
    case S_MENU:
        snprintf(s_view.title, sizeof(s_view.title), "%s", s_remote ? s_peer.name : "Settings");
        row("< Back", JCL_ROW_BACK);
        if (s_remote) snprintf(s_view.corner, sizeof(s_view.corner), "other node");
        if (s_remote && !s_rready) {
            jcl_view_info(&s_view, s_rerr[0] ? s_rerr : "Loading...", s_rerr[0] ? JCL_LVL_BAD : JCL_LVL_OK, "%s", "");
            break;
        }
        for (int g = 0; g < s_n_groups; g++) row(s_groups[g], JCL_ROW_ITEM);
        if (!s_remote) row("Other nodes", JCL_ROW_ITEM);
        row("Identify (flash 10 s)", JCL_ROW_ITEM);
        row("Restart", JCL_ROW_ITEM);
        break;
    case S_GROUP:
        snprintf(s_view.title, sizeof(s_view.title), "%s", s_groups[s_group]);
        row("< Back", JCL_ROW_BACK);
        for (int i = 0; i < s_n_items; i++) {
            const jcl_setting_t *it = s_items[i];
            jcl_view_row_t      *r  = row(it->label, locked(it) ? JCL_ROW_LOCKED : JCL_ROW_ITEM);
            if (!s_remote) jcl_settings_format_current(it, r->value, sizeof(r->value));
            else if (it->type != JCL_SET_STR) jcl_settings_format(it, cur_val(it), r->value, sizeof(r->value));
        }
        if (s_remote) snprintf(s_view.corner, sizeof(s_view.corner), "%.23s", s_peer.name);
        break;
    case S_PEERS: {
        snprintf(s_view.title, sizeof(s_view.title), "Other nodes");
        row("< Back", JCL_ROW_BACK);
        jcl_peers_watch();
        jcl_peer_t p;
        for (int i = 0; s_view.n_rows < JCL_VIEW_ROWS && jcl_peers_get(i, &p); i++) row(p.name, JCL_ROW_ITEM);
        if (s_view.n_rows == 1) {
            jcl_view_info(&s_view, jcl_peers_settling() ? "Looking..." : "No other nodes online", JCL_LVL_OK, "%s", "");
        }
        break;
    }
    case S_EDIT: {
        snprintf(s_view.title, sizeof(s_view.title), "%s", s_edit->label);
        row("< Cancel", JCL_ROW_BACK);
        int32_t cur = cur_val(s_edit);
        for (int i = 0; i < s_n_vals; i++) {
            char v[40];
            jcl_settings_format(s_edit, s_vals[i], v, sizeof(v));
            jcl_view_row_t *r = row(v, JCL_ROW_ITEM);
            if (s_vals[i] == cur) snprintf(r->value, sizeof(r->value), "current");
        }
        if (s_edit->apply & JCL_SETA_REBOOT) snprintf(s_view.corner, sizeof(s_view.corner), "restarts");
        else if (s_remote) snprintf(s_view.corner, sizeof(s_view.corner), "%.23s", s_peer.name);
        s_view.corner_level = JCL_LVL_WARN;
        break;
    }
    case S_CONFIRM:
        snprintf(s_view.title, sizeof(s_view.title), "Restart%s%.18s?", s_remote ? " " : "",
                 s_remote ? s_peer.name : "");
        row("< Cancel", JCL_ROW_BACK);
        row("Restart now", JCL_ROW_ITEM);
        break;
    }
    snprintf(s_view.hint, sizeof(s_view.hint), "%s", list_hint());
}

/* ---- navigation ---------------------------------------------------- */

static void go(scr_t scr, int sel) {
    s_scr = scr;
    s_sel = sel;
}

/* One setting, in the transaction shared with the other connectors. */
static bool set_local(const jcl_setting_t *s, int32_t v, bool *reboot) {
    jcl_settings_txn_t *t = jcl_settings_txn_take();
    jcl_settings_begin(t);
    jcl_settings_set_int(t, s, v);
    bool ok = jcl_settings_commit(t, JCL_SRC_LOCAL, reboot);
    if (!ok) jcl_ui_toast(t->error ? t->error : "Failed");
    jcl_settings_txn_give();
    return ok;
}

static void commit_value(int32_t v) {
    bool reboot = false;
    if (!set_local(s_edit, v, &reboot)) {
        ui_set(UI_F_TOAST_ALERT);
    } else if (reboot) {
        jcl_ui_toast("Saved, restarting...");
        jcl_reboot_later(1500);
    } else {
        jcl_ui_toast("Saved");
    }
}

/* ---- another node --------------------------------------------------- */

static void fixed_text(const jcl_setting_t *s, int32_t v, char *buf, size_t cap) {
    int dec = s->type == JCL_SET_INT ? s->decimals : 0;
    if (dec > 9) dec = 9; /* int32 has no more digits; bounds the format width */
    if (!dec) {
        snprintf(buf, cap, "%ld", (long)v);
        return;
    }
    int32_t div = 1;
    for (int i = 0; i < dec; i++) div *= 10;
    int32_t a = v < 0 ? -v : v;
    char    t[24]; /* fits any int32 with up to 9 decimals: "-2147483648.0" style */
    snprintf(t, sizeof t, "%s%ld.%0*ld", v < 0 ? "-" : "", (long)(a / div), dec, (long)(a % div));
    strlcpy(buf, t, cap);
}

static void p_fetch(jw_t *w, void *ctx) {
    jw_kint(w, "o", s_fetch_off);
    jw_kbool(w, "v", true);
    jw_kint(w, "max", 1000);
}
static void p_set(jw_t *w, void *ctx) {
    char t[16];
    fixed_text(s_set, s_set_v, t, sizeof(t));
    jw_kstr(w, s_set->key, t);
}
static void p_identify(jw_t *w, void *ctx) { jw_kint(w, "seconds", 10); }

/* {"s":[{"k":"key","v":value},...],"next":N} (settings.page, values only). Returns next. */
static int  read_values(const char *js, size_t len) {
    const char *end = js + len, *p = js;
    while ((p = memmem(p, end - p, "{\"k\":\"", 6)) != NULL) {
        p += 6;
        const char *q = memchr(p, '"', end - p);
        if (!q || end - q < 6 || memcmp(q, "\",\"v\":", 6)) break;
        char key[40];
        snprintf(key, sizeof(key), "%.*s", (int)(q - p), p);
        const char *v = q + 6, *ve = v;
        if (*v == '"') { /* text: not shown here */
            for (ve = v + 1; ve < end && *ve != '"'; ve++)
                if (*ve == '\\') ve++;
        } else {
            while (ve < end && *ve != '}') ve++;
        }
        const jcl_setting_t *s = jcl_settings_find(key);
        char                 text[24];
        int32_t              n = 0;
        snprintf(text, sizeof(text), "%.*s", (int)(ve - v), v);
        if (s && (s->type == JCL_SET_STR || jcl_settings_parse(s, text, &n))) {
            int i   = jcl_settings_index(s);
            s_rv[i] = n;
            s_rhave[i / 32] |= 1u << (i % 32);
        }
        p = ve;
    }
    const char *nx = memmem(js, len, "],\"next\":", 9);
    return nx ? atoi(nx + 9) : -1;
}

static void remote_exit(void) {
    if (s_op) jcl_peer_end(); /* a late answer is dropped */
    s_op = s_want = OP_NONE;
    s_remote      = false;
    build_groups();
}

static void remote_enter(const jcl_peer_t *p) {
    s_peer    = *p;
    s_remote  = true;
    s_rready  = false;
    s_rerr[0] = 0;
    memset(s_rhave, 0, sizeof(s_rhave));
    s_n_groups  = 0;
    s_want      = OP_FETCH;
    s_fetch_off = 0;
}

/* From the UI loop: start what's wanted, finish what's in flight. True: redraw. */
static bool remote_tick(int64_t now) {
    if (!s_remote) return false;
    if (!s_op) {
        if (!s_want && (s_scr == S_MENU || s_scr == S_GROUP) && now >= s_next_fetch) {
            s_want      = OP_FETCH;
            s_fetch_off = 0;
        }
        if (!s_want) return false;
        static const char *const        methods[] = {"", "settings.page", "settings.text", "identify", "reboot"};
        static const jcl_peer_params_fn params[]  = {NULL, p_fetch, p_set, p_identify, NULL};
        const char                     *err       = jcl_peer_start(s_peer.id, methods[s_want], params[s_want], NULL, 0);
        if (err && !strcmp(err, "Busy, try again")) return false; /* the web page has the line: next tick */
        if (err) {
            if (s_want == OP_FETCH) {
                snprintf(s_rerr, sizeof(s_rerr), "%s", err);
                s_next_fetch = now + REMOTE_POLL_MS;
            } else {
                jcl_ui_toast(err);
                ui_set(UI_F_TOAST_ALERT);
            }
            s_want = OP_NONE;
            return true;
        }
        s_op   = s_want;
        s_want = OP_NONE;
        return false;
    }
    const char      *rsp;
    size_t           len;
    jcl_peer_state_t st = jcl_peer_poll(&rsp, &len);
    if (st == JCL_PEER_WAIT) return false;
    uint8_t op = s_op;
    char    msg[64];
    snprintf(msg, sizeof(msg), "%.*s", (int)len, rsp);
    int  next   = st == JCL_PEER_DONE && op == OP_FETCH ? read_values(rsp, len) : -1;
    bool reboot = st == JCL_PEER_DONE && op == OP_SET && strstr(msg, "\"reboot\":true");
    jcl_peer_end();
    s_op = OP_NONE;
    if (op == OP_FETCH) {
        if (st == JCL_PEER_DONE && next > s_fetch_off) { /* more pages */
            s_fetch_off = next;
            s_want      = OP_FETCH;
            return false;
        }
        s_next_fetch = now + REMOTE_POLL_MS;
        if (st == JCL_PEER_DONE) {
            s_rerr[0] = 0;
            s_rready  = true;
            build_groups();
            if (s_scr == S_GROUP) build_items();
        } else {
            snprintf(s_rerr, sizeof(s_rerr), "%.47s", msg);
            s_rready = false;
        }
        return true;
    }
    if (st != JCL_PEER_DONE) {
        jcl_ui_toast(msg);
        ui_set(UI_F_TOAST_ALERT);
    } else if (op == OP_SET) {
        snprintf(msg, sizeof(msg), reboot ? "Saved, %s restarts" : "Saved on %s", s_peer.name);
        jcl_ui_toast(msg);
        s_next_fetch = 0; /* show the new value */
    } else if (op == OP_REBOOT) {
        snprintf(msg, sizeof(msg), "%s restarts", s_peer.name);
        jcl_ui_toast(msg);
    }
    return true;
}

static void activate(void) {
    switch (s_scr) {
    case S_STATUS:
        build_groups();
        go(S_MENU, 1);
        break;
    case S_MENU: {
        int x = s_remote ? 0 : 1; /* the "Other nodes" row */
        if (s_sel == 0 && s_remote) {
            remote_exit();
            go(S_PEERS, 1);
        } else if (s_sel == 0) {
            go(S_STATUS, -1);
        } else if (s_remote && !s_rready) {
            break;
        } else if (s_sel <= s_n_groups) {
            s_group = s_sel - 1;
            build_items();
            go(S_GROUP, 1);
        } else if (x && s_sel == s_n_groups + 1) {
            jcl_peers_watch();
            go(S_PEERS, 1);
        } else if (s_sel == s_n_groups + x + 1) {
            if (s_remote) s_want = OP_IDENTIFY;
            else jcl_ui_identify(10);
        } else {
            go(S_CONFIRM, 0);
        }
        break;
    }
    case S_PEERS: {
        jcl_peer_t p;
        if (s_sel == 0) {
            go(S_MENU, s_n_groups + 1);
        } else if (jcl_peers_get(s_sel - 1, &p)) {
            remote_enter(&p);
            go(S_MENU, 0);
        }
        break;
    }
    case S_GROUP:
        if (s_sel == 0) {
            go(S_MENU, s_group + 1);
            break;
        }
        if (locked(s_items[s_sel - 1])) {
            jcl_ui_toast("Change this from the web page or the app");
            break;
        }
        s_edit = s_items[s_sel - 1];
        build_vals();
        {
            int32_t cur = cur_val(s_edit);
            int     sel = 1;
            for (int i = 0; i < s_n_vals; i++)
                if (s_vals[i] == cur) sel = i + 1;
            go(S_EDIT, sel);
        }
        break;
    case S_EDIT: {
        int item = 1;
        for (int i = 0; i < s_n_items; i++)
            if (s_items[i] == s_edit) item = i + 1;
        if (s_sel > 0 && s_remote) {
            s_set                            = s_edit;
            s_set_v                          = s_vals[s_sel - 1];
            s_rv[jcl_settings_index(s_edit)] = s_set_v; /* shown until the next fetch says otherwise */
            s_want                           = OP_SET;
        } else if (s_sel > 0) {
            commit_value(s_vals[s_sel - 1]);
        }
        go(S_GROUP, item);
        break;
    }
    case S_CONFIRM: {
        int restart_row = s_n_groups + (s_remote ? 2 : 3);
        if (s_sel == 1 && s_remote) {
            s_want = OP_REBOOT;
            go(S_MENU, restart_row);
        } else if (s_sel == 1) {
            jcl_ui_toast("Restarting...");
            jcl_reboot_later(800);
        } else {
            go(S_MENU, restart_row);
        }
        break;
    }
    }
}

static void back(void) {
    switch (s_scr) {
    case S_MENU:
        if (s_remote) {
            s_sel = 0;
            activate();
        } else {
            go(S_STATUS, -1);
        }
        break;
    case S_PEERS: go(S_MENU, s_n_groups + 1); break;
    case S_GROUP: go(S_MENU, s_group + 1); break;
    case S_EDIT:
        s_sel = 0;
        activate();
        break;
    case S_CONFIRM: go(S_MENU, s_n_groups + (s_remote ? 2 : 3)); break;
    default:        break;
    }
}

static void handle(ev_t ev, int x, int y) {
    build_view(); /* row count for the current screen */
    int n = s_view.n_rows, pages = s_cfg->n_pages > 0 ? s_cfg->n_pages : 1;
    if (s_scr == S_STATUS) {
        if (ev == EV_NEXT || ev == EV_PAGE_NEXT) s_page = (s_page + 1) % pages;
        else if (ev == EV_PREV || ev == EV_PAGE_PREV) s_page = (s_page + pages - 1) % pages;
        else if (ev == EV_OK || ev == EV_TAP) activate();
        return;
    }
    switch (ev) {
    case EV_NEXT: s_sel = (s_sel + 1) % n; break;
    case EV_PREV: s_sel = (s_sel + n - 1) % n; break;
    case EV_OK:   activate(); break;
    case EV_BACK: back(); break;
    case EV_TAP:  {
        const jcl_ui_display_t *d   = s_cfg->n_displays ? s_cfg->displays[0] : NULL;
        int                     hit = d && d->hit ? d->hit(&s_view, x, y) : -1;
        if (hit == -2) back();
        else if (hit >= 0) {
            s_sel = hit;
            activate();
        }
        break;
    }
    default: break;
    }
}

/* ---- task ------------------------------------------------------------ */

static void factory_reset(void) {
    ESP_LOGW(TAG, "factory reset");
    led(BRIGHT * 4, 0, 0);
    if (s_cfg->factory_reset) s_cfg->factory_reset();
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static void set_brightness(int pct) {
    for (int i = 0; i < s_cfg->n_displays; i++) {
        if (s_cfg->displays[i]->brightness) s_cfg->displays[i]->brightness(pct);
    }
}

static int  full_brightness(void) { return jcl_settings_int(s_cfg->key_brightness); }

static int  dim_brightness(void) { return full_brightness() < DIM_PCT ? full_brightness() : DIM_PCT; }

/* Screens on at full brightness. input: a button press or touch (in blackout, shows them for a while). */
static void wake(bool input) {
    s_last_input = now_ms();
    if (input) s_peek_until = s_last_input + BLACKOUT_PEEK_MS;
    if (!s_cfg->n_displays) return;
    if (screen_on()) {
        if (s_dimmed) set_brightness(full_brightness());
        s_dimmed = false;
        return;
    }
    jcl_status_set(JCL_ST_SCREEN_ON);
    s_dimmed = false;
    for (int i = 0; i < s_cfg->n_displays; i++) {
        const jcl_ui_display_t *d = s_cfg->displays[i];
        if (d->brightness) d->brightness(full_brightness());
        d->power(true);
    }
}

static void sleep_screen(void) {
    jcl_status_clear(JCL_ST_SCREEN_ON);
    for (int i = 0; i < s_cfg->n_displays; i++) s_cfg->displays[i]->power(false);
    if (s_remote) remote_exit();
    go(S_STATUS, -1);
}

static void apply_display_settings(void) {
    for (int i = 0; i < s_cfg->n_displays; i++) {
        const jcl_ui_display_t *d = s_cfg->displays[i];
        d->flip(jcl_settings_int(s_cfg->key_flip) != 0);
        if (screen_on() && d->brightness) d->brightness(s_dimmed ? dim_brightness() : full_brightness());
    }
}

static void ui_task(void *arg) {
    bool screen  = s_cfg->n_displays > 0;
    int  refresh = 0;
    for (int i = 0; i < s_cfg->n_displays; i++) {
        if (s_cfg->displays[i]->refresh_ms > refresh) refresh = s_cfg->displays[i]->refresh_ms;
    }
    if (refresh <= 0) refresh = 1000;
    int      held       = 0;
    bool     long_fired = false, press_wakes = false;
    bool     touching = false, touch_wakes = false;
    int      tx0 = 0, ty0 = 0, tx = 0, ty = 0;
    int64_t  t_down = 0, next_render = 0;
    uint32_t t     = 0;
    bool     dirty = true;
    s_last_input   = now_ms();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        t += TICK_MS;
        int64_t now = now_ms();
        ev_t    ev  = EV_NONE;
        int     ex = 0, ey = 0;

        /* button */
        bool    pressed = s_cfg->button_gpio >= 0 && gpio_get_level(s_cfg->button_gpio) == 0;
        if (pressed) {
            if (held == 0) press_wakes = screen && (!screen_on() || s_dimmed);
            held += TICK_MS;
            if (press_wakes) wake(true);
            else if (held >= LONG_MS && !long_fired) {
                long_fired = true;
                if (screen) ev = EV_OK;
            }
            if (held >= FACTORY_RESET_MS) factory_reset();
            if (held >= FACTORY_WARN_MS) dirty = true;
        } else if (held) {
            if (!press_wakes && !long_fired) {
                if (screen) {
                    ev = EV_NEXT;
                } else {
                    set_local(jcl_settings_find(s_cfg->key_led), !jcl_settings_int(s_cfg->key_led), NULL); /* LED */
                }
            }
            if (held >= FACTORY_WARN_MS) dirty = true;
            held       = 0;
            long_fired = false;
        }

        /* touch */
        if (ui_has(UI_F_TOUCH)) {
            int  x, y;
            bool down = s_cfg->touch_read(&x, &y);
            if (down && !touching) {
                touching    = true;
                touch_wakes = !screen_on() || s_dimmed;
                tx0 = tx = x;
                ty0 = ty = y;
                t_down   = now;
                wake(true);
            } else if (down) {
                tx = x;
                ty = y;
            } else if (touching) {
                touching = false;
                int dx = tx - tx0, dy = ty - ty0;
                if (jcl_settings_int(s_cfg->key_flip)) {
                    dx = -dx;
                    dy = -dy;
                }
                if (touch_wakes) {
                    /* the touch that woke the screen does nothing else */
                } else if (dx * dx + dy * dy < TAP_SLOP * TAP_SLOP) {
                    ev = now - t_down > 700 ? EV_OK : EV_TAP;
                    ex = tx0;
                    ey = ty0;
                } else if ((dy < 0 ? -dy : dy) > (dx < 0 ? -dx : dx)) {
                    if (dy <= -SWIPE_MIN) ev = EV_NEXT;
                    else if (dy >= SWIPE_MIN) ev = EV_PREV;
                } else {
                    if (dx <= -SWIPE_MIN) ev = EV_PAGE_NEXT;
                    else if (dx >= SWIPE_MIN) ev = EV_PAGE_PREV;
                }
            }
        }

        if (ev != EV_NONE) {
            wake(true);
            handle(ev, ex, ey);
            dirty = true;
        }

        if (ui_take(UI_F_CHANGED)) {
            apply_display_settings();
            const jcl_setting_t *s = jcl_settings_at(s_change_idx);
            if (s && s_change_src != JCL_SRC_LOCAL && screen_on() && !s_remote) {
                char msg[64];
                snprintf(msg, sizeof(msg), "%s changed from %s", s->label, jcl_settings_src_name(s_change_src));
                jcl_ui_toast(msg);
            }
            if (!s_remote) {
                build_groups();
                if (s_scr == S_GROUP) build_items();
            }
            dirty = true;
        }

        jcl_status_put(JCL_ST_IDENTIFY, esp_timer_get_time() < s_identify_until);
        led_update(t, held);
        if (!screen) continue;

        /*
         * Screens never turn off on their own (boards in enclosures have no
         * reachable button): idle, they dim; only blackout turns them off.
         */
        bool identify = jcl_status_has(JCL_ST_IDENTIFY);
        bool dark     = blackout() && !identify && now >= s_peek_until;
        if (dark && screen_on()) sleep_screen();
        else if (!dark && !screen_on()) wake(false);
        int  timeout = jcl_settings_int(s_cfg->key_timeout);
        bool dim     = timeout > 0 && now - s_last_input > (int64_t)timeout * 1000 && !identify;
        if (screen_on() && dim != s_dimmed) {
            s_dimmed = dim;
            set_brightness(dim ? dim_brightness() : full_brightness());
        }
        if (s_scr != S_STATUS && now - s_last_input > IDLE_BACK_MS) {
            if (s_remote) remote_exit();
            go(S_STATUS, -1);
            dirty = true;
        }
        if (remote_tick(now)) dirty = true;
        if (!screen_on()) continue;

        if (now >= next_render) dirty = true; /* live values */
        if (identify || s_toast_until > now - TICK_MS * 2) dirty = true;
        if (!dirty) continue;
        dirty       = false;
        next_render = now + refresh;

        build_view();
        if (held >= FACTORY_WARN_MS) {
            snprintf(s_view.toast, sizeof(s_view.toast), "Keep holding to factory reset: %d s",
                     (FACTORY_RESET_MS - held + 999) / 1000);
            s_view.toast_alert = 1;
        } else if (identify) {
            snprintf(s_view.toast, sizeof(s_view.toast), ">>> %s <<<", s_cfg->name ? s_cfg->name() : "");
            s_view.toast_alert = (t / 250) % 2;
        } else if (now < s_toast_until) {
            snprintf(s_view.toast, sizeof(s_view.toast), "%s", s_toast);
            s_view.toast_alert = ui_has(UI_F_TOAST_ALERT);
        }
        for (int i = 0; i < s_cfg->n_displays; i++) s_cfg->displays[i]->render(&s_view);
    }
}

void jcl_ui_start(const jcl_ui_cfg_t *cfg) {
    s_cfg = cfg;
    if (cfg->touch_read) ui_set(UI_F_TOUCH);
    s_sel = -1;
    jcl_status_put(JCL_ST_SCREEN_ON, cfg->n_displays > 0);
    build_groups();
    jcl_settings_subscribe(on_settings, NULL);
    xTaskCreateStatic(ui_task, "ui", JCL_UI_STACK, NULL, 3, s_stack, &s_task);
}
