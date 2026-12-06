#ifndef XREAL_FM_UI_H
#define XREAL_FM_UI_H

#include "fs.h"
#include "nfs.h"
#include "osd.h"

enum clip_mode {
    CLIP_NONE = 0,
    CLIP_COPY = 1,
    CLIP_CUT  = 2,
};

struct clipboard {
    enum clip_mode mode;
    char path[1024];
    char name[256];
};

struct ctx_menu_item {
    int id;
    const char *label;
};

struct ui_state {
    char cwd[1024];
    struct fs_list list;
    int cursor;
    int scroll;
    int marquee_offset; /* UTF-8 char offset for selected long filename */

    struct fm_settings settings;
    struct nfs_config nfs_cfg;
    int nfs_mounted;
    char nfs_conf_err[128];

    struct clipboard clip;
};

void ui_draw_browser(struct osd *d, const struct ui_state *st);
void ui_draw_context_menu(struct osd *d, const struct ui_state *st,
                          const struct ctx_menu_item *items, int count, int cursor,
                          const char *subject_name);
void ui_draw_settings(struct osd *d, const struct ui_state *st, int cursor);
void ui_draw_overlay(struct osd *d, const char *title, const char *subtitle, int is_error);

/* Marquee helpers for long filenames on the selected row */
int ui_selected_overflow(const struct ui_state *st);
int ui_calc_marquee_offset(int overflow, int64_t elapsed_ms);

#endif
