/*
 * bcore.c — see bcore.h.
 */
#include "bcore.h"

/* ---- String helpers -------------------------------------------------------- */

int br_strlen(const char *s) { int n = 0; while (s[n]) n++; return n; }

char *br_stpcpy(char *d, const char *s)
{
    while (*s) *d++ = *s++;
    *d = 0;
    return d;
}

void br_strlcpy(char *d, const char *s, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    for (; i < cap - 1 && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}

char *br_utoa(char *d, uint32_t v)
{
    char t[10];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) *d++ = t[--n];
    *d = 0;
    return d;
}

static int lc(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int is_alpha(int c) { c = lc(c); return c >= 'a' && c <= 'z'; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_alnum(int c) { return is_alpha(c) || is_digit(c); }
static int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static int istarts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (lc(*s) != lc(*prefix)) return 0;
        s++; prefix++;
    }
    return 1;
}

static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (lc(*a) != lc(*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}

static const char *icontains(const char *s, const char *needle)
{
    for (; *s; s++)
        if (istarts(s, needle)) return s;
    return 0;
}

static const char HEX[] = "0123456789ABCDEF";

static int hexval(int c)
{
    if (is_digit(c)) return c - '0';
    c = lc(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* ---- URLs ---------------------------------------------------------------- */

int br_url_parse(const char *s, br_url_t *u)
{
    const char *p;
    int n = 0;
    if (istarts(s, "https://")) { u->https = 1; u->port = 443; p = s + 8; }
    else if (istarts(s, "http://")) { u->https = 0; u->port = 80; p = s + 7; }
    else return 0;
    while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':') {
        if (n >= BR_HOST_MAX - 1) return 0;
        u->host[n++] = (char)lc(*p++);
    }
    u->host[n] = 0;
    if (!n) return 0;
    if (*p == ':') {
        uint32_t port = 0;
        int digits = 0;
        p++;
        while (is_digit(*p)) {
            port = port * 10u + (uint32_t)(*p++ - '0');
            if (port > 65535u) return 0;
            digits++;
        }
        if (!digits || !port) return 0;
        u->port = (uint16_t)port;
    }
    n = 0;
    if (*p != '/') u->path[n++] = '/';
    while (*p && *p != '#') {
        if (n >= BR_URL_MAX - 1) return 0;
        u->path[n++] = *p++;
    }
    u->path[n] = 0;
    return 1;
}

static int scheme_len(const char *r)
{
    int i = 0;
    if (!is_alpha(r[0])) return 0;
    while (is_alnum(r[i]) || r[i] == '+' || r[i] == '-' || r[i] == '.') i++;
    return r[i] == ':' ? i : 0;
}

/* Remove "." and ".." segments from the path of the absolute URL in `url`. */
static void remove_dots(char *url)
{
    static char out[BR_URL_MAX * 2];
    char *p = url, *start, *end, *tail;
    const char *s;
    int o = 0;
    while (*p && !(p[0] == ':' && p[1] == '/' && p[2] == '/')) p++;
    if (!*p) return;
    p += 3;
    while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    if (*p != '/') {                        /* no path: "http://host" -> "http://host/" */
        int len = br_strlen(p);
        for (int i = len; i >= 0; i--) p[i + 1] = p[i];
        *p = '/';
    }
    start = p;
    end = start;
    while (*end && *end != '?') end++;
    s = start;
    while (s < end) {
        const char *seg = s + 1, *e = seg;
        int len;
        while (e < end && *e != '/') e++;
        len = (int)(e - seg);
        if (len == 1 && seg[0] == '.') {
            if (e == end) out[o++] = '/';
        } else if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;
            if (e == end) out[o++] = '/';
        } else {
            out[o++] = '/';
            for (int i = 0; i < len; i++) out[o++] = seg[i];
        }
        s = e;
    }
    if (o == 0) out[o++] = '/';
    /* out is never longer than the original path, so this fits in place. */
    tail = start + o;
    {   /* move the query down first (tail <= end, so a forward copy is safe) */
        int i = 0;
        do { tail[i] = end[i]; } while (end[i++]);
    }
    for (int i = 0; i < o; i++) start[i] = out[i];
}

static int needs_escape(unsigned char c)
{
    return c <= 0x20 || c >= 0x7f || c == '"' || c == '<' || c == '>' || c == '\\' ||
           c == '^' || c == '`' || c == '{' || c == '|' || c == '}';
}

int br_url_resolve(const char *base, const char *ref, char *out, int cap)
{
    static char abs[BR_URL_MAX * 2];
    static char clean[BR_URL_MAX];
    char *a = abs, *a_end = abs + sizeof abs - 1;
    const char *r;
    int n = 0, o = 0, sl;

    /* Trim and drop tabs/newlines (as browsers do). */
    while (is_space(*ref)) ref++;
    for (r = ref; *r && n < (int)sizeof clean - 1; r++)
        if (*r != '\t' && *r != '\n' && *r != '\r') clean[n++] = *r;
    while (n > 0 && clean[n - 1] == ' ') n--;
    clean[n] = 0;
    if (!n || clean[0] == '#') return 0;

    sl = scheme_len(clean);
    if (sl) {
        if (!((sl == 4 && istarts(clean, "http")) || (sl == 5 && istarts(clean, "https"))))
            return 0;
        a = br_stpcpy(a, clean);
    } else if (clean[0] == '/' && clean[1] == '/') {
        a = br_stpcpy(a, istarts(base, "https:") ? "https:" : "http:");
        a = br_stpcpy(a, clean);
    } else {
        br_url_t bu;
        const char *q;
        if (!br_url_parse(base, &bu)) return 0;
        a = br_stpcpy(a, bu.https ? "https://" : "http://");
        a = br_stpcpy(a, bu.host);
        if (bu.port != (bu.https ? 443 : 80)) { *a++ = ':'; a = br_utoa(a, bu.port); }
        if (clean[0] == '/') {
            /* root-relative */
        } else if (clean[0] == '?') {
            for (q = bu.path; *q && *q != '?'; q++) *a++ = *q;
        } else {
            const char *last = bu.path;
            for (q = bu.path; *q && *q != '?'; q++)
                if (*q == '/') last = q;
            for (q = bu.path; q <= last; q++) *a++ = *q;
        }
        *a = 0;
        if (a + br_strlen(clean) >= a_end) return 0;
        a = br_stpcpy(a, clean);
    }
    remove_dots(abs);

    for (a = abs; *a && *a != '#'; a++) {
        unsigned char c = (unsigned char)*a;
        if (needs_escape(c)) {
            if (o + 3 >= cap) return 0;
            out[o++] = '%'; out[o++] = HEX[c >> 4]; out[o++] = HEX[c & 15];
        } else {
            if (o + 1 >= cap) return 0;
            out[o++] = (char)c;
        }
    }
    out[o] = 0;
    {
        br_url_t chk;
        return br_url_parse(out, &chk);
    }
}

void br_url_from_input(const char *in, char *out, int cap)
{
    static char tmp[BR_URL_MAX];
    int n, has_space = 0, has_dot = 0, o;
    const char *p;
    while (is_space(*in)) in++;
    n = br_strlen(in);
    while (n > 0 && is_space(in[n - 1])) n--;
    out[0] = 0;
    if (!n) return;
    for (int i = 0; i < n; i++) {
        if (in[i] == ' ') has_space = 1;
        if (in[i] == '.') has_dot = 1;
    }
    if (!has_space && (has_dot || istarts(in, "localhost") || scheme_len(in))) {
        o = 0;
        if (!istarts(in, "http://") && !istarts(in, "https://")) {
            br_strlcpy(tmp, "https://", sizeof tmp);
            o = 8;
        }
        for (int i = 0; i < n && o < (int)sizeof tmp - 1; i++) tmp[o++] = in[i];
        tmp[o] = 0;
        if (br_url_resolve("https://localhost/", tmp, out, cap))
            return;
    }
    /* A search. */
    br_strlcpy(out, BR_SEARCH_PREFIX, cap);
    o = br_strlen(out);
    for (p = in; p < in + n && o + 4 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (is_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else if (c == ' ') out[o++] = '+';
        else { out[o++] = '%'; out[o++] = HEX[c >> 4]; out[o++] = HEX[c & 15]; }
    }
    out[o] = 0;
}

/* ---- HTTP ------------------------------------------------------------------ */

int br_http_request(const br_url_t *u, char *out, int cap)
{
    static const char tail[] =
        "\r\nUser-Agent: Mozilla/5.0 (iPod nano; NanoApps) Lynx-like text browser\r\n"
        "Accept: text/html,application/xhtml+xml,text/plain;q=0.9,*/*;q=0.1\r\n"
        "Accept-Language: en\r\n"
        "Accept-Encoding: identity\r\n"
        "Connection: close\r\n\r\n";
    char *p = out;
    if (cap < br_strlen(u->path) + br_strlen(u->host) + (int)sizeof tail + 32)
        return 0;
    p = br_stpcpy(p, "GET ");
    p = br_stpcpy(p, u->path);
    p = br_stpcpy(p, " HTTP/1.1\r\nHost: ");
    p = br_stpcpy(p, u->host);
    if (u->port != (u->https ? 443 : 80)) { *p++ = ':'; p = br_utoa(p, u->port); }
    p = br_stpcpy(p, tail);
    return (int)(p - out);
}

void br_http_begin(br_http_t *h)
{
    h->state = HT_STATUS;
    h->linelen = 0;
    h->status = 0;
    h->chunked = 0;
    h->content_length = -1;
    h->body_seen = 0;
    h->chunk_left = 0;
    h->location[0] = 0;
    h->content_type[0] = 0;
    h->latin1 = 0;
}

static void http_header(br_http_t *h, char *line)
{
    char *v = line;
    while (*v && *v != ':') v++;
    if (!*v) return;
    *v++ = 0;
    while (*v == ' ' || *v == '\t') v++;
    if (ieq(line, "content-length")) {
        int32_t n = 0;
        while (is_digit(*v) && n < 100000000) n = n * 10 + (*v++ - '0');
        h->content_length = n;
    } else if (ieq(line, "transfer-encoding")) {
        if (icontains(v, "chunked")) h->chunked = 1;
    } else if (ieq(line, "location")) {
        br_strlcpy(h->location, v, sizeof h->location);
    } else if (ieq(line, "content-type")) {
        int i = 0;
        for (; v[i] && i < (int)sizeof h->content_type - 1; i++) h->content_type[i] = (char)lc(v[i]);
        h->content_type[i] = 0;
        if (icontains(v, "iso-8859-1") || icontains(v, "windows-1252") || icontains(v, "latin1"))
            h->latin1 = 1;
    }
}

static void http_line(br_http_t *h)
{
    char *line = h->line;
    switch (h->state) {
    case HT_STATUS:
        if (!line[0]) return;                       /* stray blank line */
        if (!istarts(line, "HTTP/")) { h->state = HT_ERROR; return; }
        while (*line && *line != ' ') line++;
        while (*line == ' ') line++;
        h->status = 0;
        while (is_digit(*line)) h->status = h->status * 10 + (*line++ - '0');
        h->state = h->status ? HT_HEADERS : HT_ERROR;
        return;
    case HT_HEADERS:
        if (line[0]) { http_header(h, line); return; }
        if (h->status >= 100 && h->status < 200) {  /* 100 Continue: another status follows */
            h->state = HT_STATUS;
            h->chunked = 0; h->content_length = -1; h->location[0] = 0;
            return;
        }
        if (h->status == 204 || h->status == 304 ||
            (h->status >= 300 && h->status < 400 && h->location[0]))
            h->state = HT_DONE;
        else if (h->chunked)
            h->state = HT_CHUNK_SIZE;
        else if (h->content_length == 0)
            h->state = HT_DONE;
        else
            h->state = HT_BODY;
        return;
    case HT_CHUNK_END:
        h->state = HT_CHUNK_SIZE;
        if (!line[0]) return;
        /* fall through - tolerate a missing CRLF */
    case HT_CHUNK_SIZE: {
        uint32_t n = 0;
        int d, digits = 0;
        if (!line[0]) return;
        while ((d = hexval(*line)) >= 0 && digits < 8) { n = n * 16u + (uint32_t)d; line++; digits++; }
        if (!digits) { h->state = HT_ERROR; return; }
        if (n == 0) h->state = HT_TRAILERS;
        else { h->chunk_left = n; h->state = HT_CHUNK_DATA; }
        return;
    }
    case HT_TRAILERS:
        if (!line[0]) h->state = HT_DONE;
        return;
    default:
        return;
    }
}

int br_http_feed(br_http_t *h, const char *data, int len, br_body_sink_t sink, void *ctx)
{
    int i = 0;
    while (i < len) {
        switch (h->state) {
        case HT_STATUS: case HT_HEADERS: case HT_CHUNK_SIZE: case HT_CHUNK_END: case HT_TRAILERS: {
            char c = data[i++];
            if (c == '\n') {
                if (h->linelen && h->line[h->linelen - 1] == '\r') h->linelen--;
                h->line[h->linelen] = 0;
                http_line(h);
                h->linelen = 0;
            } else if (h->linelen < (int)sizeof h->line - 1) {
                h->line[h->linelen++] = c;
            }
            break;
        }
        case HT_BODY: {
            int n = len - i;
            if (h->content_length >= 0) {
                uint32_t left = (uint32_t)h->content_length - h->body_seen;
                if ((uint32_t)n > left) n = (int)left;
            }
            if (n > 0 && sink && sink(ctx, data + i, n)) { h->state = HT_DONE; return 1; }
            h->body_seen += (uint32_t)n;
            i += n;
            if (h->content_length >= 0 && h->body_seen >= (uint32_t)h->content_length)
                h->state = HT_DONE;
            break;
        }
        case HT_CHUNK_DATA: {
            int n = len - i;
            if ((uint32_t)n > h->chunk_left) n = (int)h->chunk_left;
            if (n > 0 && sink && sink(ctx, data + i, n)) { h->state = HT_DONE; return 1; }
            h->chunk_left -= (uint32_t)n;
            h->body_seen += (uint32_t)n;
            i += n;
            if (!h->chunk_left) h->state = HT_CHUNK_END;
            break;
        }
        case HT_DONE:
            return 1;
        default:
            return -1;
        }
        if (h->state == HT_DONE) return 1;
        if (h->state == HT_ERROR) return -1;
    }
    return h->state == HT_DONE ? 1 : 0;
}

int br_http_eof(br_http_t *h)
{
    if (h->state == HT_DONE) return 1;
    if (h->state == HT_BODY && h->content_length < 0) { h->state = HT_DONE; return 1; }
    return 0;
}

/* ---- Characters -------------------------------------------------------------- */

#define BULLET "\xE2\x80\xA2"        /* U+2022, in LVGL's built-in fonts */

static const char *const s_a0[32] = {
    " ", "!", "c", "GBP", "$", "Y", "|", "S", "\"", "(c)", "a", "<<", "-", "", "(R)", "-",
    "o", "+/-", "2", "3", "'", "u", "P", "-", ",", "1", "o", ">>", "1/4", "1/2", "3/4", "?",
};
static const char s_c0[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
static const char s_100[] =
    "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiJjJjKkkLlLlLlLlLlNnNnNnnNnOoOo"
    "OoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";

/* Write what we can show for code point `cp` into `out` (NUL-terminated).
 * Returns 1, or 0 when it has no stand-in (the caller shows '?'). */
static int translit(uint32_t cp, char out[8])
{
    out[0] = out[1] = 0;
    if (cp < 0x80) {
        if (cp >= 0x20 && cp < 0x7f) out[0] = (char)cp;
        else if (cp == '\t' || cp == '\n' || cp == '\r') out[0] = (char)cp;
        return 1;                                     /* other controls: nothing */
    }
    if (cp < 0xa0) return 1;                          /* C1 controls */
    if (cp < 0xc0) { br_strlcpy(out, s_a0[cp - 0xa0], 8); return 1; }
    if (cp < 0x100) {
        if (cp == 0xc6) br_strlcpy(out, "AE", 8);
        else if (cp == 0xe6) br_strlcpy(out, "ae", 8);
        else if (cp == 0xdf) br_strlcpy(out, "ss", 8);
        else if (cp == 0xde) br_strlcpy(out, "Th", 8);
        else if (cp == 0xfe) br_strlcpy(out, "th", 8);
        else out[0] = s_c0[cp - 0xc0];
        return 1;
    }
    if (cp < 0x180) {
        if (cp == 0x152) br_strlcpy(out, "OE", 8);
        else if (cp == 0x153) br_strlcpy(out, "oe", 8);
        else out[0] = s_100[cp - 0x100];
        return 1;
    }
    switch (cp) {
    case 0x218: out[0] = 'S'; return 1;
    case 0x219: out[0] = 's'; return 1;
    case 0x21a: out[0] = 'T'; return 1;
    case 0x21b: out[0] = 't'; return 1;
    case 0x2022: case 0x2023: case 0x25cf: case 0x25e6: br_strlcpy(out, BULLET, 8); return 1;
    case 0x2026: br_strlcpy(out, "...", 8); return 1;
    case 0x2016: out[0] = '|'; return 1;
    case 0x2020: case 0x2021: out[0] = '+'; return 1;
    case 0x2030: out[0] = '%'; return 1;
    case 0x2032: out[0] = '\''; return 1;
    case 0x2033: out[0] = '"'; return 1;
    case 0x2039: out[0] = '<'; return 1;
    case 0x203a: out[0] = '>'; return 1;
    case 0x2044: case 0x2215: out[0] = '/'; return 1;
    case 0x20ac: br_strlcpy(out, "EUR", 8); return 1;
    case 0x2122: br_strlcpy(out, "TM", 8); return 1;
    case 0x2190: br_strlcpy(out, "<-", 8); return 1;
    case 0x2192: br_strlcpy(out, "->", 8); return 1;
    case 0x2191: case 0x25b2: case 0x25b4: out[0] = '^'; return 1;
    case 0x2193: case 0x25bc: case 0x25be: out[0] = 'v'; return 1;
    case 0x2212: out[0] = '-'; return 1;
    case 0x2713: case 0x2714: out[0] = 'v'; return 1;
    case 0x2715: case 0x2716: case 0x2717: case 0x2718: out[0] = 'x'; return 1;
    case 0x2605: case 0x2606: case 0x2731: out[0] = '*'; return 1;
    case 0x200b: case 0x200c: case 0x200d: case 0x200e: case 0x200f:
    case 0x2060: case 0xfeff: case 0xfe0f: return 1;   /* invisible */
    default: break;
    }
    if (cp >= 0x2000 && cp <= 0x200a) { out[0] = ' '; return 1; }
    if (cp == 0x202f || cp == 0x205f || cp == 0x3000) { out[0] = ' '; return 1; }
    if (cp >= 0x2010 && cp <= 0x2015) { out[0] = '-'; return 1; }
    if (cp >= 0x2018 && cp <= 0x201b) { out[0] = '\''; return 1; }
    if (cp >= 0x201c && cp <= 0x201f) { out[0] = '"'; return 1; }
    if (cp >= 0x300 && cp <= 0x36f) return 1;          /* combining accents */
    return 0;
}

static uint32_t win1252(uint8_t b)
{
    static const uint16_t t[32] = {
        0x20ac, 0, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021, 0x2c6, 0x2030, 0x160, 0x2039, 0x152, 0, 0x17d, 0,
        0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0, 0x17e, 0x178,
    };
    if (b >= 0x80 && b < 0xa0) return t[b - 0x80] ? t[b - 0x80] : '?';
    return b;
}

/* Entities: returns the code point, 0 for "show nothing", 0xffffffff if unknown. */
static uint32_t entity_cp(const char *e)
{
    static const struct { const char *n; uint32_t cp; } tab[] = {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
        { "nbsp", 0xa0 }, { "mdash", 0x2014 }, { "ndash", 0x2013 }, { "hellip", 0x2026 },
        { "rsquo", 0x2019 }, { "lsquo", 0x2018 }, { "ldquo", 0x201c }, { "rdquo", 0x201d },
        { "sbquo", 0x201a }, { "bdquo", 0x201e }, { "laquo", 0xab }, { "raquo", 0xbb },
        { "lsaquo", 0x2039 }, { "rsaquo", 0x203a }, { "copy", 0xa9 }, { "reg", 0xae },
        { "trade", 0x2122 }, { "middot", 0xb7 }, { "bull", 0x2022 }, { "deg", 0xb0 },
        { "euro", 0x20ac }, { "pound", 0xa3 }, { "yen", 0xa5 }, { "cent", 0xa2 },
        { "times", 0xd7 }, { "divide", 0xf7 }, { "minus", 0x2212 }, { "plusmn", 0xb1 },
        { "frac12", 0xbd }, { "frac14", 0xbc }, { "frac34", 0xbe }, { "sect", 0xa7 },
        { "para", 0xb6 }, { "szlig", 0xdf }, { "aelig", 0xe6 }, { "AElig", 0xc6 },
        { "larr", 0x2190 }, { "rarr", 0x2192 }, { "uarr", 0x2191 }, { "darr", 0x2193 },
        { "thinsp", 0x2009 }, { "ensp", 0x2002 }, { "emsp", 0x2003 }, { "iexcl", 0xa1 },
        { "iquest", 0xbf }, { "prime", 0x2032 }, { "Prime", 0x2033 },
        { "shy", 0 }, { "zwj", 0 }, { "zwnj", 0 }, { "lrm", 0 }, { "rlm", 0 },
    };
    static const char *const marks[] = { "acute", "grave", "uml", "circ", "tilde", "cedil", "ring", "slash", "caron" };
    int n = br_strlen(e);
    if (e[0] == '#') {
        uint32_t v = 0;
        int i = 1, base = 10, digits = 0;
        if (e[1] == 'x' || e[1] == 'X') { base = 16; i = 2; }
        for (; e[i]; i++) {
            int d = base == 16 ? hexval(e[i]) : (is_digit(e[i]) ? e[i] - '0' : -1);
            if (d < 0 || v > 0x10ffff) return 0xffffffffu;
            v = v * (uint32_t)base + (uint32_t)d;
            digits++;
        }
        if (!digits) return 0xffffffffu;
        if (v >= 0x80 && v < 0xa0) return win1252((uint8_t)v);   /* what pages mean */
        return v;
    }
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) {
        const char *a = tab[i].n, *b = e;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return tab[i].cp;
    }
    /* "eacute", "Ouml", "ccedil", ... -> the bare letter. */
    if (n >= 3 && is_alpha(e[0])) {
        for (unsigned i = 0; i < sizeof marks / sizeof marks[0]; i++)
            if (ieq(e + 1, marks[i])) return (uint32_t)(unsigned char)e[0];
    }
    return 0xffffffffu;
}

/* ---- Page building ------------------------------------------------------------ */

enum { S_TEXT = 0, S_ENT, S_TAG, S_COMMENT, S_RAW, S_RAWCLOSE };

#define TEXT_ROOM    (BR_TEXT_MAX - 512)     /* keep room for notes and NULs */
#define BLOCK_ROOM   (BR_BLOCKS_MAX - 4)
#define SPAN_ROOM    (BR_SPANS_MAX - 4)

/* Elements whose whole content is dropped (tags inside still nest). */
static const char *const s_skip[] = {
    "svg", "select", "iframe", "template", "math", "object", "canvas", "video", "audio",
    "map", "datalist", "dialog", "noembed", "button", 0
};
static const char *const s_void[] = {
    "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source",
    "track", "wbr", "param", 0
};
static const char *const s_blocks[] = {
    "p", "div", "section", "article", "main", "header", "footer", "aside", "nav", "form",
    "table", "tr", "dl", "dt", "dd", "figure", "figcaption", "center", "address", "details",
    "summary", "fieldset", "tbody", "thead", "tfoot", "caption", "legend", "ul", "ol",
    "h1", "h2", "h3", "h4", "h5", "h6", "li", "blockquote", "pre", "body", "html", 0
};

static int in_list(const char *name, const char *const *list)
{
    for (; *list; list++)
        if (ieq(name, *list)) return 1;
    return 0;
}

static void put_byte(br_html_t *h, char c)
{
    br_page_t *pg = h->pg;
    if (pg->text_len >= TEXT_ROOM) { h->full = 1; pg->truncated = 1; return; }
    pg->text[pg->text_len++] = c;
    pg->spans[pg->nspans].len++;
}

static void end_span(br_html_t *h)
{
    br_page_t *pg = h->pg;
    if (!h->span_open) return;
    h->span_open = 0;
    if (pg->spans[pg->nspans].len == 0) return;     /* empty: just don't keep it */
    pg->text[pg->text_len++] = 0;
    pg->nspans++;
    pg->blocks[pg->nblocks].nspans++;
}

static int ensure_block(br_html_t *h)
{
    br_page_t *pg = h->pg;
    if (h->block_open) return 1;
    if (pg->nblocks >= BLOCK_ROOM) { h->full = 1; pg->truncated = 1; return 0; }
    br_block_t *b = &pg->blocks[pg->nblocks];
    b->kind = (uint8_t)h->next_kind;
    b->depth = (uint8_t)h->depth;
    b->nspans = 0;
    b->first_span = (uint16_t)pg->nspans;
    h->block_open = 1;
    h->block_has_text = 0;
    h->pending_space = 0;
    h->newlines = 0;
    return 1;
}

static int ensure_span(br_html_t *h)
{
    br_page_t *pg = h->pg;
    if (!ensure_block(h)) return 0;
    if (h->span_open) return 1;
    if (pg->nspans >= SPAN_ROOM || pg->text_len >= TEXT_ROOM) { h->full = 1; pg->truncated = 1; return 0; }
    pg->spans[pg->nspans].off = pg->text_len;
    pg->spans[pg->nspans].len = 0;
    pg->spans[pg->nspans].link = (int16_t)h->cur_link;
    h->span_open = 1;
    return 1;
}

static void end_block(br_html_t *h)
{
    br_page_t *pg = h->pg;
    if (h->span_open) {     /* trim trailing line breaks */
        br_span_t *s = &pg->spans[pg->nspans];
        while (s->len && (pg->text[pg->text_len - 1] == '\n' || pg->text[pg->text_len - 1] == ' ')) {
            pg->text_len--;
            s->len--;
        }
    }
    end_span(h);
    if (h->block_open) {
        h->block_open = 0;
        if (pg->blocks[pg->nblocks].nspans) pg->nblocks++;
        else pg->nspans = pg->blocks[pg->nblocks].first_span;
    }
    h->next_kind = BK_P;
    h->pending_space = 0;
}

static void break_block(br_html_t *h, br_block_kind_t kind, int depth)
{
    end_block(h);
    h->next_kind = kind;
    h->depth = depth > 6 ? 6 : depth;
}

static int li_prefix_pending;   /* set per block; see emit_char (single parser at a time) */
static char li_prefix[12];

/* One visible or whitespace character of page text. */
static void emit_char(br_html_t *h, char c)
{
    if (h->full) return;
    if (!h->pre && !h->plain) {
        if (is_space(c)) {
            if (h->block_open && h->block_has_text) h->pending_space = 1;
            return;
        }
    } else if (c == '\r') {
        return;
    } else if (c == '\n' && !h->block_has_text) {
        return;                                 /* no leading blank line in <pre> */
    }
    if (!ensure_span(h)) return;
    if (li_prefix_pending) {
        const char *p = li_prefix;
        li_prefix_pending = 0;
        while (*p) put_byte(h, *p++);
        h->block_has_text = 1;
        h->pending_space = 0;
    }
    if (h->pending_space && h->block_has_text && h->newlines == 0) put_byte(h, ' ');
    h->pending_space = 0;
    put_byte(h, c);
    h->block_has_text = 1;
    h->newlines = (c == '\n') ? h->newlines + 1 : 0;
}

static void line_break(br_html_t *h)
{
    if (!h->block_open || !h->block_has_text || h->newlines >= 2) return;
    if (!ensure_span(h)) return;
    put_byte(h, '\n');
    h->newlines++;
    h->pending_space = 0;
}

static void title_char(br_html_t *h, char c)
{
    char *t = h->pg->title;
    int n = br_strlen(t);
    if (is_space(c)) { if (n && t[n - 1] != ' ') c = ' '; else return; }
    if (n < BR_TITLE_MAX - 1) { t[n] = c; t[n + 1] = 0; }
}

static void emit_cp(br_html_t *h, uint32_t cp)
{
    char out[8];
    int known = translit(cp, out);
    if (h->in_title) {
        for (const char *p = known ? out : "?"; *p; p++)
            if ((unsigned char)*p < 0x80) title_char(h, *p);
        return;
    }
    if (h->skip_depth > 0 || h->in_head) return;
    if (!known) {
        if (h->last_unknown) return;
        h->last_unknown = 1;
        emit_char(h, '?');
        return;
    }
    if (out[0] && !is_space(out[0])) h->last_unknown = 0;
    for (const char *p = out; *p; p++) emit_char(h, *p);
}

static void text_byte(br_html_t *h, uint8_t b)
{
    if (h->latin1) { emit_cp(h, win1252(b)); return; }
    if (h->cp_need) {
        if ((b & 0xc0) == 0x80) {
            h->cp = (h->cp << 6) | (b & 0x3f);
            if (--h->cp_need == 0) emit_cp(h, h->cp);
            return;
        }
        h->cp_need = 0;
        emit_cp(h, '?');
    }
    if (b < 0x80) emit_cp(h, b);
    else if ((b & 0xe0) == 0xc0) { h->cp = b & 0x1f; h->cp_need = 1; }
    else if ((b & 0xf0) == 0xe0) { h->cp = b & 0x0f; h->cp_need = 2; }
    else if ((b & 0xf8) == 0xf0) { h->cp = b & 0x07; h->cp_need = 3; }
    else emit_cp(h, win1252(b));
}

/* Find attribute `want` in the tag text after the name. Writes its value (entities
 * decoded) to out; returns 1 if the attribute is present. */
static int get_attr(const char *p, const char *want, char *out, int cap)
{
    while (*p) {
        char name[24];
        int n = 0, match;
        while (*p && (is_space(*p) || *p == '/')) p++;
        if (!*p) break;
        while (*p && !is_space(*p) && *p != '=' && *p != '/') {
            if (n < (int)sizeof name - 1) name[n++] = (char)lc(*p);
            p++;
        }
        name[n] = 0;
        while (is_space(*p)) p++;
        match = ieq(name, want);
        if (*p != '=') {
            if (match) { out[0] = 0; return 1; }
            continue;
        }
        p++;
        while (is_space(*p)) p++;
        {
            char q = 0;
            int o = 0;
            if (*p == '"' || *p == '\'') q = *p++;
            while (*p && (q ? *p != q : !is_space(*p))) {
                if (match && o < cap - 1) {
                    if (*p == '&') {      /* decode an entity in the value */
                        char ent[12];
                        int e = 0;
                        const char *s = p + 1;
                        while (e < 10 && (is_alnum(*s) || *s == '#')) ent[e++] = *s++;
                        ent[e] = 0;
                        if (*s == ';' && e) {
                            uint32_t cp = entity_cp(ent);
                            if (cp != 0xffffffffu && cp < 0x80) {
                                if (cp) out[o++] = (char)cp;
                                p = s + 1;
                                continue;
                            }
                        }
                    }
                    out[o++] = *p;
                }
                p++;
            }
            if (q && *p) p++;
            if (match) { out[o] = 0; return 1; }
        }
    }
    return 0;
}

static void start_raw(br_html_t *h, const char *name)
{
    char *r = h->raw_end;
    *r++ = '<'; *r++ = '/';
    br_strlcpy(r, name, (int)sizeof h->raw_end - 2);
    h->raw_match = 0;
    h->state = S_RAW;
}

static char s_skip_name[16];

static void open_link(br_html_t *h, const char *href)
{
    br_page_t *pg = h->pg;
    static char url[BR_URL_MAX];
    int n;
    if (!br_url_resolve(h->base, href, url, sizeof url)) return;
    n = br_strlen(url);
    if (pg->nlinks >= BR_LINKS_MAX || pg->text_len + (uint32_t)n + 1 >= TEXT_ROOM) return;
    /* Keep a pending space with the text before the link, not inside it. */
    if (h->pending_space && h->block_has_text && h->newlines == 0 && ensure_span(h))
        put_byte(h, ' ');
    h->pending_space = 0;
    end_span(h);
    pg->links[pg->nlinks] = pg->text_len;
    for (int i = 0; i <= n; i++) pg->text[pg->text_len++] = url[i];
    h->cur_link = pg->nlinks++;
}

static void handle_tag(br_html_t *h)
{
    static char val[BR_URL_MAX];
    char name[16];
    const char *t = h->tag, *attrs;
    int closing = 0, self_close, n = 0;

    h->state = S_TEXT;
    if (t[0] == '!' || t[0] == '?') return;
    if (t[0] == '/') { closing = 1; t++; }
    while (*t && (is_alnum(*t) || *t == '-' || *t == ':')) {
        if (n < (int)sizeof name - 1) name[n++] = (char)lc(*t);
        t++;
    }
    name[n] = 0;
    if (!n) return;
    attrs = t;
    self_close = h->taglen > 0 && h->tag[h->taglen - 1] == '/';

    /* Raw text: even inside skipped content, so its '<' can't confuse us. */
    if (!closing && (ieq(name, "script") || ieq(name, "style") || ieq(name, "textarea") ||
                     ieq(name, "xmp"))) {
        if (!self_close) start_raw(h, name);
        return;
    }

    if (h->skip_depth > 0) {
        if (ieq(name, s_skip_name)) {
            if (closing) h->skip_depth--;
            else if (!self_close) h->skip_depth++;
        }
        return;
    }

    if (ieq(name, "title")) { h->in_title = !closing; return; }
    if (ieq(name, "head")) { h->in_head = !closing; return; }
    if (ieq(name, "body")) h->in_head = 0;
    if (ieq(name, "base") && !closing && get_attr(attrs, "href", val, sizeof val)) {
        static char abs[BR_URL_MAX];
        if (br_url_resolve(h->base, val, abs, sizeof abs)) br_strlcpy(h->base, abs, sizeof h->base);
        return;
    }
    if (h->in_head) return;

    /* Start skipping hidden or unshowable content. */
    if (!closing && !self_close && !in_list(name, s_void)) {
        int hide = in_list(name, s_skip) || get_attr(attrs, "hidden", val, sizeof val);
        if (!hide && get_attr(attrs, "aria-hidden", val, sizeof val) && ieq(val, "true")) hide = 1;
        if (!hide && get_attr(attrs, "style", val, sizeof val) &&
            (icontains(val, "display:none") || icontains(val, "display: none")))
            hide = 1;
        if (hide) {
            br_strlcpy(s_skip_name, name, sizeof s_skip_name);
            h->skip_depth = 1;
            return;
        }
    }

    if (ieq(name, "br")) { line_break(h); return; }
    if (ieq(name, "hr")) {
        br_page_t *pg = h->pg;
        end_block(h);
        if (pg->nblocks < BLOCK_ROOM) {
            br_block_t *b = &pg->blocks[pg->nblocks++];
            b->kind = BK_HR; b->depth = 0; b->nspans = 0; b->first_span = (uint16_t)pg->nspans;
        }
        return;
    }
    if (ieq(name, "a")) {
        if (closing) {
            if (h->cur_link >= 0) { end_span(h); h->cur_link = -1; }
        } else {
            if (h->cur_link >= 0) { end_span(h); h->cur_link = -1; }
            if (get_attr(attrs, "href", val, sizeof val)) open_link(h, val);
        }
        return;
    }
    if (ieq(name, "img")) {
        if (!closing && h->cur_link >= 0 && get_attr(attrs, "alt", val, sizeof val) && val[0]) {
            emit_char(h, ' ');
            emit_char(h, '[');
            for (const char *p = val; *p; p++) text_byte(h, (uint8_t)*p);
            emit_char(h, ']');
        }
        return;
    }
    if (ieq(name, "td") || ieq(name, "th")) {
        if (h->block_open && h->block_has_text) h->pending_space = 1;
        return;
    }
    if (ieq(name, "q")) { emit_char(h, '"'); return; }

    if (!in_list(name, s_blocks)) return;           /* inline: b, i, span, em, ... */

    if (ieq(name, "ul") || ieq(name, "ol")) {
        if (closing) { if (h->list_depth > 0) h->list_depth--; }
        else if (h->list_depth < 7) h->list_ord[++h->list_depth] = ieq(name, "ol") ? 1 : 0;
        end_block(h);
        return;
    }
    if (ieq(name, "blockquote")) {
        if (closing) { if (h->quote_depth > 0) h->quote_depth--; }
        else h->quote_depth++;
    }
    if (ieq(name, "pre")) {
        if (closing) { if (h->pre > 0) h->pre--; }
        else h->pre++;
    }
    if (closing) { end_block(h); return; }

    if (ieq(name, "li")) {
        int d = h->list_depth;
        char *p = li_prefix;
        break_block(h, BK_LI, (d > 0 ? d - 1 : 0) + h->quote_depth);
        if (d > 0 && h->list_ord[d] > 0) {
            p = br_utoa(p, (uint32_t)h->list_ord[d]++);
            br_stpcpy(p, ". ");
        } else {
            br_stpcpy(p, BULLET " ");
        }
        li_prefix_pending = 1;
        return;
    }
    li_prefix_pending = 0;
    if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2])
        break_block(h, name[1] == '1' ? BK_H1 : name[1] == '2' ? BK_H2 : BK_H3, h->quote_depth);
    else if (ieq(name, "pre"))
        break_block(h, BK_PRE, h->quote_depth);
    else if (h->quote_depth)
        break_block(h, BK_QUOTE, h->quote_depth);
    else
        break_block(h, BK_P, h->list_depth);
}

