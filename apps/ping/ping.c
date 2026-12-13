/*
 * ping — check how fast the internet answers over Bluetooth tethering.
 *
 * netd gives apps TCP and UDP sockets only (lwIP is built without raw sockets),
 * so this is a TCP ping, like tcping: once a second it opens a TCP connection to
 * the target and times the handshake. A "connection refused" (RST) counts as a
 * reply too, because the host still answered; that is what makes pinging the
 * phone itself work, though the phone listens on no port.
 *
 * Everything runs from the frame callback without blocking: resolve_nb() for
 * names, non-blocking connect() and poll() with a zero timeout. The RTT is
 * therefore measured to the nearest frame tick.
 *
 * Tap the target card to step through the targets. When the link is down and
 * Tethering is off, the button connects to the phone chosen in Settings.
 */
#include "hb_sdk.h"
#include "hb_prefs.h"
#include "hb_net.h"
#include "hb_tether.h"
#include "lvgl/lvgl.h"

#define PING_INTERVAL_MS  1000u
#define PING_TIMEOUT_MS   2000u
#define DNS_TIMEOUT_MS    10000u
#define LOG_LINES         7

typedef struct {
    const char *label;     /* shown on the card                              */
    const char *host;      /* name or dotted IPv4; NULL = the phone (gateway) */
    uint16_t    port;
} target_t;

static const target_t s_targets[] = {
    { "Phone (gateway)", 0,            80  },
    { "1.1.1.1",         "1.1.1.1",    443 },
    { "8.8.8.8",         "8.8.8.8",    53  },
    { "apple.com",       "apple.com",  443 },
    { "google.com",      "google.com", 443 },
};
#define N_TARGETS ((int)(sizeof s_targets / sizeof s_targets[0]))

typedef enum { P_IDLE, P_RESOLVE, P_WAIT_SEND, P_CONNECTING } pstage_t;

static const hb_net_api_t *s_net;
static int      s_target;
static pstage_t s_stage = P_IDLE;
static int      s_sock = -1;
static uint32_t s_ip;               /* resolved target, network byte order */
static uint32_t s_t0, s_deadline, s_next_send;
static uint32_t s_seq, s_sent, s_recv, s_min, s_max, s_sum;
static uint32_t s_last_rtt;
static int      s_last_ok = -1;    /* -1 none yet, 0 lost, 1 replied */

static char     s_log[LOG_LINES][32];
static int      s_log_n;

static lv_obj_t *s_status, *s_target_lbl, *s_port_lbl, *s_rtt, *s_stats,
                *s_range, *s_log_lbl, *s_btn_lbl;
static uint32_t s_last_ui_ms;

/* ---- Small helpers ---------------------------------------------------------- */

#define put  hb_tether_put_str
#define putu hb_tether_put_u32

static int parse_ipv4(const char *s, uint32_t *out)
{
    uint32_t parts[4], n = 0, v = 0;
    int digits = 0;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') {
            v = v * 10u + (uint32_t)(*s - '0');
            if (v > 255u || ++digits > 3) return 0;
        } else if (*s == '.' || *s == 0) {
            if (!digits || n == 4) return 0;
            parts[n++] = v;
            v = 0; digits = 0;
            if (*s == 0) break;
        } else {
            return 0;
        }
    }
    if (n != 4) return 0;
    /* Network byte order: first octet in the lowest-addressed byte. */
    *out = parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
    return 1;
}

static void log_line(const char *text)
{
    int i;
    if (s_log_n == LOG_LINES) {
        for (i = 1; i < LOG_LINES; i++)
            lv_memcpy(s_log[i - 1], s_log[i], sizeof s_log[0]);
        s_log_n--;
    }
    put(s_log[s_log_n++], text);
}

static void close_sock(void)
{
    if (s_sock >= 0 && s_net)
        s_net->close(s_sock);
    s_sock = -1;
}

static int link_up(hb_net_status_t *st)
{
    if (!s_net) return 0;
    s_net->get_status(st);
    return st->state == HB_NET_UP;
}

/* ---- Ping engine ------------------------------------------------------------ */

