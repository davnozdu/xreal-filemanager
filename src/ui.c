#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Classic FAR Manager palette & layout (1920x1080 safe margins) */
enum {
    MARGIN_X = 96,
    CONTENT_W = OSD_WIDTH - MARGIN_X * 2,
    TOPBAR_Y = 44,
    TOPBAR_H = 58,
    PANEL_Y = 114,
    PANEL_H = 816,
    COL_HDR_Y = PANEL_Y + 46,
    LIST_Y = PANEL_Y + 90,
    ROW_H = 48,
    VISIBLE_ROWS = 14,
    STATUS_Y = PANEL_Y + PANEL_H - 48,
    FOOTER_Y = 944,
    FOOTER_H = 68,

    COL_SIZE_X = MARGIN_X + CONTENT_W - 468,
    COL_DATE_X = MARGIN_X + CONTENT_W - 290,

    NAME_MAX_CHARS = 54,
    MARQUEE_PAUSE_START_MS = 1000,
    MARQUEE_STEP_MS = 180,
    MARQUEE_PAUSE_END_MS = 1200,
};

/* FAR Manager colors */
#define FAR_BG        0,  22,  82   /* classic deep FAR navy blue */
#define FAR_PANEL     0,  32, 112   /* main panel blue */
#define FAR_PANEL_ALT 0,  38, 126   /* subtle alternating row */
#define FAR_CYAN     56, 212, 232   /* double frame cyan */
#define FAR_CYAN_DIM 28, 124, 152   /* inner divider */
#define FAR_SEL       0, 156, 178   /* active FAR selection bar */
#define FAR_SEL_BDR 160, 245, 255   /* selection border */
#define FAR_BTN       0,  56, 146   /* inactive top button */
#define FAR_BTN_NET   0, 108,  92   /* mounted network button tint */
#define FAR_DLG      16,  52, 124   /* dialog box */
#define FAR_ERR     132,  24,  28   /* error / delete dialog */

static void draw_rect_border(struct osd *d, int x, int y, int w, int h, int r, int g, int b) {
    osd_box(d, x, y, w, 2, r, g, b);
    osd_box(d, x, y + h - 2, w, 2, r, g, b);
    osd_box(d, x, y, 2, h, r, g, b);
    osd_box(d, x + w - 2, y, 2, h, r, g, b);
}

static void draw_far_double_frame(struct osd *d, int x, int y, int w, int h) {
    draw_rect_border(d, x, y, w, h, FAR_CYAN);
    draw_rect_border(d, x + 5, y + 5, w - 10, h - 10, FAR_CYAN);
}

static int utf8_char_count(const char *s) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xc0) != 0x80) n++;
    }
    return n;
}

static const char *utf8_advance(const char *s, int chars) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p && chars > 0) {
        p++;
        while (*p && ((*p & 0xc0) == 0x80)) p++;
        chars--;
    }
    return (const char *)p;
}

static void utf8_trunc_ellipsis(const char *src, char *dst, size_t cap, int max_chars) {
    if (utf8_char_count(src) <= max_chars) {
        snprintf(dst, cap, "%s", src);
        return;
    }
    int keep = max_chars > 3 ? max_chars - 3 : 0;
    const char *end = utf8_advance(src, keep);
    size_t bytes = (size_t)(end - src);
    if (bytes + 4 > cap) bytes = cap > 4 ? cap - 4 : 0;
    memcpy(dst, src, bytes);
    memcpy(dst + bytes, "...", 4);
}

static void shorten_left(const char *src, char *dst, size_t cap, int max_chars) {
    int len = utf8_char_count(src);
    if (len <= max_chars) {
        snprintf(dst, cap, "%s", src);
        return;
    }
    const char *p = utf8_advance(src, len - (max_chars - 3));
    snprintf(dst, cap, "...%s", p);
}

int ui_in_network_share(const struct ui_state *st) {
    if (!st || !st->nfs_mounted || !st->nfs_cfg.mountpoint[0]) return 0;
    size_t mplen = strlen(st->nfs_cfg.mountpoint);
    return strncmp(st->cwd, st->nfs_cfg.mountpoint, mplen) == 0 &&
           (st->cwd[mplen] == '\0' || st->cwd[mplen] == '/');
}

int ui_selected_overflow(const struct ui_state *st) {
    if (!st || st->top_focus != TOP_NONE) return 0;
    if (st->list.count <= 0 || st->cursor < 0 || st->cursor >= st->list.count) return 0;
    int len = utf8_char_count(st->list.items[st->cursor].name);
    return len > NAME_MAX_CHARS ? len - NAME_MAX_CHARS : 0;
}

