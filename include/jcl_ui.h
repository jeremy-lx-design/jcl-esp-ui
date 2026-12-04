/*
 * jcl-esp-ui: on-device UI engine. Status pages come from the application,
 * menus are generated from jcl-settings, and edits go through
 * jcl_settings_commit like every other connector. Inputs: a button (short =
 * next, long = select, 10 s = factory reset) and/or touch (tap, swipe).
 * Outputs: any displays implementing jcl_ui_display_t, and a status LED.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "jcl_view.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*render)(const jcl_view_t *v);
    void (*power)(bool on);
    void (*brightness)(int pct);                   /* NULL if not adjustable */
    void (*flip)(bool flip);
    int (*hit)(const jcl_view_t *v, int x, int y); /* row at a touch point, -2 = header; NULL if no touch */
    int refresh_ms;                                /* live values refresh (1000; 500 to cycle 2-line text) */
} jcl_ui_display_t;

typedef struct {
    const jcl_ui_display_t *displays[2];
    int                     n_displays;
    bool (*touch_read)(int *x, int *y);           /* NULL: no touch */
    int button_gpio;                              /* -1: none (active low) */
    void (*led)(uint8_t r, uint8_t g, uint8_t b); /* NULL: no status LED; colours follow jcl_status() */
    int n_pages;
    void (*page)(int page, jcl_view_t *v);        /* status page: title, corner, rows */
    const char *(*name)(void);                    /* shown while identifying */
    void (*factory_reset)(void);                  /* erase stored state; the restart follows */
    /*
     * settings keys (jcl-settings). key_timeout: seconds of no input before the
     * screens dim (0 = never); they never turn off on their own. key_blackout
     * (optional, bool): screens and LED off; an input shows the screens for 30 s.
     */
    const char *key_led, *key_brightness, *key_timeout, *key_flip, *key_blackout;
} jcl_ui_cfg_t;

/* Start the UI task. cfg must stay valid. */
void            jcl_ui_start(const jcl_ui_cfg_t *cfg);

/* Make the device easy to spot: LED blinks white, screens flash. */
void            jcl_ui_identify(int seconds);

/* Short message on the screens (no-op without one). */
void            jcl_ui_toast(const char *msg);

/* Append a row to a view (for status page builders). */
jcl_view_row_t *jcl_view_add(jcl_view_t *v, const char *label, uint8_t kind);

/* Set a row's value, printf style; level: JCL_LVL_*. */
void jcl_view_value(jcl_view_row_t *r, uint8_t level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* Append an info row with a value. */
jcl_view_row_t *jcl_view_info(jcl_view_t *v, const char *label, uint8_t level, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

/* Same, with an icon (jcl_icon_t from jcl-fonts) shown instead of the label where the display can. */
jcl_view_row_t *jcl_view_icon(jcl_view_t *v, uint8_t icon, const char *label, uint8_t level, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

#ifdef __cplusplus
}
#endif
