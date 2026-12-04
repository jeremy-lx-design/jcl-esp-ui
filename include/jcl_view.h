/*
 * What a screen shows, independent of the display: a title, a status corner
 * and a list of rows. The UI engine (ui.c) builds one; each display renders
 * it its own way (536x240 AMOLED, 320x240 LCD, 2- or 4-line OLED, ...).
 */
#pragma once

#include <stdint.h>

#define JCL_VIEW_ROWS 28

typedef enum {
    JCL_ROW_INFO,   /* label: value, not selectable */
    JCL_ROW_ITEM,   /* selectable */
    JCL_ROW_BACK,   /* "< Back" */
    JCL_ROW_LOCKED, /* selectable, but changed elsewhere (shown dimmed) */
} jcl_row_kind_t;

typedef enum { JCL_LVL_OK, JCL_LVL_WARN, JCL_LVL_BAD } jcl_level_t;

typedef struct {
    char    label[28];
    char    value[26]; /* 25 chars: the most a display shows (AMOLED: 300 px) */
    uint8_t kind;      /* jcl_row_kind_t */
    uint8_t level;     /* value colour, jcl_level_t */
    uint8_t icon;      /* jcl_icon_t (jcl-fonts); 0 = none. Graphic displays show it instead of the label */
} jcl_view_row_t;

typedef struct {
    char           title[28];
    char           corner[24]; /* top right: "Wi-Fi MQTT" ... */
    uint8_t        corner_level;
    jcl_view_row_t rows[JCL_VIEW_ROWS];
    int            n_rows;
    int            sel;         /* selected row, -1 = none (status pages) */
    char           hint[64];
    char           toast[64];   /* overlay message, empty = none */
    uint8_t        toast_alert; /* draw the toast in red / flashing */
    uint8_t        page, n_pages;
} jcl_view_t;