int ui_calc_marquee_offset(int overflow, int64_t elapsed_ms) {
    if (overflow <= 0 || elapsed_ms < MARQUEE_PAUSE_START_MS) return 0;
    int64_t scroll_ms = (int64_t)overflow * MARQUEE_STEP_MS;
    int64_t cycle_ms = MARQUEE_PAUSE_START_MS + scroll_ms + MARQUEE_PAUSE_END_MS;
    int64_t t = elapsed_ms % cycle_ms;
    if (t < MARQUEE_PAUSE_START_MS) return 0;
    t -= MARQUEE_PAUSE_START_MS;
    int step = (int)(t / MARQUEE_STEP_MS);
    return step > overflow ? overflow : step;
}

void ui_draw_browser(struct osd *d, const struct ui_state *st) {
    /* Deep FAR Manager background */
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, FAR_BG);

    /* ---- Top Quick-Action Bar (Go to Network Share + Settings) ---- */
    int btn_gap = 18;
    int net_w = 780;
    int set_w = 460;
    int in_net = ui_in_network_share(st);

    /* Button 1: Go to Network Share / Go to Local / Mount Network */
    if (st->top_focus == TOP_NETWORK) {
        osd_box(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_SEL);
        draw_rect_border(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_SEL_BDR);
    } else if (st->nfs_mounted) {
        osd_box(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_BTN_NET);
        draw_rect_border(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_CYAN);
    } else {
        osd_box(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_BTN);
        draw_rect_border(d, MARGIN_X, TOPBAR_Y, net_w, TOPBAR_H, FAR_CYAN_DIM);
    }

    char net_label[96];
    if (st->nfs_mounted) {
        if (in_net) {
            snprintf(net_label, sizeof(net_label), "[ <= Go to Local Folder (/media_data) ]");
        } else {
            snprintf(net_label, sizeof(net_label), "[ => Go to Network Share (%s) ]",
                     st->nfs_cfg.mountpoint);
        }
    } else {
        snprintf(net_label, sizeof(net_label), "[ => Mount & Open Network Share (%s) ]",
                 st->nfs_cfg.server[0] ? st->nfs_cfg.server : "NFS/SMB");
    }
    osd_text(d, MARGIN_X + 20, TOPBAR_Y + 13, net_label, 2, 46);

    /* Button 2: Settings */
    int set_x = MARGIN_X + net_w + btn_gap;
    if (st->top_focus == TOP_SETTINGS) {
        osd_box(d, set_x, TOPBAR_Y, set_w, TOPBAR_H, FAR_SEL);
        draw_rect_border(d, set_x, TOPBAR_Y, set_w, TOPBAR_H, FAR_SEL_BDR);
    } else {
        osd_box(d, set_x, TOPBAR_Y, set_w, TOPBAR_H, FAR_BTN);
        draw_rect_border(d, set_x, TOPBAR_Y, set_w, TOPBAR_H, FAR_CYAN_DIM);
    }
    osd_text(d, set_x + 24, TOPBAR_Y + 13, "[ Settings / Mount ]", 2, 26);

    /* Right status badge: protocol + sort */
    int badge_x = set_x + set_w + btn_gap;
    int badge_w = MARGIN_X + CONTENT_W - badge_x;
    osd_box(d, badge_x, TOPBAR_Y, badge_w, TOPBAR_H, 0, 40, 118);
    draw_rect_border(d, badge_x, TOPBAR_Y, badge_w, TOPBAR_H, FAR_CYAN_DIM);
    char badge_txt[64];
    snprintf(badge_txt, sizeof(badge_txt), "%s: %s",
             nfs_is_smb(&st->nfs_cfg) ? "SMB" : "NFS",
             st->nfs_mounted ? "MOUNTED" : "OFF");
    osd_text(d, badge_x + 18, TOPBAR_Y + 13, badge_txt, 2, 26);

    /* ---- Main FAR Manager Double-Bordered Panel ---- */
    osd_box(d, MARGIN_X, PANEL_Y, CONTENT_W, PANEL_H, FAR_PANEL);
    draw_far_double_frame(d, MARGIN_X, PANEL_Y, CONTENT_W, PANEL_H);

    /* Centered path title embedded in top frame (FAR style) */
    char path_disp[96];
    shorten_left(st->cwd, path_disp, sizeof(path_disp), 66);
    char title_bar[128];
    snprintf(title_bar, sizeof(title_bar), " %s ", path_disp);
    int tw = utf8_char_count(title_bar) * 16 + 16;
    if (tw > CONTENT_W - 80) tw = CONTENT_W - 80;
    int tx = MARGIN_X + (CONTENT_W - tw) / 2;
    osd_box(d, tx, PANEL_Y - 2, tw, 38, FAR_SEL);
    osd_text(d, tx + 8, PANEL_Y + 2, title_bar, 2, 70);

    /* Column Headers (Name | Size | Modified) */
    osd_text(d, MARGIN_X + 24, COL_HDR_Y, "Name", 2, 20);
    osd_text(d, COL_SIZE_X + 16, COL_HDR_Y, "Size", 2, 10);
    osd_text(d, COL_DATE_X + 16, COL_HDR_Y, "Modified", 2, 16);
    osd_box(d, MARGIN_X + 8, LIST_Y - 6, CONTENT_W - 16, 2, FAR_CYAN);

    /* Vertical FAR column dividers */
    int div_h = VISIBLE_ROWS * ROW_H + 40;
    osd_box(d, COL_SIZE_X, COL_HDR_Y - 4, 2, div_h, FAR_CYAN_DIM);
    osd_box(d, COL_DATE_X, COL_HDR_Y - 4, 2, div_h, FAR_CYAN_DIM);

    /* File Rows */
    if (st->list.count == 0) {
        osd_text(d, MARGIN_X + 36, LIST_Y + 32, "< Empty folder >", 2, 32);
    } else {
        for (int row = 0; row < VISIBLE_ROWS; row++) {
            int idx = st->scroll + row;
            if (idx >= st->list.count) break;
            const struct fs_entry *e = &st->list.items[idx];
            int ry = LIST_Y + row * ROW_H;
            int selected = (st->top_focus == TOP_NONE && idx == st->cursor);

            if (selected) {
                osd_box(d, MARGIN_X + 10, ry, CONTENT_W - 20, ROW_H - 2, FAR_SEL);
                draw_rect_border(d, MARGIN_X + 10, ry, CONTENT_W - 20, ROW_H - 2, FAR_SEL_BDR);
            } else if (row % 2 == 1) {
                osd_box(d, MARGIN_X + 10, ry, CONTENT_W - 20, ROW_H - 2, FAR_PANEL_ALT);
            }

            /* Tag */
            const char *tag = e->is_parent ? "[..]" : (e->is_dir ? "[DIR]" : "     ");
            osd_text(d, MARGIN_X + 20, ry + 8, tag, 2, 6);

            /* Name (marquee on selected long filename, ellipsis on others) */
            if (selected) {
                int overflow = utf8_char_count(e->name) - NAME_MAX_CHARS;
                if (overflow > 0) {
                    int off = st->marquee_offset;
                    if (off < 0) off = 0;
                    if (off > overflow) off = overflow;
                    osd_text(d, MARGIN_X + 114, ry + 8, utf8_advance(e->name, off), 2, NAME_MAX_CHARS);
                } else {
                    osd_text(d, MARGIN_X + 114, ry + 8, e->name, 2, NAME_MAX_CHARS);
                }
            } else {
                char short_name[320];
                utf8_trunc_ellipsis(e->name, short_name, sizeof(short_name), NAME_MAX_CHARS);
                osd_text(d, MARGIN_X + 114, ry + 8, short_name, 2, NAME_MAX_CHARS);
            }

            /* Size + Modified */
            if (!e->is_parent) {
                if (!e->is_dir) {
                    char sz[32];
                    fs_format_size(e->size, sz, sizeof(sz));
                    osd_text(d, COL_SIZE_X + 16, ry + 8, sz, 2, 10);
                } else {
                    osd_text(d, COL_SIZE_X + 16, ry + 8, "<DIR>", 2, 10);
                }
                char dt[32];
                fs_format_date(e->mtime, dt, sizeof(dt));
                osd_text(d, COL_DATE_X + 16, ry + 8, dt, 2, 17);
            }
        }
    }

    /* Inner FAR panel status line */
    osd_box(d, MARGIN_X + 8, STATUS_Y - 6, CONTENT_W - 16, 2, FAR_CYAN);
    if (st->clip.mode != CLIP_NONE) {
        char cmsg[160];
        snprintf(cmsg, sizeof(cmsg), "Clipboard [%s]: %s",
                 st->clip.mode == CLIP_COPY ? "COPY" : "CUT", st->clip.name);
        osd_text(d, MARGIN_X + 24, STATUS_Y + 4, cmsg, 2, 68);
    } else if (st->list.count > 0 && st->top_focus == TOP_NONE) {
        int rw = fs_is_writable_dir(st->cwd, st->nfs_cfg.mountpoint, st->nfs_mounted);
        char info[160];
        snprintf(info, sizeof(info), "[%s]  Item %d / %d   Sort: %s   Resume: %s",
                 rw ? "RW" : "RO-SYSTEM",
                 st->cursor + 1, st->list.count,
                 sort_mode_label(st->settings.sort),
                 st->settings.remember_pos ? "ON" : "OFF");
        osd_text(d, MARGIN_X + 24, STATUS_Y + 4, info, 2, 86);
    } else {
        char info[128];
        snprintf(info, sizeof(info), "Sort: %s   Resume(80): %s",
                 sort_mode_label(st->settings.sort),
                 st->settings.remember_pos ? "ON" : "OFF");
        osd_text(d, MARGIN_X + 24, STATUS_Y + 4, info, 2, 82);
    }

    /* ---- Classic FAR Bottom Key Bar ---- */
    osd_box(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 0, 16, 56);
    draw_rect_border(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, FAR_CYAN_DIM);
    osd_text(d, MARGIN_X + 24, FOOTER_Y + 18,
             "[+/-] Move   [X] Open / Play   [ALT] Back   [2x ALT] Context Menu", 2, 92);
}