static void reset_stats(void)
{
    s_seq = s_sent = s_recv = s_sum = s_max = 0;
    s_min = 0xffffffffu;
    s_last_ok = -1;
    s_log_n = 0;
}

static void stop_ping(void)
{
    close_sock();
    s_stage = P_IDLE;
}

static void start_ping(void)
{
    stop_ping();
    reset_stats();
    s_ip = 0;
    s_stage = P_RESOLVE;
    s_deadline = hb_time_uptime_ms() + DNS_TIMEOUT_MS;
}

static void record_reply(uint32_t rtt, int refused)
{
    char line[32], *p;
    s_recv++;
    s_sum += rtt;
    s_last_rtt = rtt;
    s_last_ok = 1;
    if (rtt < s_min) s_min = rtt;
    if (rtt > s_max) s_max = rtt;
    p = put(line, "#");
    p = putu(p, s_seq);
    p = put(p, "  ");
    p = putu(p, rtt);
    put(p, refused ? " ms (closed port)" : " ms");
    log_line(line);
}

static void record_fail(const char *why)
{
    char line[32], *p;
    s_last_ok = 0;
    p = put(line, "#");
    p = putu(p, s_seq);
    p = put(p, "  ");
    put(p, why);
    log_line(line);
}

static void send_one(uint32_t now)
{
    hb_sockaddr_in_t a = hb_sockaddr(s_ip, s_targets[s_target].port);
    int r;

    s_seq++;
    s_sent++;
    s_t0 = now;
    s_next_send = now + PING_INTERVAL_MS;

    s_sock = s_net->socket(HB_AF_INET, HB_SOCK_STREAM, 0);
    if (s_sock < 0) {
        s_sock = -1;
        record_fail("no socket");
        s_stage = P_WAIT_SEND;
        return;
    }
    s_net->set_nonblocking(s_sock, 1);
    r = s_net->connect(s_sock, &a);
    if (r == 0 || r == -HB_EISCONN || r == -HB_ECONNREFUSED) {
        /* Answered before connect() even returned. */
        record_reply(hb_time_uptime_ms() - s_t0, r == -HB_ECONNREFUSED);
        close_sock();
        s_stage = P_WAIT_SEND;
        return;
    }
    if (r != -HB_EINPROGRESS && r != -HB_EALREADY) {
        record_fail(r == -HB_EHOSTUNREACH ? "unreachable" : "connect error");
        close_sock();
        s_stage = P_WAIT_SEND;
        return;
    }
    s_deadline = now + PING_TIMEOUT_MS;
    s_stage = P_CONNECTING;
}

static void check_connect(uint32_t now)
{
    hb_pollfd_t p = { s_sock, HB_POLLOUT, 0 };
    int r = s_net->poll(&p, 1, 0);

    if (r > 0 && p.revents) {
        uint32_t rtt = now - s_t0;
        int err = 0;
        uint32_t len = sizeof err;
        s_net->getsockopt(s_sock, HB_SOL_SOCKET, HB_SO_ERROR, &err, &len);
        if (err < 0) err = -err;
        if (err == 0 && !(p.revents & (HB_POLLERR | HB_POLLHUP | HB_POLLNVAL)))
            record_reply(rtt, 0);
        else if (err == HB_ECONNREFUSED || err == HB_ECONNRESET)
            record_reply(rtt, 1);
        else if (err == HB_EHOSTUNREACH)
            record_fail("unreachable");
        else
            record_fail("error");
        close_sock();
        s_stage = P_WAIT_SEND;
        return;
    }
    if ((int32_t)(now - s_deadline) >= 0) {
        record_fail("timeout");
        close_sock();
        s_stage = P_WAIT_SEND;
    }
}

