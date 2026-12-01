#include "jcl_ui.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jcl_esp_base.h"
#include "jcl_settings.h"
#include "jcl_status.h"
#include "jcl_no_heap.h"

static const char *TAG = "ui";

#define TICK_MS          20
#define LONG_MS          600
#define FACTORY_WARN_MS  3000
#define FACTORY_RESET_MS 10000
#define TAP_SLOP         25
#define SWIPE_MIN        40
#define IDLE_BACK_MS     30000
#define TOAST_MS         2500
#define BRIGHT           16   /* LED, 0..255 */
#define UI_STACK         4096 /* bytes; ~1.9 KB measured peak */

typedef enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK, EV_PAGE_NEXT, EV_PAGE_PREV, EV_TAP } ev_t;
typedef enum { S_STATUS, S_MENU, S_GROUP, S_EDIT, S_CONFIRM } scr_t;

static const jcl_ui_cfg_t *s_cfg;
static StackType_t         s_stack[UI_STACK];
static StaticTask_t        s_task;

/* s_flags. The screen state itself is JCL_ST_SCREEN_ON in the status register. */
#define UI_F_TOUCH       (1u << 0) /* a touch panel is present           */
#define UI_F_TOAST_ALERT (1u << 1) /* current toast is an error          */
#define UI_F_CHANGED     (1u << 2) /* settings changed (any task sets it) */

static volatile uint8_t     s_flags;

/* clang-format off */
static inline bool ui_has(uint8_t f)          { return __atomic_load_n(&s_flags, __ATOMIC_RELAXED) & f; }
static inline void ui_set(uint8_t f)          { __atomic_fetch_or(&s_flags, f, __ATOMIC_RELAXED); }
static inline void ui_clear(uint8_t f)        { __atomic_fetch_and(&s_flags, (uint8_t)~f, __ATOMIC_RELAXED); }
static inline bool ui_take(uint8_t f)         { return __atomic_fetch_and(&s_flags, (uint8_t)~f, __ATOMIC_RELAXED) & f; }
static inline bool screen_on(void)            { return jcl_status_has(JCL_ST_SCREEN_ON); }
/* clang-format on */

static jcl_view_t           s_view;
static uint8_t              s_scr; /* scr_t */
static int8_t               s_page, s_sel;
static const char          *s_groups[16];
static int8_t               s_n_groups, s_group;
static const jcl_setting_t *s_items[JCL_SETTINGS_MAX];
static int8_t               s_n_items;
static const jcl_setting_t *s_edit;
static int32_t              s_vals[JCL_VIEW_ROWS];
static int8_t               s_n_vals;

static int64_t              s_last_input;
static char                 s_toast[64];
static int64_t              s_toast_until;
static volatile int64_t     s_identify_until;
static volatile uint8_t     s_change_src; /* jcl_set_src_t */
static volatile int8_t      s_change_idx = -1;

static int64_t              now_ms(void) { return esp_timer_get_time() / 1000; }

void                        jcl_ui_toast(const char *msg) {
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
    else if (!jcl_settings_int(s_cfg->key_led)) led(0, 0, 0);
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
        if (!jcl_settings_available(s)) continue;
        bool seen = false;
        for (int g = 0; g < s_n_groups; g++) seen |= strcmp(s_groups[g], s->group) == 0;
        if (!seen && s_n_groups < 16) s_groups[s_n_groups++] = s->group;
    }
}