void ui_draw_context_menu(struct osd *d, const struct ui_state *st,
                          const struct ctx_menu_item *items, int count, int cursor,
                          const char *subject_name) {
    ui_draw_browser(d, st);

    int mw = 700;
    int item_h = 56;
    int mh = 128 + count * item_h + 24;
    int mx = (OSD_WIDTH - mw) / 2;
    int my = (OSD_HEIGHT - mh) / 2;

    osd_box(d, mx - 8, my - 8, mw + 16, mh + 16, 0, 8, 28);
    osd_box(d, mx, my, mw, mh, FAR_DLG);
    draw_far_double_frame(d, mx, my, mw, mh);

    osd_text(d, mx + 30, my + 20, "CONTEXT MENU", 2, 32);
    if (subject_name && subject_name[0]) {
        char sn[80];
        utf8_trunc_ellipsis(subject_name, sn, sizeof(sn), 38);
        osd_text(d, mx + 30, my + 60, sn, 2, 40);
    }
    osd_box(d, mx + 20, my + 100, mw - 40, 2, FAR_CYAN);

    for (int i = 0; i < count; i++) {
        int iy = my + 116 + i * item_h;
        if (i == cursor) {
            osd_box(d, mx + 22, iy, mw - 44, item_h - 6, FAR_SEL);
            draw_rect_border(d, mx + 22, iy, mw - 44, item_h - 6, FAR_SEL_BDR);
        } else {
            osd_box(d, mx + 22, iy, mw - 44, item_h - 6, 0, 44, 114);
        }
        osd_text(d, mx + 44, iy + 10, items[i].label, 2, 34);
    }
}

