/* Страница «Ассистент» (PAGE_AI). Не трогает ui.c: строится поверх переданного parent.
 *
 * [P2-24-fix] 25.12.2026:
 *  1. Шрифты: кириллические подписи переведены на ui_font_ru_40/28 — montserrat
 *     кириллицы не содержит (квадраты вместо букв были именно отсюда).
 *  2. Жизненный цикл: таймер страницы гасится при её удалении (LV_EVENT_DELETE),
 *     статические указатели обнуляются — иначе tick() по висячим указателям
 *     даёт Load access fault (Guru Meditation при закрытии страницы). */
#include "lvgl.h"
#include "ui_ai_page.h"
#include "ui.h"
#include "xiaozhi_client.h"

/* обёртка из патча 004: создаёт textarea с автоклавиатурой (ta_cb на FOCUSED) */
extern lv_obj_t *ui_pub_textarea(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                                 lv_coord_t w, bool pwd);

/* шрифты с кириллицей (P2-9; те же, что в ui.c / out_ui_launcher.c) */
extern const lv_font_t ui_font_ru_40;
extern const lv_font_t ui_font_ru_28;

static lv_obj_t *lbl_state, *ta_url, *ta_tok, *lbl_ptt, *btn_ptt;
static lv_timer_t *tmr;

static const char *st_txt(xz_state_t st){
    bool en = (ui_get_lang() == UI_LANG_EN);
    switch (st){
    case XZ_CONNECTING: return en ? "Connecting..." : "Подключение...";
    case XZ_READY:      return en ? "Ready"          : "Готов";
    case XZ_LISTENING:  return en ? "Listening"      : "Слушаю...";
    case XZ_SPEAKING:   return en ? "Speaking"       : "Отвечаю...";
    case XZ_ERROR:      return en ? "Error"          : "Ошибка связи";
    default:            return en ? "Offline"        : "Не подключен";
    }
}

static void tick(lv_timer_t *t){
    (void)t;
    /* [P2-24-fix] указатели гасятся обработчиками LV_EVENT_DELETE: NULL здесь
     * означает «виджетов нет», а не «проверим валидность висячего адреса» */
    if (!lbl_state || !lbl_ptt || !btn_ptt) return;
    xz_state_t st = xz_state_get();
    lv_label_set_text(lbl_state, st_txt(st));
    bool listening = (st == XZ_LISTENING);
    lv_label_set_text(lbl_ptt, listening
        ? (ui_get_lang()==UI_LANG_EN ? "Stop" : "Стоп")
        : (ui_get_lang()==UI_LANG_EN ? "Wake" : "Разбудить"));
}

static void on_connect(lv_event_t *e){ (void)e; xz_ui_connect(); }
static void on_ptt(lv_event_t *e){ (void)e; xz_ui_listen_toggle(); }
static void on_save(lv_event_t *e){
    (void)e;
    if (ta_url && ta_tok)
        xz_cfg_set(lv_textarea_get_text(ta_url), lv_textarea_get_text(ta_tok));
}

/* [P2-24-fix] каждый виджет гасит свой указатель при удалении. DELETE приходит
 * и при lv_obj_del(parent): LVGL рассылает его всем удаляемым потомкам. */
static void on_del_state(lv_event_t *e){ (void)e; lbl_state = NULL; }
static void on_del_ta_url(lv_event_t *e){ (void)e; ta_url = NULL; }
static void on_del_ta_tok(lv_event_t *e){ (void)e; ta_tok = NULL; }
static void on_del_ptt_lbl(lv_event_t *e){ (void)e; lbl_ptt = NULL; }
static void on_del_ptt_btn(lv_event_t *e){ (void)e; btn_ptt = NULL; }
static void on_del_page(lv_event_t *e){
    (void)e;
    if (tmr) { lv_timer_del(tmr); tmr = NULL; }
}