static void build_items(void) {
    s_n_items = 0;
    for (int i = 0; i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (jcl_settings_available(s) && strcmp(s->group, s_groups[s_group]) == 0) s_items[s_n_items++] = s;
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
    int32_t              cur = jcl_settings_get_int(s);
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
        snprintf(s_view.title, sizeof(s_view.title), "Settings");
        row("< Back", JCL_ROW_BACK);
        for (int g = 0; g < s_n_groups; g++) row(s_groups[g], JCL_ROW_ITEM);
        row("Identify (flash 10 s)", JCL_ROW_ITEM);
        row("Restart", JCL_ROW_ITEM);
        break;
    case S_GROUP:
        snprintf(s_view.title, sizeof(s_view.title), "%s", s_groups[s_group]);
        row("< Back", JCL_ROW_BACK);
        for (int i = 0; i < s_n_items; i++) {
            jcl_view_row_t *r = row(s_items[i]->label, locked(s_items[i]) ? JCL_ROW_LOCKED : JCL_ROW_ITEM);
            jcl_settings_format_current(s_items[i], r->value, sizeof(r->value));
        }
        break;
    case S_EDIT: {
        snprintf(s_view.title, sizeof(s_view.title), "%s", s_edit->label);
        row("< Cancel", JCL_ROW_BACK);
        int32_t cur = jcl_settings_get_int(s_edit);
        for (int i = 0; i < s_n_vals; i++) {
            char v[40];
            jcl_settings_format(s_edit, s_vals[i], v, sizeof(v));
            jcl_view_row_t *r = row(v, JCL_ROW_ITEM);
            if (s_vals[i] == cur) snprintf(r->value, sizeof(r->value), "current");
        }
        if (s_edit->apply & JCL_SETA_REBOOT) snprintf(s_view.corner, sizeof(s_view.corner), "restarts");
        s_view.corner_level = JCL_LVL_WARN;
        break;
    }
    case S_CONFIRM:
        snprintf(s_view.title, sizeof(s_view.title), "Restart?");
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

static void commit_value(int32_t v) {
    static jcl_settings_txn_t t; /* ui task only */
    jcl_settings_begin(&t);
    jcl_settings_set_int(&t, s_edit, v);
    bool reboot = false;
    if (!jcl_settings_commit(&t, JCL_SRC_LOCAL, &reboot)) {
        jcl_ui_toast(t.error ? t.error : "Failed");
        ui_set(UI_F_TOAST_ALERT);
    } else if (reboot) {
        jcl_ui_toast("Saved, restarting...");
        jcl_reboot_later(1500);
    } else {
        jcl_ui_toast("Saved");
    }
}

static void activate(void) {
    switch (s_scr) {
    case S_STATUS:
        build_groups();
        go(S_MENU, 1);
        break;
    case S_MENU:
        if (s_sel == 0) go(S_STATUS, -1);
        else if (s_sel <= s_n_groups) {
            s_group = s_sel - 1;
            build_items();
            go(S_GROUP, 1);
        } else if (s_sel == s_n_groups + 1) jcl_ui_identify(10);
        else go(S_CONFIRM, 0);
        break;
    case S_GROUP:
        if (s_sel == 0) {
            go(S_MENU, s_group + 1);
            break;
        }
        if (locked(s_items[s_sel - 1])) {
            jcl_ui_toast("Change this from the desktop app");
            break;
        }
        s_edit = s_items[s_sel - 1];
        build_vals();
        {
            int32_t cur = jcl_settings_get_int(s_edit);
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
        if (s_sel > 0) commit_value(s_vals[s_sel - 1]);
        go(S_GROUP, item);
        break;
    }
    case S_CONFIRM:
        if (s_sel == 1) {
            jcl_ui_toast("Restarting...");
            jcl_reboot_later(800);
        } else go(S_MENU, s_n_groups + 2);
        break;
    }
}

static void back(void) {
    switch (s_scr) {
    case S_MENU:  go(S_STATUS, -1); break;
    case S_GROUP: go(S_MENU, s_group + 1); break;
    case S_EDIT:
        s_sel = 0;
        activate();
        break;
    case S_CONFIRM: go(S_MENU, s_n_groups + 2); break;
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

static void wake(void) {
    s_last_input = now_ms();
    if (screen_on() || !s_cfg->n_displays) return;
    jcl_status_set(JCL_ST_SCREEN_ON);
    for (int i = 0; i < s_cfg->n_displays; i++) {
        const jcl_ui_display_t *d = s_cfg->displays[i];
        if (d->brightness) d->brightness(jcl_settings_int(s_cfg->key_brightness));
        d->power(true);
    }
}

static void sleep_screen(void) {
    jcl_status_clear(JCL_ST_SCREEN_ON);
    for (int i = 0; i < s_cfg->n_displays; i++) s_cfg->displays[i]->power(false);
    go(S_STATUS, -1);
}

static void apply_display_settings(void) {
    for (int i = 0; i < s_cfg->n_displays; i++) {
        const jcl_ui_display_t *d = s_cfg->displays[i];
        d->flip(jcl_settings_int(s_cfg->key_flip) != 0);
        if (screen_on() && d->brightness) d->brightness(jcl_settings_int(s_cfg->key_brightness));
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
            if (held == 0) press_wakes = screen && !screen_on();
            held += TICK_MS;
            if (press_wakes) wake();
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
                    static jcl_settings_txn_t tl; /* toggle the LED */
                    jcl_settings_begin(&tl);
                    jcl_settings_set_int(&tl, jcl_settings_find(s_cfg->key_led), !jcl_settings_int(s_cfg->key_led));
                    jcl_settings_commit(&tl, JCL_SRC_LOCAL, NULL);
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
                touch_wakes = !screen_on();
                tx0 = tx = x;
                ty0 = ty = y;
                t_down   = now;
                wake();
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
            wake();
            handle(ev, ex, ey);
            dirty = true;
        }

        if (ui_take(UI_F_CHANGED)) {
            apply_display_settings();
            const jcl_setting_t *s = jcl_settings_at(s_change_idx);
            if (s && s_change_src != JCL_SRC_LOCAL && screen_on()) {
                static const char *const srcs[] = {"boot", "app (BLE)", "app (MQTT)", "here", "OSC"};
                char                     msg[64];
                snprintf(msg, sizeof(msg), "%s changed from %s", s->label, srcs[s_change_src]);
                jcl_ui_toast(msg);
            }
            build_groups();
            if (s_scr == S_GROUP) build_items();
            dirty = true;
        }

        jcl_status_put(JCL_ST_IDENTIFY, esp_timer_get_time() < s_identify_until);
        led_update(t, held);
        if (!screen) continue;

        bool identify = jcl_status_has(JCL_ST_IDENTIFY);
        if (identify && !screen_on()) wake();
        int timeout = jcl_settings_int(s_cfg->key_timeout);
        if (screen_on() && timeout > 0 && now - s_last_input > (int64_t)timeout * 1000 && !identify) sleep_screen();
        if (s_scr != S_STATUS && now - s_last_input > IDLE_BACK_MS) {
            go(S_STATUS, -1);
            dirty = true;
        }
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
    xTaskCreateStatic(ui_task, "ui", UI_STACK, NULL, 3, s_stack, &s_task);
}