void ui_draw_confirm(struct osd *d, const struct ui_state *st,
                     const char *title, const char *detail, int yes_selected) {
    ui_draw_browser(d, st);

    int mw = 860;
    int mh = 290;
    int mx = (OSD_WIDTH - mw) / 2;
    int my = (OSD_HEIGHT - mh) / 2;

    osd_box(d, mx - 8, my - 8, mw + 16, mh + 16, 0, 8, 28);
    osd_box(d, mx, my, mw, mh, FAR_ERR);
    draw_far_double_frame(d, mx, my, mw, mh);

    osd_text(d, mx + 36, my + 32, title ? title : "CONFIRM", 3, 30);
    if (detail && detail[0]) {
        char det[120];
        utf8_trunc_ellipsis(detail, det, sizeof(det), 46);
        osd_text(d, mx + 36, my + 106, det, 2, 48);
    }

    int bw = 240, bh = 58, by = my + 190;
    int bx1 = mx + 140;
    int bx2 = mx + mw - 140 - bw;

    osd_box(d, bx1, by, bw, bh, yes_selected ? 0 : 88, yes_selected ? 156 : 24, yes_selected ? 178 : 28);
    draw_rect_border(d, bx1, by, bw, bh, yes_selected ? 160 : 200, yes_selected ? 245 : 120, yes_selected ? 255 : 120);
    osd_text(d, bx1 + 56, by + 14, "[ Delete ]", 2, 12);

    osd_box(d, bx2, by, bw, bh, !yes_selected ? 0 : 88, !yes_selected ? 156 : 24, !yes_selected ? 178 : 28);
    draw_rect_border(d, bx2, by, bw, bh, !yes_selected ? 160 : 200, !yes_selected ? 245 : 120, !yes_selected ? 255 : 120);
    osd_text(d, bx2 + 56, by + 14, "[ Cancel ]", 2, 12);
}

