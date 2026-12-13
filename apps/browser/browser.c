/*
 * browser — a text-mode web browser over Bluetooth tethering.
 *
 * Pages are shown the way Lynx shows them: headings, paragraphs, lists and links,
 * with no images, styles or scripts. Tap a link to follow it, the address bar to
 * type a site or search words (T9), and the arrows to go back or reload.
 *
 * The pieces: bcore.c turns HTTP + HTML into a list of text blocks, fetch.c loads
 * a page through netd without blocking, and this file draws the blocks with LVGL
 * span groups (one per block, one span per run of text or link).
 */
#include "hb_sdk.h"
#include "hb_prefs.h"
#include "hb_net.h"
#include "hb_t9.h"
#include "lvgl/lvgl.h"
#include "bcore.h"
#include "fetch.h"

#define HOME_URL        "about:home"
#define HISTORY_MAX     16
#define RENDER_PER_TICK 10
#define PART_BLOCKS     80          /* blocks shown at once: LVGL apps have a widget budget */
#define TOP_H           40
#define STATUS_H        22

static const char HOME_HTML[] =
    "<title>Start</title>"
    "<h1>Browser</h1>"
    "<p>Tap the address bar to type a website or search the web. "
    "Tap a link to open it.</p>"
    "<h2>Start here</h2><ul>"
    "<li><a href=\"https://lite.duckduckgo.com/lite/\">DuckDuckGo Lite</a> (search)"
    "<li><a href=\"https://text.npr.org/\">NPR News</a> (text only)"
    "<li><a href=\"https://lite.cnn.com/\">CNN Lite</a>"
    "<li><a href=\"https://news.ycombinator.com/\">Hacker News</a>"
    "<li><a href=\"http://frogfind.com/news\">FrogNews</a> (world news)"
    "<li><a href=\"https://en.m.wikipedia.org/wiki/Special:Random\">Wikipedia</a> (random article)"
    "<li><a href=\"https://wiby.me/\">Wiby</a> (search the old web)"
    "</ul>"
    "<p>Pages show as text: no pictures, styles or scripts, and very long pages are cut short. "
    "Turn on Tethering in Settings first.</p>";

static const hb_net_api_t *s_net;
static br_page_t s_page;
static br_html_t s_home_html;

static char s_cur[BR_URL_MAX];
static char s_history[HISTORY_MAX][BR_URL_MAX];
static int  s_hist_n;
static int  s_loading;
static int  s_render_next = -1;       /* next block to draw, -1 when done */
static int  s_render_end;             /* end of the part being drawn */
static int  s_part;                   /* first block of the part on screen */
/* Taps on page widgets are acted on in the next frame: acting at once would
 * delete the widget from inside its own event. */
static char s_pending_url[BR_URL_MAX];
static int  s_pending_part = -1;

static lv_obj_t *s_content, *s_addr_lbl, *s_status, *s_action_lbl, *s_back_btn;
static lv_obj_t *s_entry, *s_entry_ta;
static uint32_t s_last_status_ms;
static int32_t  s_w, s_h;

/* ---- Navigation --------------------------------------------------------------- */

static void start_render(void);
static void update_bar(void);

static int is_home(const char *u)
{
    const char *h = HOME_URL;
    while (*h && *h == *u) { h++; u++; }
    return !*h && !*u;
}

static void clear_content(void)
{
    lv_obj_clean(s_content);
    lv_obj_scroll_to_y(s_content, 0, LV_ANIM_OFF);
    s_render_next = -1;
}

