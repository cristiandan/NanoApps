/*
 * fetch.c — see fetch.h.
 */
#include "hb_sdk.h"
#include "fetch.h"

#define DNS_MS          12000u
#define CONNECT_MS      12000u
#define TLS_MS          20000u
#define IDLE_MS         20000u
#define MAX_REDIRECTS   6
#define READS_PER_STEP  12          /* at most ~24 KB per frame keeps the UI smooth */

enum { ST_IDLE = 0, ST_DNS, ST_CONNECT, ST_TLS, ST_SEND, ST_RECV, ST_DONE, ST_FAIL };

static const hb_net_api_t *s_net;
static br_page_t *s_pg;
static br_html_t  s_html;
static br_http_t  s_http;
static br_url_t   s_url;
static char       s_cur[BR_URL_MAX];
static char       s_req[1024];
static int        s_req_len, s_req_off;
static int        s_state = ST_IDLE;
static int        s_sock = -1, s_tls = -1;
static int        s_redirects, s_parse_began, s_unsupported;
static uint32_t   s_deadline, s_bytes, s_ip;
static char       s_status[72];
static char       s_buf[2048];

static uint32_t now_ms(void) { return hb_time_uptime_ms(); }
static int expired(void) { return (int32_t)(now_ms() - s_deadline) >= 0; }

static void set_status(const char *a, const char *b)
{
    char *p = br_stpcpy(s_status, a);
    if (b) br_strlcpy(p, b, (int)(sizeof s_status - (size_t)(p - s_status)));
}

static void close_conn(void)
{
    if (s_tls >= 0 && s_net) s_net->tls_close(s_tls);
    s_tls = -1;
    if (s_sock >= 0 && s_net) s_net->close(s_sock);
    s_sock = -1;
}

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
    *out = parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
    return 1;
}

static int fail(const char *msg)
{
    static const char head[] = "<h2>Can't open this page</h2>";
    close_conn();
    if (!s_parse_began) {
        br_html_begin(&s_html, s_pg, s_cur, 0, 0);
        br_html_feed(&s_html, head, (int)sizeof head - 1);
        s_parse_began = 1;
    }
    br_html_end(&s_html);
    br_page_note(s_pg, msg);
    if (s_cur[0]) br_page_note(s_pg, s_cur);
    set_status(msg, 0);
    s_state = ST_FAIL;
    return FS_FAIL;
}

static int fail_host(const char *what)
{
    static char msg[BR_HOST_MAX + 48];
    char *p = br_stpcpy(msg, what);
    br_stpcpy(p, s_url.host);
    return fail(msg);
}

static int sink(void *ctx, const char *d, int n)
{
    (void)ctx;
    if (!s_parse_began) {
        const char *ct = s_http.content_type;
        int plain = 0, html = 1;
        if (ct[0]) {
            const char *p;
            plain = ct[0] == 't' && ct[1] == 'e' && ct[2] == 'x' && ct[3] == 't' && ct[4] == '/' &&
                    ct[5] == 'p' && ct[6] == 'l';
            html = 0;
            for (p = ct; *p; p++)
                if ((p[0] == 'h' && p[1] == 't' && p[2] == 'm' && p[3] == 'l') ||
                    (p[0] == 'x' && p[1] == 'm' && p[2] == 'l'))
                    html = 1;
        }
        s_parse_began = 1;
        br_html_begin(&s_html, s_pg, s_cur, plain, s_http.latin1);
        if (!plain && !html) { s_unsupported = 1; return 1; }
    }
    return br_html_feed(&s_html, d, n);
}

static void open_url(const char *url);