void ui_draw_settings(struct osd *d, const struct ui_state *st, int cursor) {
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, FAR_BG);

    /* Main FAR Settings Panel */
    osd_box(d, MARGIN_X, 54, CONTENT_W, 876, FAR_PANEL);
    draw_far_double_frame(d, MARGIN_X, 54, CONTENT_W, 876);

    osd_box(d, MARGIN_X + CONTENT_W / 2 - 220, 52, 440, 38, FAR_SEL);
    osd_text(d, MARGIN_X + CONTENT_W / 2 - 196, 56, " FILE MANAGER SETTINGS ", 2, 26);

    char item0[96], item1[96], item2[96], item3[96], item6[96];
    snprintf(item0, sizeof(item0), "Default Sort: %s", sort_mode_label(st->settings.sort));
    snprintf(item1, sizeof(item1), "Remember Playback Position (80 files): %s",
             st->settings.remember_pos ? "ON" : "OFF");
    snprintf(item2, sizeof(item2), "Show Hidden Files: %s", st->settings.show_hidden ? "Yes" : "No");
    snprintf(item3, sizeof(item3), "%s", st->nfs_mounted ? "Unmount Network Volume" : "Mount Network Volume");
    snprintf(item6, sizeof(item6), "Go to Network Share (%s)", st->nfs_cfg.mountpoint);

    const char *labels[8] = {
        item0,
        item1,
        item2,
        item3,
        "Scan Network (Find SMB / NFS Shares)",
        "Edit Connection (AirMouse Keyboard)",
        item6,
        "Back to Files"
    };

    int y = 108;
    for (int i = 0; i < 8; i++) {
        int ry = y + i * 62;
        int is_sel = (i == cursor);
        if (is_sel) {
            osd_box(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_SEL);
            draw_rect_border(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_SEL_BDR);
        } else {
            osd_box(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_BTN);
            draw_rect_border(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_CYAN_DIM);
        }
        osd_text(d, MARGIN_X + 48, ry + 10, labels[i], 2, 86);
    }

    /* Network Share Info Box */
    int iy = 626;
    osd_box(d, MARGIN_X + 26, iy, CONTENT_W - 52, 266, 0, 24, 88);
    draw_rect_border(d, MARGIN_X + 26, iy, CONTENT_W - 52, 266, FAR_CYAN);

    osd_text(d, MARGIN_X + 48, iy + 18, "NETWORK CONNECTION (/usrdata/opt/var/nfs.conf, manual mount):", 2, 74);
    if (st->nfs_cfg.loaded) {
        char l1[256], l2[256], l3[256], l4[256];
        snprintf(l1, sizeof(l1), "Server: %s   Share: %s", st->nfs_cfg.server, st->nfs_cfg.export_path);
        const char *mt = st->nfs_mounted ? nfs_mount_type(st->nfs_cfg.mountpoint) : "";
        snprintf(l2, sizeof(l2), "Protocol: %s   Mountpoint: %s",
                 !nfs_is_smb(&st->nfs_cfg) ? "NFS (kernel)" :
                 !strcmp(mt, "cifs") ? "SMB2/3 (kernel cifs)" :
                 !strncmp(mt, "fuse", 4) ? "SMB2/3 (FUSE)" :
                 !strcasecmp(st->nfs_cfg.proto, "smb-fuse") ? "SMB2/3 (FUSE)" : "SMB2/3 (kernel, FUSE fallback)",
                 st->nfs_cfg.mountpoint);
        snprintf(l3, sizeof(l3), "Status: %s", st->nfs_mounted ? "MOUNTED" : "NOT MOUNTED");
        if (nfs_is_smb(&st->nfs_cfg)) {
            snprintf(l4, sizeof(l4), "Auth: user=%s  password=%s",
                     st->nfs_cfg.user[0] ? st->nfs_cfg.user : "Guest",
                     st->nfs_cfg.password[0] ? "***" : "(none)");
        } else {
            snprintf(l4, sizeof(l4), "Auth: sec=%s  vers=%s",
                     st->nfs_cfg.auth[0] ? st->nfs_cfg.auth : "sys",
                     st->nfs_cfg.version[0] ? st->nfs_cfg.version : "3");
        }
        osd_text(d, MARGIN_X + 48, iy + 68,  l1, 2, 90);
        osd_text(d, MARGIN_X + 48, iy + 114, l2, 2, 90);
        osd_text(d, MARGIN_X + 48, iy + 160, l3, 2, 90);
        osd_text(d, MARGIN_X + 48, iy + 206, l4, 2, 90);
    } else {
        osd_text(d, MARGIN_X + 48, iy + 78,
                 st->nfs_conf_err[0] ? st->nfs_conf_err : "Network config not set", 2, 90);
        osd_text(d, MARGIN_X + 48, iy + 128,
                 "Configure /usrdata/opt/var/nfs.conf with PROTO, SERVER, EXPORT, USER, PASSWORD", 2, 90);
    }

    /* Footer */
    osd_box(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 0, 16, 56);
    draw_rect_border(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, FAR_CYAN_DIM);
    osd_text(d, MARGIN_X + 24, FOOTER_Y + 18,
             "[+/-] Select   [X] Apply / Mount   [ALT] Back to Files", 2, 92);
}