static void ping_step(void)
{
    hb_net_status_t st;
    uint32_t now = hb_time_uptime_ms();

    if (s_stage == P_IDLE)
        return;
    if (!link_up(&st)) {
        /* Link dropped: give the socket back and wait. The status line explains. */
        close_sock();
        if (s_stage == P_CONNECTING) {
            record_fail("link down");
            s_stage = P_WAIT_SEND;
        }
        return;
    }

    if (s_stage == P_RESOLVE) {
        const target_t *t = &s_targets[s_target];
        if (!t->host) {
            s_ip = st.gateway;
        } else if (!parse_ipv4(t->host, &s_ip)) {
            int r;
            if (!HB_NET_HAS_RESOLVE_NB(s_net)) {
                log_line("netd too old for DNS");
                s_stage = P_IDLE;
                return;
            }
            r = s_net->resolve_nb(t->host, &s_ip);
            if (r == -HB_EAGAIN) {
                if ((int32_t)(now - s_deadline) >= 0) {
                    log_line("DNS timeout");
                    s_stage = P_IDLE;
                }
                return;
            }
            if (r < 0) {
                log_line("DNS lookup failed");
                s_stage = P_IDLE;
                return;
            }
        }
        {
            char line[32], *p = put(line, "-> ");
            hb_tether_put_ip(p, s_ip);
            log_line(line);
        }
        s_next_send = now;
        s_stage = P_WAIT_SEND;
    }

    if (s_stage == P_WAIT_SEND && (int32_t)(now - s_next_send) >= 0)
        send_one(now);
    else if (s_stage == P_CONNECTING)
        check_connect(now);
}

/* ---- UI --------------------------------------------------------------------- */

static void refresh_target(void)
{
    char port[16], *p = put(port, "TCP port ");
    putu(p, s_targets[s_target].port);
    lv_label_set_text(s_target_lbl, s_targets[s_target].label);
    lv_label_set_text(s_port_lbl, port);
}

static void refresh(void)
{
    hb_net_status_t st;
    char buf[LOG_LINES * 32 + 8], *p;
    int i;

    /* Link status */
    if (!s_net) {
        lv_label_set_text(s_status, "Tethering unavailable");
        lv_obj_set_style_text_color(s_status, lv_color_hex(hb_color_danger()), 0);
    } else if (link_up(&st)) {
        p = put(buf, "Online  ");
        hb_tether_put_ip(p, st.ip);
        lv_label_set_text(s_status, buf);
        lv_obj_set_style_text_color(s_status, lv_color_hex(hb_color_success()), 0);
    } else {
        p = put(buf, hb_tether_state_text(st.state));
        if (st.state == HB_NET_RETRY && st.last_error) {
            p = put(p, ": ");
            put(p, hb_tether_fail_text(st.last_error));
        }
        lv_label_set_text(s_status, buf);
        lv_obj_set_style_text_color(s_status, lv_color_hex(hb_color_warning()), 0);
    }

    /* Button: Connect when the link is off, otherwise Start/Stop. */
    if (s_net && s_stage == P_IDLE && (st.state == HB_NET_OFF))
        lv_label_set_text(s_btn_lbl, LV_SYMBOL_BLUETOOTH " Connect");
    else
        lv_label_set_text(s_btn_lbl, s_stage == P_IDLE ? LV_SYMBOL_PLAY " Start"
                                                        : LV_SYMBOL_STOP " Stop");

    /* Latest result, big */
    if (s_last_ok == 1) {
        p = putu(buf, s_last_rtt);
        put(p, " ms");
        lv_label_set_text(s_rtt, buf);
    } else {
        lv_label_set_text(s_rtt, s_last_ok == 0 ? "No reply" : "-- ms");
    }

    /* Stats */
    p = put(buf, "Sent ");
    p = putu(p, s_sent);
    p = put(p, "   Recv ");
    p = putu(p, s_recv);
    p = put(p, "   Loss ");
    p = putu(p, s_sent ? (s_sent - s_recv) * 100u / s_sent : 0);
    put(p, "%");
    lv_label_set_text(s_stats, buf);

    if (s_recv) {
        p = put(buf, "min ");
        p = putu(p, s_min);
        p = put(p, " / avg ");
        p = putu(p, s_sum / s_recv);
        p = put(p, " / max ");
        p = putu(p, s_max);
        put(p, " ms");
    } else {
        put(buf, "min / avg / max");
    }
    lv_label_set_text(s_range, buf);

    /* Log, newest at the bottom */
    p = buf;
    *p = 0;
    for (i = 0; i < s_log_n; i++) {
        p = put(p, s_log[i]);
        if (i + 1 < s_log_n) p = put(p, "\n");
    }
    lv_label_set_text(s_log_lbl, buf);
}