static int finish(void)
{
    close_conn();
    if (s_http.status >= 300 && s_http.status < 400 && s_http.location[0]) {
        static char next[BR_URL_MAX];
        if (++s_redirects > MAX_REDIRECTS) return fail("The site redirected too many times.");
        if (!br_url_resolve(s_cur, s_http.location, next, sizeof next))
            return fail("The site sent the browser to an address it can't open.");
        open_url(next);
        return s_state == ST_FAIL ? FS_FAIL : FS_BUSY;
    }
    if (!s_parse_began) br_html_begin(&s_html, s_pg, s_cur, 0, 0);
    s_parse_began = 1;
    br_html_end(&s_html);
    if (s_unsupported) {
        static char msg[160];
        char *p = br_stpcpy(msg, "This is a ");
        p = br_stpcpy(p, s_http.content_type);
        br_stpcpy(p, " file. The browser only shows web pages and text.");
        br_page_note(s_pg, msg);
    } else if (s_pg->truncated) {
        br_page_note(s_pg, "The rest of this page was too long for the iPod.");
    }
    if (s_http.status >= 400) {
        static char msg[48];
        char *p = br_stpcpy(msg, "The site answered with error ");
        br_utoa(p, (uint32_t)s_http.status);
        br_page_note(s_pg, msg);
    } else if (!s_pg->nblocks) {
        br_page_note(s_pg, "This page has no text to show.");
    }
    set_status(s_pg->title[0] ? s_pg->title : s_url.host, 0);
    s_state = ST_DONE;
    return FS_DONE;
}

static void open_url(const char *url)
{
    hb_net_status_t st;
    close_conn();
    br_strlcpy(s_cur, url, sizeof s_cur);
    s_parse_began = 0;
    s_unsupported = 0;
    s_bytes = 0;
    s_url.host[0] = 0;
    br_http_begin(&s_http);
    if (!s_net) { fail("Networking isn't available: netd is not installed."); return; }
    if (!br_url_parse(url, &s_url)) { fail("That isn't an address the browser can open."); return; }
    s_net->get_status(&st);
    if (st.state != HB_NET_UP) {
        fail("Not online. Turn on Tethering in Settings and wait for it to connect.");
        return;
    }
    if (s_url.https && !HB_NET_HAS_TLS(s_net)) { fail("This netd can't open https pages."); return; }
    s_req_len = br_http_request(&s_url, s_req, sizeof s_req);
    if (!s_req_len) { fail("That address is too long."); return; }
    s_req_off = 0;
    s_state = ST_DNS;
    s_deadline = now_ms() + DNS_MS;
    set_status(s_redirects ? "Redirecting to " : "Looking up ", s_url.host);
}

void fetch_begin(const hb_net_api_t *net, const char *url, br_page_t *pg)
{
    close_conn();
    s_net = net;
    s_pg = pg;
    s_redirects = 0;
    open_url(url);
}

static int start_connect(void)
{
    hb_sockaddr_in_t a = hb_sockaddr(s_ip, s_url.port);
    int r;
    s_sock = s_net->socket(HB_AF_INET, HB_SOCK_STREAM, 0);
    if (s_sock < 0) { s_sock = -1; return fail("Out of network connections. Try again."); }
    s_net->set_nonblocking(s_sock, 1);
    r = s_net->connect(s_sock, &a);
    if (r < 0 && r != -HB_EINPROGRESS && r != -HB_EALREADY && r != -HB_EISCONN)
        return fail_host("Couldn't connect to ");
    s_state = ST_CONNECT;
    s_deadline = now_ms() + CONNECT_MS;
    set_status("Connecting to ", s_url.host);
    return FS_BUSY;
}

static int step_recv(void)
{
    for (int i = 0; i < READS_PER_STEP; i++) {
        int n = s_tls >= 0 ? s_net->tls_recv(s_tls, s_buf, sizeof s_buf)
                           : s_net->recv(s_sock, s_buf, sizeof s_buf, 0);
        if (n > 0) {
            int r;
            s_bytes += (uint32_t)n;
            s_deadline = now_ms() + IDLE_MS;
            r = br_http_feed(&s_http, s_buf, n, sink, 0);
            if (r < 0) return fail("The site sent a reply the browser doesn't understand.");
            if (r > 0) return finish();
            continue;
        }
        if (n == -HB_EAGAIN) break;
        /* Closed (0) or an error. Many servers end TLS without a goodbye, so once the
         * body has started, an abrupt end still counts as the end of the page. */
        if (br_http_eof(&s_http) || s_parse_began) return finish();
        return fail(n == 0 ? "The site closed the connection without answering."
                           : "Lost the connection while loading.");
    }
    if (expired()) {
        if (s_parse_began) return finish();
        return fail_host("No answer from ");
    }
    {
        char *p = br_stpcpy(s_status, "Loading ");
        p = br_utoa(p, (s_bytes + 1023u) / 1024u);
        p = br_stpcpy(p, " KB from ");
        br_strlcpy(p, s_url.host, (int)(sizeof s_status - (size_t)(p - s_status)));
    }
    return FS_BUSY;
}

