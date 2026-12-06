#include "ui.h"

#include <stdio.h>
#include <string.h>

enum {
    MARGIN_X = 110,
    CONTENT_W = OSD_WIDTH - MARGIN_X * 2,
    HEADER_Y = 56,
    HEADER_H = 104,
    LIST_Y = 178,
    ROW_H = 52,
    VISIBLE_ROWS = 14,
    FOOTER_Y = 930,
    FOOTER_H = 82,
    NAME_MAX_CHARS = 54,
    MARQUEE_PAUSE_START_MS = 1000,
    MARQUEE_STEP_MS = 180,
    MARQUEE_PAUSE_END_MS = 1200,
};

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

/* Copy at most max_chars UTF-8 codepoints, appending "..." if truncated */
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

int ui_selected_overflow(const struct ui_state *st) {
    if (!st || st->list.count <= 0 || st->cursor < 0 || st->cursor >= st->list.count) return 0;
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

static void draw_rect_border(struct osd *d, int x, int y, int w, int h, int r, int g, int b) {
    osd_box(d, x, y, w, 2, r, g, b);
    osd_box(d, x, y + h - 2, w, 2, r, g, b);
    osd_box(d, x, y, 2, h, r, g, b);
    osd_box(d, x + w - 2, y, 2, h, r, g, b);
}

static void shorten_left(const char *src, char *dst, size_t cap, int max_chars) {
    size_t len = strlen(src);
    if ((int)len <= max_chars) {
        snprintf(dst, cap, "%s", src);
        return;
    }
    const char *p = src + (len - (size_t)(max_chars - 3));
    /* Avoid splitting a UTF-8 multibyte character */
    while (*p && (((unsigned char)*p & 0xc0) == 0x80)) p++;
    snprintf(dst, cap, "...%s", p);
}

void ui_draw_browser(struct osd *d, const struct ui_state *st) {
    /* Background */
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, 14, 17, 23);

    /* Header */
    osd_box(d, MARGIN_X, HEADER_Y, CONTENT_W, HEADER_H, 24, 30, 42);
    draw_rect_border(d, MARGIN_X, HEADER_Y, CONTENT_W, HEADER_H, 52, 66, 92);

    osd_text(d, MARGIN_X + 24, HEADER_Y + 14, "ФАЙЛОВЫЙ МЕНЕДЖЕР", 2, 32);

    char path_disp[128];
    shorten_left(st->cwd, path_disp, sizeof(path_disp), 62);
    osd_text(d, MARGIN_X + 24, HEADER_Y + 58, path_disp, 2, 64);

    /* Right side of header: NFS/SMB badge + Sort mode */
    const char *pbadge = nfs_is_smb(&st->nfs_cfg) ? "SMB" : "NFS";
    char badge[32];
    if (st->nfs_mounted) {
        snprintf(badge, sizeof(badge), "%s: СМОНТИР.", pbadge);
        osd_box(d, MARGIN_X + CONTENT_W - 230, HEADER_Y + 12, 208, 34, 24, 96, 54);
        osd_text(d, MARGIN_X + CONTENT_W - 216, HEADER_Y + 13, badge, 2, 16);
    } else {
        snprintf(badge, sizeof(badge), "%s: ОТКЛ.", pbadge);
        osd_box(d, MARGIN_X + CONTENT_W - 230, HEADER_Y + 12, 208, 34, 48, 54, 68);
        osd_text(d, MARGIN_X + CONTENT_W - 216, HEADER_Y + 13, badge, 2, 16);
    }

    char sort_info[80];
    snprintf(sort_info, sizeof(sort_info), "Сорт: %s", sort_mode_label(st->settings.sort));
    osd_text(d, MARGIN_X + CONTENT_W - 420, HEADER_Y + 58, sort_info, 2, 26);

    /* File list container */
    int list_h = VISIBLE_ROWS * ROW_H + 8;
    osd_box(d, MARGIN_X, LIST_Y, CONTENT_W, list_h, 19, 23, 31);
    draw_rect_border(d, MARGIN_X, LIST_Y, CONTENT_W, list_h, 40, 50, 68);

    if (st->list.count == 0) {
        osd_text(d, MARGIN_X + 40, LIST_Y + 40, "Папка пуста", 2, 40);
    } else {
        for (int row = 0; row < VISIBLE_ROWS; row++) {
            int idx = st->scroll + row;
            if (idx >= st->list.count) break;
            const struct fs_entry *e = &st->list.items[idx];
            int ry = LIST_Y + 4 + row * ROW_H;

            if (idx == st->cursor) {
                osd_box(d, MARGIN_X + 6, ry, CONTENT_W - 12, ROW_H - 4, 34, 88, 152);
                draw_rect_border(d, MARGIN_X + 6, ry, CONTENT_W - 12, ROW_H - 4, 92, 165, 245);
            } else if (row % 2 == 1) {
                osd_box(d, MARGIN_X + 6, ry, CONTENT_W - 12, ROW_H - 4, 23, 28, 38);
            }

            /* Tag */
            const char *tag = e->is_parent ? "[..]" : (e->is_dir ? "[DIR]" : "[VID]");
            if (e->is_dir) {
                osd_box(d, MARGIN_X + 18, ry + 8, 86, 32, idx == st->cursor ? 24 : 44,
                        idx == st->cursor ? 60 : 58, idx == st->cursor ? 105 : 86);
            }
            osd_text(d, MARGIN_X + 22, ry + 9, tag, 2, 6);

            /* Name (marquee for selected long filename, ellipsis for others) */
            if (idx == st->cursor) {
                int overflow = utf8_char_count(e->name) - NAME_MAX_CHARS;
                if (overflow > 0) {
                    int off = st->marquee_offset;
                    if (off < 0) off = 0;
                    if (off > overflow) off = overflow;
                    const char *slice = utf8_advance(e->name, off);
                    osd_text(d, MARGIN_X + 118, ry + 9, slice, 2, NAME_MAX_CHARS);
                } else {
                    osd_text(d, MARGIN_X + 118, ry + 9, e->name, 2, NAME_MAX_CHARS);
                }
            } else {
                char short_name[320];
                utf8_trunc_ellipsis(e->name, short_name, sizeof(short_name), NAME_MAX_CHARS);
                osd_text(d, MARGIN_X + 118, ry + 9, short_name, 2, NAME_MAX_CHARS);
            }

            /* Size + Date on right */
            if (!e->is_parent) {
                if (!e->is_dir) {
                    char sz[32];
                    fs_format_size(e->size, sz, sizeof(sz));
                    osd_text(d, MARGIN_X + CONTENT_W - 470, ry + 9, sz, 2, 12);
                } else {
                    osd_text(d, MARGIN_X + CONTENT_W - 470, ry + 9, "<ПАПКА>", 2, 10);
                }
                char dt[32];
                fs_format_date(e->mtime, dt, sizeof(dt));
                osd_text(d, MARGIN_X + CONTENT_W - 285, ry + 9, dt, 2, 17);
            }
        }
    }

    /* Footer */
    osd_box(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 24, 30, 42);
    draw_rect_border(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 52, 66, 92);

    if (st->clip.mode != CLIP_NONE) {
        char cmsg[160];
        snprintf(cmsg, sizeof(cmsg), "Буфер [%s]: %s",
                 st->clip.mode == CLIP_COPY ? "Копировать" : "Вырезать", st->clip.name);
        osd_text(d, MARGIN_X + 24, FOOTER_Y + 10, cmsg, 2, 82);
    } else {
        char count_msg[96];
        if (st->list.count > 0) {
            snprintf(count_msg, sizeof(count_msg), "Элемент %d из %d", st->cursor + 1, st->list.count);
        } else {
            snprintf(count_msg, sizeof(count_msg), "Элементов: 0");
        }
        osd_text(d, MARGIN_X + 24, FOOTER_Y + 10, count_msg, 2, 40);
    }

    osd_text(d, MARGIN_X + 24, FOOTER_Y + 46,
             "+/-: выбор   X: открыть   ALT: назад   Удерж. ALT: меню / настройки", 2, 92);
}