void ui_draw_picker(struct osd *d, const char *title, const char *subtitle,
                    const char *const *items, int count, int cursor, int scroll) {
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, FAR_BG);
    osd_box(d, MARGIN_X, 54, CONTENT_W, 876, FAR_PANEL);
    draw_far_double_frame(d, MARGIN_X, 54, CONTENT_W, 876);

    int tw = (title ? utf8_char_count(title) : 6) * 16 + 48;
    if (tw > CONTENT_W - 80) tw = CONTENT_W - 80;
    int tx = MARGIN_X + (CONTENT_W - tw) / 2;
    osd_box(d, tx, 52, tw, 38, FAR_SEL);
    osd_text(d, tx + 20, 56, title ? title : "SELECT", 2, 70);

    if (subtitle && subtitle[0]) {
        osd_text(d, MARGIN_X + 32, 106, subtitle, 2, 96);
    }
    osd_box(d, MARGIN_X + 14, 146, CONTENT_W - 28, 2, FAR_CYAN);

    int vis = 12;
    if (count == 0) {
        osd_text(d, MARGIN_X + 44, 180, "< Nothing found >", 2, 40);
    } else {
        for (int row = 0; row < vis; row++) {
            int idx = scroll + row;
            if (idx >= count) break;
            int ry = 164 + row * 60;
            if (idx == cursor) {
                osd_box(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_SEL);
                draw_rect_border(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_SEL_BDR);
            } else {
                osd_box(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_BTN);
                draw_rect_border(d, MARGIN_X + 26, ry, CONTENT_W - 52, 52, FAR_CYAN_DIM);
            }
            osd_text(d, MARGIN_X + 48, ry + 10, items[idx], 2, 92);
        }
    }

    osd_box(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 0, 16, 56);
    draw_rect_border(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, FAR_CYAN_DIM);
    osd_text(d, MARGIN_X + 24, FOOTER_Y + 18,
             "[+/-] Select   [X] Confirm   [ALT] Back", 2, 92);
}

void ui_draw_overlay(struct osd *d, const char *title, const char *subtitle, int is_error) {
    int mw = 960;
    int mh = 230;
    int mx = (OSD_WIDTH - mw) / 2;
    int my = (OSD_HEIGHT - mh) / 2;

    osd_box(d, mx - 10, my - 10, mw + 20, mh + 20, 0, 8, 28);
    if (is_error) {
        osd_box(d, mx, my, mw, mh, FAR_ERR);
    } else {
        osd_box(d, mx, my, mw, mh, FAR_DLG);
    }
    draw_far_double_frame(d, mx, my, mw, mh);

    osd_text(d, mx + 36, my + 48, title ? title : "", 3, 36);
    if (subtitle && subtitle[0]) {
        char sub[120];
        utf8_trunc_ellipsis(subtitle, sub, sizeof(sub), 54);
        osd_text(d, mx + 36, my + 132, sub, 2, 56);
    }
}