void br_html_begin(br_html_t *h, br_page_t *pg, const char *base, int plain, int latin1)
{
    char *z = (char *)h;
    for (unsigned i = 0; i < sizeof *h; i++) z[i] = 0;
    pg->text_len = 0;
    pg->nblocks = pg->nspans = pg->nlinks = 0;
    pg->title[0] = 0;
    pg->truncated = 0;
    h->pg = pg;
    br_strlcpy(h->base, base, sizeof h->base);
    h->plain = plain;
    h->latin1 = latin1;
    h->cur_link = -1;
    h->next_kind = plain ? BK_PRE : BK_P;
    li_prefix_pending = 0;
}

int br_html_feed(br_html_t *h, const char *data, int len)
{
    int i = 0;
    while (i < len) {
        uint8_t b = (uint8_t)data[i];
        if (h->full) return 1;
        switch (h->state) {
        case S_TEXT:
            if (h->plain) text_byte(h, b);
            else if (b == '<') { h->state = S_TAG; h->taglen = 0; h->quote = 0; }
            else if (b == '&') { h->state = S_ENT; h->entlen = 0; }
            else text_byte(h, b);
            i++;
            break;
        case S_ENT:
            if (b == ';' && h->entlen) {
                uint32_t cp;
                h->ent[h->entlen] = 0;
                cp = entity_cp(h->ent);
                h->state = S_TEXT;
                if (cp == 0xffffffffu) {
                    emit_cp(h, '&');
                    for (int k = 0; k < h->entlen; k++) emit_cp(h, (uint8_t)h->ent[k]);
                    emit_cp(h, ';');
                } else if (cp) {
                    emit_cp(h, cp);
                }
                i++;
            } else if ((is_alnum(b) || (b == '#' && !h->entlen)) && h->entlen < 10) {
                h->ent[h->entlen++] = (char)b;
                i++;
            } else {
                /* Not a terminated entity: a few legacy ones work without ';'. */
                uint32_t cp = 0xffffffffu;
                h->ent[h->entlen] = 0;
                if (h->entlen && (ieq(h->ent, "amp") || ieq(h->ent, "lt") || ieq(h->ent, "gt") ||
                                  ieq(h->ent, "nbsp") || ieq(h->ent, "quot") || ieq(h->ent, "copy")))
                    cp = entity_cp(h->ent);
                if (cp == 0xffffffffu) {
                    emit_cp(h, '&');
                    for (int k = 0; k < h->entlen; k++) emit_cp(h, (uint8_t)h->ent[k]);
                } else {
                    emit_cp(h, cp);
                }
                h->state = S_TEXT;          /* reprocess b */
            }
            break;
        case S_TAG:
            if (h->taglen == 0 && !h->quote && !is_alpha(b) && b != '/' && b != '!' && b != '?') {
                emit_cp(h, '<');            /* "a < b": not a tag */
                h->state = S_TEXT;          /* reprocess b */
                break;
            }
            i++;
            if (h->quote) {
                if (b == (uint8_t)h->quote) h->quote = 0;
            } else if (b == '"' || b == '\'') {
                int k = h->taglen - 1;
                while (k >= 0 && is_space(h->tag[k])) k--;
                if (k >= 0 && h->tag[k] == '=') h->quote = (char)b;
            } else if (b == '>') {
                h->tag[h->taglen] = 0;
                handle_tag(h);
                break;
            }
            if (h->taglen < (int)sizeof h->tag - 1) h->tag[h->taglen++] = (char)b;
            if (h->taglen == 3 && h->tag[0] == '!' && h->tag[1] == '-' && h->tag[2] == '-') {
                h->state = S_COMMENT;
                h->entlen = 0;              /* counts '-' */
            }
            break;
        case S_COMMENT:
            if (b == '>' && h->entlen >= 2) h->state = S_TEXT;
            else if (b == '-') h->entlen++;
            else h->entlen = 0;
            i++;
            break;
        case S_RAW:
            if (lc(b) == h->raw_end[h->raw_match]) {
                if (!h->raw_end[++h->raw_match]) { h->state = S_RAWCLOSE; h->raw_match = 0; }
            } else {
                h->raw_match = (lc(b) == '<') ? 1 : 0;
            }
            i++;
            break;
        case S_RAWCLOSE:
            if (b == '>') h->state = S_TEXT;
            i++;
            break;
        }
    }
    return h->full ? 1 : 0;
}

void br_html_end(br_html_t *h)
{
    if (h->state == S_ENT)                  /* input ended inside "&...": flush it */
        br_html_feed(h, " ", 1);
    end_block(h);
}

void br_page_note(br_page_t *pg, const char *text)
{
    int n = br_strlen(text);
    if (pg->nblocks >= BR_BLOCKS_MAX || pg->nspans >= BR_SPANS_MAX ||
        pg->text_len + (uint32_t)n + 1 >= BR_TEXT_MAX)
        return;
    br_block_t *b = &pg->blocks[pg->nblocks++];
    b->kind = BK_NOTE; b->depth = 0; b->nspans = 1; b->first_span = (uint16_t)pg->nspans;
    br_span_t *s = &pg->spans[pg->nspans++];
    s->off = pg->text_len; s->len = (uint16_t)n; s->link = -1;
    for (int i = 0; i <= n; i++) pg->text[pg->text_len++] = text[i];
}