void ui_draw_context_menu(struct osd *d, const struct ui_state *st,
                          const struct ctx_menu_item *items, int count, int cursor,
                          const char *subject_name) {
    /* Draw browser underneath so context stays visible */
    ui_draw_browser(d, st);

    int mw = 680;
    int item_h = 58;
    int mh = 128 + count * item_h + 24;
    int mx = (OSD_WIDTH - mw) / 2;
    int my = (OSD_HEIGHT - mh) / 2;

    osd_box(d, mx - 8, my - 8, mw + 16, mh + 16, 8, 10, 14);
    osd_box(d, mx, my, mw, mh, 26, 33, 47);
    draw_rect_border(d, mx, my, mw, mh, 100, 170, 250);

    osd_text(d, mx + 28, my + 20, "КОНТЕКСТНОЕ МЕНЮ", 2, 32);
    if (subject_name && subject_name[0]) {
        osd_text(d, mx + 28, my + 62, subject_name, 2, 38);
    }
    osd_box(d, mx + 20, my + 104, mw - 40, 2, 58, 74, 102);

    for (int i = 0; i < count; i++) {
        int iy = my + 120 + i * item_h;
        if (i == cursor) {
            osd_box(d, mx + 20, iy, mw - 40, item_h - 8, 36, 96, 168);
            draw_rect_border(d, mx + 20, iy, mw - 40, item_h - 8, 110, 185, 255);
        } else {
            osd_box(d, mx + 20, iy, mw - 40, item_h - 8, 32, 40, 56);
        }
        osd_text(d, mx + 40, iy + 10, items[i].label, 2, 34);
    }
}