void ui_ai_page_build(lv_obj_t *parent){
    bool en = (ui_get_lang() == UI_LANG_EN);
    lv_obj_set_style_bg_color(parent, lv_color_hex(0x101418), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);

    /* [P2-24-fix] страница может пересоздаваться: на случай повторного входа
     * подчищаем таймер предыдущей жизни (указатели уже погашены DELETE'ами) */
    if (tmr) { lv_timer_del(tmr); tmr = NULL; }
    lv_obj_add_event_cb(parent, on_del_page, LV_EVENT_DELETE, NULL);

    /* Заголовок */
    lv_obj_t *t = lv_label_create(parent);
    lv_label_set_text(t, en ? "Assistant" : "Ассистент");
    lv_obj_set_style_text_color(t, lv_color_hex(0xE8EAF0), 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 24, 20);
    lv_obj_set_style_text_font(t, &ui_font_ru_40, 0);       /* [P2-24-fix] было montserrat_28 */

    /* Статус подключения */
    lbl_state = lv_label_create(parent);
    lv_obj_set_style_text_color(lbl_state, lv_color_hex(0x7FC7FF), 0);
    lv_obj_set_style_text_font(lbl_state, &ui_font_ru_28, 0); /* [P2-24-fix] */
    lv_obj_align_to(lbl_state, t, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    lv_obj_add_event_cb(lbl_state, on_del_state, LV_EVENT_DELETE, NULL);

    /* URL */
    lv_obj_t *l1 = lv_label_create(parent);
    lv_label_set_text(l1, en ? "Server URL" : "Адрес сервера");
    lv_obj_set_style_text_color(l1, lv_color_hex(0x9AA3B2), 0);
    lv_obj_set_style_text_font(l1, &ui_font_ru_28, 0);        /* [P2-24-fix] */
    lv_obj_set_pos(l1, 24, 76);
    ta_url = ui_pub_textarea(parent, 24, 116, 560, false);
    lv_obj_set_style_text_font(ta_url, &ui_font_ru_28, 0);    /* [P2-24-fix] */
    lv_obj_add_event_cb(ta_url, on_del_ta_url, LV_EVENT_DELETE, NULL);

    /* Токен */
    lv_obj_t *l2 = lv_label_create(parent);
    lv_label_set_text(l2, en ? "Access token" : "Токен доступа");
    lv_obj_set_style_text_color(l2, lv_color_hex(0x9AA3B2), 0);
    lv_obj_set_style_text_font(l2, &ui_font_ru_28, 0);        /* [P2-24-fix] */
    lv_obj_set_pos(l2, 24, 172);
    ta_tok = ui_pub_textarea(parent, 24, 210, 560, true);
    lv_obj_set_style_text_font(ta_tok, &ui_font_ru_28, 0);    /* [P2-24-fix] */
    lv_obj_add_event_cb(ta_tok, on_del_ta_tok, LV_EVENT_DELETE, NULL);

    char url[192] = "", tok[256] = "";
    xz_cfg_get(url, sizeof url, tok, sizeof tok);
    if (url[0]) lv_textarea_set_text(ta_url, url);
    if (tok[0]) lv_textarea_set_text(ta_tok, tok);

    /* Кнопки: Сохранить, Подключить, Разбудить/Стоп */
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 720, 64);
    lv_obj_set_pos(row, 24, 280);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 12, 0);   /* зазор между элементами flex-ряда */

    lv_obj_t *b1 = lv_btn_create(row);
    lv_obj_set_size(b1, LV_SIZE_CONTENT, 56);
    lv_obj_add_event_cb(b1, on_save, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl1 = lv_label_create(b1);
    lv_label_set_text(bl1, en ? "Save" : "Сохранить");
    lv_obj_set_style_text_font(bl1, &ui_font_ru_28, 0);
    lv_obj_center(bl1);       /* [P2-24-fix] */

    lv_obj_t *b2 = lv_btn_create(row);
    lv_obj_set_size(b2, LV_SIZE_CONTENT, 56);
    lv_obj_add_event_cb(b2, on_connect, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl2 = lv_label_create(b2);
    lv_label_set_text(bl2, en ? "Connect" : "Подключить");
    lv_obj_set_style_text_font(bl2, &ui_font_ru_28, 0);
    lv_obj_center(bl2);       /* [P2-24-fix] */

    btn_ptt = lv_btn_create(row);
    lv_obj_set_size(btn_ptt, LV_SIZE_CONTENT, 56);
    lv_obj_set_style_bg_color(btn_ptt, lv_color_hex(0x1E88E5), 0);
    lv_obj_add_event_cb(btn_ptt, on_ptt, LV_EVENT_CLICKED, NULL);
    lbl_ptt = lv_label_create(btn_ptt);
    lv_label_set_text(lbl_ptt, en ? "Wake" : "Разбудить");
    lv_obj_set_style_text_font(lbl_ptt, &ui_font_ru_28, 0);
    lv_obj_center(lbl_ptt);   /* [P2-24-fix] */
    lv_obj_add_event_cb(lbl_ptt, on_del_ptt_lbl, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(btn_ptt, on_del_ptt_btn, LV_EVENT_DELETE, NULL);

    if (!tmr) tmr = lv_timer_create(tick, 500, NULL);
}