static void on_target(lv_event_t *e)
{
    (void)e;
    s_target = (s_target + 1) % N_TARGETS;
    refresh_target();
    if (s_stage != P_IDLE)
        start_ping();            /* restart against the new target */
    else
        reset_stats();
    refresh();
}

static void on_button(lv_event_t *e)
{
    hb_net_status_t st;
    (void)e;
    if (!s_net) {
        s_net = hb_net();
        refresh();
        return;
    }
    if (s_stage != P_IDLE) {
        stop_ping();
    } else if (!link_up(&st) && st.state == HB_NET_OFF) {
        /* Bring the link up with the phone picked in Settings > Tethering. */
        const hb_tether_dev_t *d;
        hb_tether_load_devices();
        d = hb_tether_device(hb_tether_selected());
        if (d) {
            s_net->start(d->addr);
            log_line("Connecting...");
        } else {
            log_line("Pair a phone first");
        }
    } else {
        start_ping();            /* waits for the link if it is still coming up */
    }
    refresh();
}

static void on_tick(void)
{
    uint32_t now = hb_time_uptime_ms();
    ping_step();
    if (now - s_last_ui_ms >= 250u) {
        refresh();
        s_last_ui_ms = now;
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, "");
    return l;
}

HB_APP_ENTRY(payload_entry)
{
    lv_obj_t *scr, *card, *btn, *title;

    hb_trace_init();
    s_net = hb_net();
    reset_stats();

    scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(hb_color_bg()), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    title = make_label(scr, &lv_font_montserrat_24, hb_color_text());
    lv_label_set_text(title, "Ping");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    s_status = make_label(scr, &lv_font_montserrat_14, hb_color_text_dim());
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 44);

    /* Target card: tap to cycle. */
    card = lv_button_create(scr);
    lv_obj_set_size(card, 220, 56);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 68);
    lv_obj_set_style_bg_color(card, lv_color_hex(hb_color_surface()), 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_add_event_cb(card, on_target, LV_EVENT_CLICKED, NULL);
    s_target_lbl = make_label(card, &lv_font_montserrat_20, hb_color_text());
    lv_obj_align(s_target_lbl, LV_ALIGN_TOP_LEFT, 0, -4);
    s_port_lbl = make_label(card, &lv_font_montserrat_14, hb_color_text_dim());
    lv_obj_align(s_port_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 4);
    {
        lv_obj_t *chev = make_label(card, &lv_font_montserrat_20, hb_color_text_dim());
        lv_label_set_text(chev, LV_SYMBOL_RIGHT);
        lv_obj_align(chev, LV_ALIGN_RIGHT_MID, 0, 0);
    }

    /* Latest RTT, big, then the stats lines. */
    s_rtt = make_label(scr, &lv_font_montserrat_36, hb_color_primary());
    lv_obj_align(s_rtt, LV_ALIGN_TOP_MID, 0, 134);

    s_stats = make_label(scr, &lv_font_montserrat_14, hb_color_text());
    lv_obj_align(s_stats, LV_ALIGN_TOP_MID, 0, 180);
    s_range = make_label(scr, &lv_font_montserrat_14, hb_color_text_dim());
    lv_obj_align(s_range, LV_ALIGN_TOP_MID, 0, 200);

    /* Reply log. */
    s_log_lbl = make_label(scr, &lv_font_montserrat_14, hb_color_text_dim());
    lv_obj_set_width(s_log_lbl, 220);
    lv_obj_align(s_log_lbl, LV_ALIGN_TOP_LEFT, 12, 226);

    /* Start / Stop / Connect. */
    btn = lv_button_create(scr);
    lv_obj_set_size(btn, 200, 52);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(btn, lv_color_hex(hb_color_primary()), 0);
    lv_obj_set_style_radius(btn, 26, 0);
    lv_obj_add_event_cb(btn, on_button, LV_EVENT_CLICKED, NULL);
    s_btn_lbl = make_label(btn, &lv_font_montserrat_20, hb_color_on_primary());
    lv_obj_center(s_btn_lbl);

    refresh_target();
    refresh();
    hb_wake_lock(true);
    hb_lv_set_frame_cb(on_tick);
}