void ui_draw_settings(struct osd *d, const struct ui_state *st, int cursor) {
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, 14, 17, 23);

    /* Header */
    osd_box(d, MARGIN_X, HEADER_Y, CONTENT_W, HEADER_H, 24, 30, 42);
    draw_rect_border(d, MARGIN_X, HEADER_Y, CONTENT_W, HEADER_H, 52, 66, 92);
    osd_text(d, MARGIN_X + 24, HEADER_Y + 14, "НАСТРОЙКИ ФАЙЛОВОГО МЕНЕДЖЕРА", 2, 40);
    osd_text(d, MARGIN_X + 24, HEADER_Y + 58, "Конфиг NFS/SMB: /usrdata/opt/var/nfs.conf (автомонтирование отключено)", 2, 76);

    char item0[96], item1[96], item2[96], item3[96], item4[96];
    snprintf(item0, sizeof(item0), "Сортировка по умолчанию: %s", sort_mode_label(st->settings.sort));
    snprintf(item1, sizeof(item1), "Запоминать позицию (80 файлов): %s", st->settings.remember_pos ? "Вкл" : "Выкл");
    snprintf(item2, sizeof(item2), "Показывать скрытые файлы: %s", st->settings.show_hidden ? "Да" : "Нет");
    snprintf(item3, sizeof(item3), "%s", st->nfs_mounted ? "Размонтировать том" : "Смонтировать том");
    snprintf(item4, sizeof(item4), "Открыть сетевой том (%s)", st->nfs_cfg.mountpoint);

    const char *labels[7] = {
        item0,
        item1,
        item2,
        item3,
        item4,
        "Перейти в локальную папку (/media_data)",
        "Назад к файлам"
    };

    int y = 186;
    for (int i = 0; i < 7; i++) {
        int ry = y + i * 68;
        int is_sel = (i == cursor);
        if (is_sel) {
            osd_box(d, MARGIN_X, ry, CONTENT_W, 58, 34, 88, 152);
            draw_rect_border(d, MARGIN_X, ry, CONTENT_W, 58, 92, 165, 245);
        } else {
            osd_box(d, MARGIN_X, ry, CONTENT_W, 58, 24, 30, 42);
            draw_rect_border(d, MARGIN_X, ry, CONTENT_W, 58, 44, 56, 78);
        }
        osd_text(d, MARGIN_X + 28, ry + 13, labels[i], 2, 86);
    }

    /* NFS info panel */
    int iy = 682;
    osd_box(d, MARGIN_X, iy, CONTENT_W, 215, 20, 25, 34);
    draw_rect_border(d, MARGIN_X, iy, CONTENT_W, 215, 50, 64, 88);

    osd_text(d, MARGIN_X + 28, iy + 18, "СЕТЕВОЕ ПОДКЛЮЧЕНИЕ NFS / SMB (из отдельного файла):", 2, 56);
    if (st->nfs_cfg.loaded) {
        char l1[256], l2[256], l3[256];
        snprintf(l1, sizeof(l1), "Сервер: %s:%s  (протокол: %s)",
                 st->nfs_cfg.server, st->nfs_cfg.export_path,
                 nfs_is_smb(&st->nfs_cfg) ? "SMB2/3 FUSE" : st->nfs_cfg.proto);
        snprintf(l2, sizeof(l2), "Точка монтирования: %s   Статус: %s",
                 st->nfs_cfg.mountpoint, st->nfs_mounted ? "СМОНТИРОВАН" : "НЕ СМОНТИРОВАН");
        if (nfs_is_smb(&st->nfs_cfg)) {
            snprintf(l3, sizeof(l3), "Авторизация SMB: user=%s%s",
                     st->nfs_cfg.user[0] ? st->nfs_cfg.user : "Guest",
                     st->nfs_cfg.password[0] ? "  password=***" : "  (без пароля)");
        } else {
            snprintf(l3, sizeof(l3), "Авторизация NFS: sec=%s  vers=%s",
                     st->nfs_cfg.auth[0] ? st->nfs_cfg.auth : "sys",
                     st->nfs_cfg.version[0] ? st->nfs_cfg.version : "3");
        }
        osd_text(d, MARGIN_X + 28, iy + 66, l1, 2, 92);
        osd_text(d, MARGIN_X + 28, iy + 110, l2, 2, 92);
        osd_text(d, MARGIN_X + 28, iy + 154, l3, 2, 92);
    } else {
        osd_text(d, MARGIN_X + 28, iy + 72,
                 st->nfs_conf_err[0] ? st->nfs_conf_err : "Файл подключения NFS не настроен", 2, 92);
        osd_text(d, MARGIN_X + 28, iy + 120,
                 "Создайте /usrdata/opt/var/nfs.conf с параметрами SERVER, EXPORT, AUTH", 2, 92);
    }

    /* Footer */
    osd_box(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 24, 30, 42);
    draw_rect_border(d, MARGIN_X, FOOTER_Y, CONTENT_W, FOOTER_H, 52, 66, 92);
    osd_text(d, MARGIN_X + 24, FOOTER_Y + 25,
             "+/-: выбор пункта   X: применить / смонтировать   ALT: назад", 2, 92);
}

void ui_draw_overlay(struct osd *d, const char *title, const char *subtitle, int is_error) {
    int mw = 960;
    int mh = 230;
    int mx = (OSD_WIDTH - mw) / 2;
    int my = (OSD_HEIGHT - mh) / 2;

    osd_box(d, mx - 10, my - 10, mw + 20, mh + 20, 8, 10, 14);
    if (is_error) {
        osd_box(d, mx, my, mw, mh, 74, 24, 28);
        draw_rect_border(d, mx, my, mw, mh, 230, 86, 92);
    } else {
        osd_box(d, mx, my, mw, mh, 26, 38, 56);
        draw_rect_border(d, mx, my, mw, mh, 96, 172, 250);
    }

    osd_text(d, mx + 36, my + 48, title ? title : "", 3, 36);
    if (subtitle && subtitle[0]) {
        osd_text(d, mx + 36, my + 132, subtitle, 2, 54);
    }
}
