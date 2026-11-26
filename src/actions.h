#ifndef ACTIONS_H
#define ACTIONS_H

#define _GNU_SOURCE

#include "metrics.h"

#include <ncurses.h>
#include <signal.h>

enum {
    CP_TEXT = 1,   /* white on black */
    CP_HEADER = 2, /* yellow on black */
    CP_BAR = 3,    /* black on yellow */
    CP_SELECT = 4  /* black on white */
};

extern volatile sig_atomic_t ui_stop;
extern int ui_has_color;

void ui_init_colors(void);
void ui_note_activity(void);
/* 1 when the caller should redraw. A blanked console blocks here until a
   key arrives; that key only wakes the screen. */
int ui_catch_idle(void);

static inline int ui_attr_text(void)
{
    return ui_has_color ? (int)COLOR_PAIR(CP_TEXT) : A_NORMAL;
}

static inline int ui_attr_value(void)
{
    return ui_has_color ? (int)(COLOR_PAIR(CP_TEXT) | A_BOLD) : A_BOLD;
}

static inline int ui_attr_dim(void)
{
    return ui_has_color ? (int)(COLOR_PAIR(CP_TEXT) | A_DIM) : A_DIM;
}

static inline int ui_attr_header(void)
{
    return ui_has_color ? (int)(COLOR_PAIR(CP_HEADER) | A_BOLD) : A_BOLD;
}

static inline int ui_attr_bar(void)
{
    return ui_has_color ? (int)(COLOR_PAIR(CP_BAR) | A_BOLD) : (A_REVERSE | A_BOLD);
}

static inline int ui_attr_select(void)
{
    return ui_has_color ? (int)(COLOR_PAIR(CP_SELECT) | A_BOLD) : A_REVERSE;
}

/* Blocking modals. Network actions refresh m before they return.
   actions_authenticate returns 0 after a successful administrator login. */
int actions_authenticate(void);
void actions_system_menu(metrics_t *m);
void actions_power_menu(const metrics_t *m);

#endif