static void navigate(const char *url, int push)
{
    if (!url[0]) return;
    if (push && s_cur[0]) {
        if (s_hist_n == HISTORY_MAX) {           /* drop the oldest */
            for (int i = 1; i < HISTORY_MAX; i++)
                br_strlcpy(s_history[i - 1], s_history[i], BR_URL_MAX);
            s_hist_n--;
        }
        br_strlcpy(s_history[s_hist_n++], s_cur, BR_URL_MAX);
    }
    br_strlcpy(s_cur, url, sizeof s_cur);
    s_part = 0;
    clear_content();     /* the old widgets point into the page we are about to overwrite */

    if (is_home(url)) {
        if (s_loading) { fetch_stop(); s_loading = 0; hb_wake_lock(false); }
        br_html_begin(&s_home_html, &s_page, "https://localhost/", 0, 0);
        br_html_feed(&s_home_html, HOME_HTML, (int)sizeof HOME_HTML - 1);
        br_html_end(&s_home_html);
        lv_label_set_text(s_status, "Start page");
        start_render();
    } else {
        lv_obj_t *wait = lv_label_create(s_content);
        lv_label_set_text(wait, "Loading...");
        lv_obj_set_style_text_color(wait, lv_color_hex(hb_color_text_dim()), 0);
        fetch_begin(s_net, url, &s_page);
        s_loading = 1;
        hb_wake_lock(true);
        lv_label_set_text(s_status, fetch_status());
    }
    update_bar();
}

static void go_back(void)
{
    if (!s_hist_n) return;
    s_hist_n--;
    navigate(s_history[s_hist_n], 0);
}

/* ---- Drawing a page ------------------------------------------------------------ */

static void on_block_click(lv_event_t *e)
{
    lv_obj_t *sg = lv_event_get_target_obj(e);
    int b = (int)(intptr_t)lv_event_get_user_data(e);
    const br_block_t *bk;
    lv_point_t p;
    lv_span_t *hit;
    int link = -1, only = -1, nlinks = 0;

    if (b < 0 || b >= s_page.nblocks || s_loading) return;
    bk = &s_page.blocks[b];
    lv_indev_get_point(lv_indev_active(), &p);
    hit = lv_spangroup_get_span_by_point(sg, &p);
    for (int i = 0; i < bk->nspans; i++) {
        int l = s_page.spans[bk->first_span + i].link;
        if (l >= 0) { nlinks++; only = l; }
        if (hit && lv_spangroup_get_child(sg, i) == hit) link = l;
    }
    /* A tap between words of a one-link paragraph still means that link. */
    if (link < 0 && !hit && nlinks == 1) link = only;
    if (link < 0) return;
    br_strlcpy(s_pending_url, br_link_url(&s_page, link), sizeof s_pending_url);
}