int fetch_step(void)
{
    switch (s_state) {
    case ST_IDLE: return FS_IDLE;
    case ST_DONE: return FS_DONE;
    case ST_FAIL: return FS_FAIL;

    case ST_DNS: {
        int r;
        if (parse_ipv4(s_url.host, &s_ip)) return start_connect();
        if (!HB_NET_HAS_RESOLVE_NB(s_net)) return fail("This netd is too old to look up names.");
        r = s_net->resolve_nb(s_url.host, &s_ip);
        if (r == 0) return start_connect();
        if (r == -HB_EAGAIN) return expired() ? fail_host("Timed out looking up ") : FS_BUSY;
        return fail_host("Can't find the site ");
    }

    case ST_CONNECT: {
        hb_pollfd_t p = { s_sock, HB_POLLOUT, 0 };
        int r = s_net->poll(&p, 1, 0);
        if (r > 0 && p.revents) {
            int err = 0;
            uint32_t len = sizeof err;
            s_net->getsockopt(s_sock, HB_SOL_SOCKET, HB_SO_ERROR, &err, &len);
            if (err || (p.revents & (HB_POLLERR | HB_POLLHUP | HB_POLLNVAL)))
                return fail_host("Couldn't connect to ");
            if (s_url.https) {
                s_tls = s_net->tls_open(s_sock, s_url.host);
                if (s_tls < 0) {
                    s_tls = -1;
                    return fail("Secure connections are busy or out of memory. Try again.");
                }
                s_state = ST_TLS;
                s_deadline = now_ms() + TLS_MS;
                set_status("Securing connection to ", s_url.host);
            } else {
                s_state = ST_SEND;
                s_deadline = now_ms() + CONNECT_MS;
            }
            return FS_BUSY;
        }
        return expired() ? fail_host("Timed out connecting to ") : FS_BUSY;
    }

    case ST_TLS: {
        int r = s_net->tls_handshake(s_tls);
        if (r == 0) {
            s_state = ST_SEND;
            s_deadline = now_ms() + CONNECT_MS;
            return FS_BUSY;
        }
        if (r == -HB_EAGAIN) return expired() ? fail_host("Timed out securing ") : FS_BUSY;
        if (r == -HB_ETLS_TIME)
            return fail("Secure connection failed: check the iPod's date and time.");
        if (r == -HB_ETLS_CERT)
            return fail("Secure connection failed: the site's certificate isn't trusted.");
        if (r == -HB_ENOMEM || r == -HB_ETLS_NOENT)
            return fail("Secure connection failed: out of memory.");
        return fail("Secure connection failed.");
    }

    case ST_SEND: {
        int n = s_tls >= 0 ? s_net->tls_send(s_tls, s_req + s_req_off, (uint32_t)(s_req_len - s_req_off))
                           : s_net->send(s_sock, s_req + s_req_off, (uint32_t)(s_req_len - s_req_off), 0);
        if (n > 0) s_req_off += n;
        else if (n != -HB_EAGAIN) return fail("Lost the connection while asking for the page.");
        if (s_req_off >= s_req_len) {
            s_state = ST_RECV;
            s_deadline = now_ms() + IDLE_MS;
            set_status("Waiting for ", s_url.host);
            return FS_BUSY;
        }
        return expired() ? fail_host("Timed out talking to ") : FS_BUSY;
    }

    case ST_RECV:
        return step_recv();
    }
    return FS_FAIL;
}

void fetch_stop(void)
{
    if (s_state == ST_DONE || s_state == ST_FAIL || s_state == ST_IDLE) return;
    close_conn();
    if (!s_parse_began) {
        fail("Stopped.");
        return;
    }
    br_html_end(&s_html);
    br_page_note(s_pg, "Stopped loading.");
    set_status("Stopped", 0);
    s_state = ST_DONE;
}

const char *fetch_status(void) { return s_status; }
const char *fetch_url(void) { return s_cur; }