static void draw_block(int b)
{
    const br_block_t *bk = &s_page.blocks[b];
    const lv_font_t *font = &lv_font_montserrat_16;
    uint32_t color = hb_color_text();
    lv_obj_t *sg;
    int has_link = 0;

    if (bk->kind == BK_HR) {
        lv_obj_t *line = lv_obj_create(s_content);
        lv_obj_set_size(line, lv_pct(100), 1);
        lv_obj_set_style_bg_color(line, lv_color_hex(hb_color_text_dim()), 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 0, 0);
        lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        return;
    }

    sg = lv_spangroup_create(s_content);
    lv_obj_set_width(sg, lv_pct(100));
    lv_obj_set_height(sg, LV_SIZE_CONTENT);
    lv_spangroup_set_mode(sg, LV_SPAN_MODE_BREAK);

    switch (bk->kind) {
    case BK_H1: font = &lv_font_montserrat_24; break;
    case BK_H2: font = &lv_font_montserrat_20; break;
    case BK_H3: font = &lv_font_montserrat_20; break;
    case BK_PRE:
        font = &lv_font_montserrat_14;
        lv_obj_set_style_bg_color(sg, lv_color_hex(hb_color_surface()), 0);
        lv_obj_set_style_bg_opa(sg, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(sg, 4, 0);
        break;
    case BK_QUOTE:
        lv_obj_set_style_border_side(sg, LV_BORDER_SIDE_LEFT, 0);
        lv_obj_set_style_border_width(sg, 2, 0);
        lv_obj_set_style_border_color(sg, lv_color_hex(hb_color_text_dim()), 0);
        color = hb_color_text_dim();
        break;
    case BK_NOTE:
        font = &lv_font_montserrat_14;
        color = hb_color_warning();
        break;
    default:
        break;
    }
    lv_obj_set_style_text_font(sg, font, 0);
    lv_obj_set_style_text_color(sg, lv_color_hex(color), 0);
    if (bk->depth || bk->kind == BK_QUOTE)
        lv_obj_set_style_pad_left(sg, (bk->depth > 4 ? 4 : bk->depth) * 10 + (bk->kind == BK_QUOTE ? 6 : 0), 0);

    for (int i = 0; i < bk->nspans; i++) {
        const br_span_t *sp = &s_page.spans[bk->first_span + i];
        lv_span_t *span = lv_spangroup_add_span(sg);
        lv_spangroup_set_span_text_static(sg, span, br_span_text(&s_page, sp));
        if (sp->link >= 0) {
            lv_style_t *st = lv_span_get_style(span);
            lv_style_set_text_color(st, lv_color_hex(hb_color_primary()));
            lv_style_set_text_decor(st, LV_TEXT_DECOR_UNDERLINE);
            has_link = 1;
        }
    }
    lv_spangroup_refresh(sg);
    if (has_link) {
        lv_obj_add_flag(sg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(sg, on_block_click, LV_EVENT_CLICKED, (void *)(intptr_t)b);
    }
}

/* Long pages are shown in parts of PART_BLOCKS blocks, with buttons to move
 * between them, so the screen never holds more than about a hundred widgets. */
static void on_part(lv_event_t *e)
{
    s_pending_part = (int)(intptr_t)lv_event_get_user_data(e);
}

static void part_button(int first, const char *text)
{
    static char label[48];
    int parts = (s_page.nblocks + PART_BLOCKS - 1) / PART_BLOCKS;
    lv_obj_t *b = lv_button_create(s_content);
    lv_obj_t *l = lv_label_create(b);
    char *p = br_stpcpy(label, text);
    p = br_stpcpy(p, " (");
    p = br_utoa(p, (uint32_t)(first / PART_BLOCKS + 1));
    p = br_stpcpy(p, " of ");
    p = br_utoa(p, (uint32_t)parts);
    br_stpcpy(p, ")");
    lv_obj_set_width(b, lv_pct(100));
    lv_obj_set_style_bg_color(b, lv_color_hex(hb_color_surface()), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_color(l, lv_color_hex(hb_color_primary()), 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, on_part, LV_EVENT_CLICKED, (void *)(intptr_t)first);
}

static void start_render(void)
{
    lv_obj_clean(s_content);
    if (s_part >= s_page.nblocks) s_part = 0;
    s_render_next = s_part;
    s_render_end = s_part + PART_BLOCKS;
    if (s_render_end > s_page.nblocks) s_render_end = s_page.nblocks;
    if (s_part > 0) part_button(s_part - PART_BLOCKS, LV_SYMBOL_UP " Previous part");
}

static void render_step(void)
{
    int end;
    if (s_render_next < 0) return;
    end = s_render_next + RENDER_PER_TICK;
    if (end > s_render_end) end = s_render_end;
    for (; s_render_next < end; s_render_next++)
        draw_block(s_render_next);
    if (s_render_next >= s_render_end) {
        if (s_render_end < s_page.nblocks) part_button(s_render_end, "Next part " LV_SYMBOL_DOWN);
        s_render_next = -1;
    }
}

/* ---- Bar and status --------------------------------------------------------------- */

static void update_bar(void)
{
    static char addr[BR_HOST_MAX + 8];
    br_url_t u;
    if (is_home(s_cur)) br_strlcpy(addr, "Search or type a site", sizeof addr);
    else if (br_url_parse(s_cur, &u)) {
        br_strlcpy(addr, u.host, sizeof addr);
    } else br_strlcpy(addr, s_cur, sizeof addr);
    lv_label_set_text(s_addr_lbl, addr);
    lv_label_set_text(s_action_lbl, s_loading ? LV_SYMBOL_CLOSE : LV_SYMBOL_REFRESH);
    if (s_hist_n) lv_obj_remove_state(s_back_btn, LV_STATE_DISABLED);
    else lv_obj_add_state(s_back_btn, LV_STATE_DISABLED);
}

static void on_back(lv_event_t *e) { (void)e; go_back(); }
static void on_home(lv_event_t *e) { (void)e; if (!is_home(s_cur)) navigate(HOME_URL, 1); }

static void on_action(lv_event_t *e)
{
    (void)e;
    if (s_loading) {
        fetch_stop();       /* the tick picks up the finished page */
        return;
    }
    navigate(s_cur, 0);     /* reload */
}

/* ---- Address entry ------------------------------------------------------------------ */

static void on_addr(lv_event_t *e)
{
    (void)e;
    lv_textarea_set_text(s_entry_ta, "");
    lv_textarea_set_placeholder_text(s_entry_ta, is_home(s_cur) ? "site.com or search words" : s_cur);
    lv_obj_remove_flag(s_entry, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_entry);
}

static void close_entry(void) { lv_obj_add_flag(s_entry, LV_OBJ_FLAG_HIDDEN); }
static void on_entry_cancel(lv_event_t *e) { (void)e; close_entry(); }

static void on_entry_go(lv_event_t *e)
{
    static char url[BR_URL_MAX];
    (void)e;
    br_url_from_input(lv_textarea_get_text(s_entry_ta), url, sizeof url);
    close_entry();
    if (url[0]) navigate(url, 1);
}

static void on_chip(lv_event_t *e)
{
    const char *txt = (const char *)lv_event_get_user_data(e);
    if (!txt) lv_textarea_set_text(s_entry_ta, "");
    else lv_textarea_add_text(s_entry_ta, txt);
}

static lv_obj_t *make_btn(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h,
                          const char *text, uint32_t bg, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(hb_color_text()), 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    return b;
}

static void build_entry(lv_obj_t *scr)
{
    static const char *const chips[] = { "www.", ".com", ".org", "/", 0 };
    lv_obj_t *kb, *hint, *l;
    int32_t cw = (s_w - 8) / 5;

    s_entry = lv_obj_create(scr);
    lv_obj_set_size(s_entry, s_w, s_h);
    lv_obj_set_pos(s_entry, 0, 0);
    lv_obj_set_style_bg_color(s_entry, lv_color_hex(hb_color_bg()), 0);
    lv_obj_set_style_bg_opa(s_entry, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_entry, 0, 0);
    lv_obj_set_style_radius(s_entry, 0, 0);
    lv_obj_set_style_pad_all(s_entry, 0, 0);
    lv_obj_remove_flag(s_entry, LV_OBJ_FLAG_SCROLLABLE);

    make_btn(s_entry, 4, 4, 70, 32, "Cancel", hb_color_surface(), on_entry_cancel, 0);
    l = lv_label_create(s_entry);
    lv_label_set_text(l, "Go to");
    lv_obj_set_style_text_color(l, lv_color_hex(hb_color_text()), 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 12);
    {
        lv_obj_t *go = make_btn(s_entry, s_w - 64, 4, 60, 32, "Go", hb_color_primary(), on_entry_go, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(go, 0), lv_color_hex(hb_color_on_primary()), 0);
    }

    s_entry_ta = lv_textarea_create(s_entry);
    lv_textarea_set_one_line(s_entry_ta, true);
    lv_obj_set_size(s_entry_ta, s_w - 8, 40);
    lv_obj_set_pos(s_entry_ta, 4, 42);
    lv_obj_set_style_bg_color(s_entry_ta, lv_color_hex(hb_color_surface()), 0);
    lv_obj_set_style_text_color(s_entry_ta, lv_color_hex(hb_color_text()), 0);
    lv_obj_add_state(s_entry_ta, LV_STATE_FOCUSED);   /* show the cursor */

    for (int i = 0; chips[i]; i++)
        make_btn(s_entry, 4 + i * cw, 88, cw - 4, 32, chips[i], hb_color_surface(), on_chip, (void *)chips[i]);
    make_btn(s_entry, 4 + 4 * cw, 88, cw - 4, 32, "Clear", hb_color_danger(), on_chip, 0);

    hint = lv_label_create(s_entry);
    lv_label_set_text(hint, "A site like npr.org, or words to search");
    lv_obj_set_width(hint, s_w - 8);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(hb_color_text_dim()), 0);
    lv_obj_set_pos(hint, 4, 128);

    kb = lv_obj_create(s_entry);
    lv_obj_set_size(kb, s_w, 232);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(kb, lv_color_hex(hb_color_surface()), 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_radius(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 0, 0);
    lv_obj_remove_flag(kb, LV_OBJ_FLAG_SCROLLABLE);
    hb_t9_create(kb, s_entry_ta);

    lv_obj_add_flag(s_entry, LV_OBJ_FLAG_HIDDEN);
}

/* ---- Main ------------------------------------------------------------------------------ */

static void on_tick(void)
{
    uint32_t now = hb_time_uptime_ms();
    if (s_pending_url[0]) {
        navigate(s_pending_url, 1);
        s_pending_url[0] = 0;
    } else if (s_pending_part >= 0) {
        s_part = s_pending_part;
        s_pending_part = -1;
        clear_content();
        start_render();
    }
    if (s_loading) {
        int r = fetch_step();
        if (r != FS_BUSY) {
            s_loading = 0;
            hb_wake_lock(false);
            br_strlcpy(s_cur, fetch_url(), sizeof s_cur);   /* after redirects */
            lv_label_set_text(s_status, s_page.title[0] ? s_page.title : fetch_status());
            start_render();
            update_bar();
        } else if (now - s_last_status_ms >= 200u) {
            lv_label_set_text(s_status, fetch_status());
            s_last_status_ms = now;
        }
    }
    render_step();
}

HB_APP_ENTRY(payload_entry)
{
    lv_obj_t *scr, *bar, *addr;
    int32_t bw = 36;

    hb_trace_init();
    s_net = hb_net();

    scr = lv_screen_active();
    s_w = lv_display_get_horizontal_resolution(NULL);
    s_h = lv_display_get_vertical_resolution(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(hb_color_bg()), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Top bar: back | address | reload/stop | home */
    bar = lv_obj_create(scr);
    lv_obj_set_size(bar, s_w, TOP_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(hb_color_surface()), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_back_btn = make_btn(bar, 2, 4, bw, 32, LV_SYMBOL_LEFT, hb_color_surface(), on_back, 0);
    addr = make_btn(bar, bw + 4, 4, s_w - 3 * bw - 12, 32, "", hb_color_bg(), on_addr, 0);
    s_addr_lbl = lv_obj_get_child(addr, 0);
    lv_obj_set_width(s_addr_lbl, s_w - 3 * bw - 20);
    lv_label_set_long_mode(s_addr_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_addr_lbl, &lv_font_montserrat_14, 0);
    {
        lv_obj_t *act = make_btn(bar, s_w - 2 * bw - 4, 4, bw, 32, LV_SYMBOL_REFRESH,
                                 hb_color_surface(), on_action, 0);
        s_action_lbl = lv_obj_get_child(act, 0);
    }
    make_btn(bar, s_w - bw - 2, 4, bw, 32, LV_SYMBOL_HOME, hb_color_surface(), on_home, 0);

    /* The page. */
    s_content = lv_obj_create(scr);
    lv_obj_set_size(s_content, s_w, s_h - TOP_H - STATUS_H);
    lv_obj_set_pos(s_content, 0, TOP_H);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_radius(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 8, 0);
    lv_obj_set_style_pad_row(s_content, 8, 0);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);

    /* Status line. */
    s_status = lv_label_create(scr);
    lv_obj_set_width(s_status, s_w - 12);
    lv_obj_set_pos(s_status, 6, s_h - STATUS_H + 3);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_status, lv_color_hex(hb_color_text_dim()), 0);

    build_entry(scr);
    navigate(HOME_URL, 0);
    hb_lv_set_frame_cb(on_tick);
}
