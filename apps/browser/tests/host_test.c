/*
 * host_test.c — run the browser core on a desktop.
 *
 *   cc -I.. -o host_test host_test.c ../bcore.c
 *   ./host_test unit                      URL / HTTP / HTML unit checks
 *   ./host_test page RAW URL              parse a raw HTTP response (curl --raw -i)
 *                                          fed in random-sized pieces; print the page
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bcore.h"

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                              printf(__VA_ARGS__); printf("\n"); } } while (0)

static void resolve_case(const char *base, const char *ref, const char *want)
{
    char out[BR_URL_MAX];
    int ok = br_url_resolve(base, ref, out, sizeof out);
    if (!want) CHECK(!ok, "resolve(%s, %s) should fail, got %s", base, ref, out);
    else CHECK(ok && !strcmp(out, want), "resolve(%s, %s) = %s, want %s", base, ref, ok ? out : "(fail)", want);
}

static void input_case(const char *in, const char *want)
{
    char out[BR_URL_MAX];
    br_url_from_input(in, out, sizeof out);
    CHECK(!strcmp(out, want), "input(%s) = %s, want %s", in, out, want);
}

static br_page_t s_page;
static br_html_t s_html;

static int sink(void *ctx, const char *d, int n) { (void)ctx; return br_html_feed(&s_html, d, n); }

static void print_page(const br_page_t *pg, int max_blocks)
{
    static const char *kinds[] = { "P", "H1", "H2", "H3", "LI", "PRE", "QUOTE", "HR", "NOTE" };
    printf("title: %s\n", pg->title);
    printf("blocks %d  spans %d  links %d  text %u bytes%s\n", pg->nblocks, pg->nspans, pg->nlinks,
           pg->text_len, pg->truncated ? "  (truncated)" : "");
    for (int b = 0; b < pg->nblocks && b < max_blocks; b++) {
        const br_block_t *bk = &pg->blocks[b];
        printf("[%s%d] ", kinds[bk->kind], bk->depth);
        for (int s = 0; s < bk->nspans; s++) {
            const br_span_t *sp = &pg->spans[bk->first_span + s];
            if (sp->link >= 0) printf("{%s}<%s>", br_span_text(pg, sp), br_link_url(pg, sp->link));
            else printf("%s", br_span_text(pg, sp));
        }
        printf("\n");
    }
}

static void html_case(const char *html, const char *want_text)
{
    char got[4096] = "";
    br_html_begin(&s_html, &s_page, "https://ex.com/a/b.html", 0, 0);
    br_html_feed(&s_html, html, (int)strlen(html));
    br_html_end(&s_html);
    for (int b = 0; b < s_page.nblocks; b++) {
        const br_block_t *bk = &s_page.blocks[b];
        if (b) strcat(got, "|");
        for (int s = 0; s < bk->nspans; s++) {
            const br_span_t *sp = &s_page.spans[bk->first_span + s];
            if (sp->link >= 0) {
                strcat(got, "{"); strcat(got, br_span_text(&s_page, sp)); strcat(got, "}");
            } else {
                strcat(got, br_span_text(&s_page, sp));
            }
        }
    }
    CHECK(!strcmp(got, want_text), "html(%s)\n   got  [%s]\n   want [%s]", html, got, want_text);
}

static void unit(void)
{
    br_url_t u;
    CHECK(br_url_parse("https://Example.com:8443/x?y#z", &u) && u.https && u.port == 8443 &&
          !strcmp(u.host, "example.com") && !strcmp(u.path, "/x?y"), "parse 1");
    CHECK(br_url_parse("http://a.b", &u) && !u.https && u.port == 80 && !strcmp(u.path, "/"), "parse 2");
    CHECK(br_url_parse("http://a.b?q=1", &u) && !strcmp(u.path, "/?q=1"), "parse 3");
    CHECK(!br_url_parse("ftp://a.b/", &u), "parse ftp");

    resolve_case("https://ex.com/a/b.html", "c.html", "https://ex.com/a/c.html");
    resolve_case("https://ex.com/a/b.html", "/c", "https://ex.com/c");
    resolve_case("https://ex.com/a/b.html", "//cdn.ex.com/x", "https://cdn.ex.com/x");
    resolve_case("https://ex.com/a/b.html", "../c", "https://ex.com/c");
    resolve_case("https://ex.com/a/b/c", "../../../d", "https://ex.com/d");
    resolve_case("https://ex.com/a/b/c", "./", "https://ex.com/a/b/");
    resolve_case("https://ex.com/a/b/c", "..", "https://ex.com/a/");
    resolve_case("https://ex.com/a/b.html?x=1", "?y=2", "https://ex.com/a/b.html?y=2");
    resolve_case("https://ex.com/a/b.html", "c.html#frag", "https://ex.com/a/c.html");
    resolve_case("https://ex.com/a/", "x y.html", "https://ex.com/a/x%20y.html");
    resolve_case("https://ex.com/a/", "http://other.org", "http://other.org/");
    resolve_case("https://ex.com:8080/a/", "b", "https://ex.com:8080/a/b");
    resolve_case("https://ex.com/a/", "item?id=1&amp;x=2", "https://ex.com/a/item?id=1&amp;x=2");
    resolve_case("https://ex.com/a/", "#top", NULL);
    resolve_case("https://ex.com/a/", "mailto:a@b.c", NULL);
    resolve_case("https://ex.com/a/", "javascript:void(0)", NULL);
    resolve_case("https://ex.com/a/", "  \n /c\t ", "https://ex.com/c");

    input_case("example.com", "https://example.com/");
    input_case("  news.ycombinator.com/news  ", "https://news.ycombinator.com/news");
    input_case("http://68k.news", "http://68k.news/");
    input_case("ipod nano", BR_SEARCH_PREFIX "ipod+nano");
    input_case("weather", BR_SEARCH_PREFIX "weather");
    input_case("c++ & more", BR_SEARCH_PREFIX "c%2B%2B+%26+more");

    html_case("<p>Hello <b>world</b></p><p>Two</p>", "Hello world|Two");
    html_case("<h1>T</h1>text <a href='/x'>link</a> after", "T|text {link} after");
    html_case("a &amp; b &lt;c&gt; &eacute;t&#233; &#x41; &nbsp;x &bogus; AT&T", "a & b <c> ete A x &bogus; AT&T");
    html_case("<ul><li>one<li>two</ul><ol><li>a</li><li>b</li></ol>",
              "\xE2\x80\xA2 one|\xE2\x80\xA2 two|1. a|2. b");
    html_case("<script>if (a<b) document.write('<p>x</p>')</script><p>ok</p>", "ok");
    html_case("<style>p{}</style><!-- <p>no</p> -->yes", "yes");
    html_case("<head><title>The &amp; Title</title><meta x></head><body>b</body>", "b");
    html_case("line1<br>line2<br><br><br>line3", "line1\nline2\n\nline3");
    html_case("<pre>  a\n    b</pre>", "  a\n    b");
    html_case("<div hidden><p>secret</p></div><div style=\"display: none\">x</div>shown", "shown");
    html_case("<svg><text>nope</text><svg></svg></svg>after", "after");
    html_case("x < y and <3", "x < y and <3");
    html_case("caf\xC3\xA9 \xE2\x80\x9Cquoted\xE2\x80\x9D \xC8\x99i \xD0\x9F\xD1\x80\xD0\xB8", "cafe \"quoted\" si ?");
    html_case("<a href=\"/a\"><img alt=\"Logo\"></a>", "{[Logo]}");
    html_case("<table><tr><td>a</td><td>b</td></tr><tr><td>c</td></tr></table>", "a b|c");
    html_case("<p title=\"it's\">x</p>", "x");
    html_case("<a href=\"#\">top</a> <a href=\"mailto:x@y\">mail</a>", "top mail");

    /* HTTP: chunked, fed one byte at a time. */
    {
        static const char resp[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "5\r\n<p>He\r\n7;ext=1\r\nllo</p>\r\n0\r\n\r\n";
        br_http_t h;
        int r = 0;
        br_http_begin(&h);
        br_html_begin(&s_html, &s_page, "https://ex.com/", 0, 0);
        for (int i = 0; resp[i] && r == 0; i++) r = br_http_feed(&h, resp + i, 1, sink, 0);
        br_html_end(&s_html);
        CHECK(r == 1 && h.status == 200 && s_page.nblocks == 1 &&
              !strcmp(br_span_text(&s_page, &s_page.spans[0]), "Hello"), "chunked: r=%d status=%d", r, h.status);
    }
    {
        static const char resp[] = "HTTP/1.1 301 Moved\r\nLocation: /new\r\nContent-Length: 5\r\n\r\nxxxxx";
        br_http_t h;
        br_http_begin(&h);
        int r = br_http_feed(&h, resp, (int)strlen(resp), sink, 0);
        CHECK(r == 1 && h.status == 301 && !strcmp(h.location, "/new"), "redirect");
    }
    {
        static const char resp[] = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello\nworld";
        br_http_t h;
        br_http_begin(&h);
        br_html_begin(&s_html, &s_page, "https://ex.com/", 1, 0);
        int r = br_http_feed(&h, resp, (int)strlen(resp), sink, 0);
        CHECK(r == 0 && br_http_eof(&h), "read-until-close");
        br_html_end(&s_html);
        CHECK(s_page.nblocks == 1 && s_page.blocks[0].kind == BK_PRE &&
              !strcmp(br_span_text(&s_page, &s_page.spans[0]), "hello\nworld"), "plain text");
    }
    {   /* fill the page: must stop cleanly, not overflow */
        br_html_begin(&s_html, &s_page, "https://ex.com/", 0, 0);
        int full = 0;
        for (int i = 0; i < 20000 && !full; i++)
            full = br_html_feed(&s_html, "<p>Some words here <a href=/x>and a link</a></p>", 48);
        br_html_end(&s_html);
        br_page_note(&s_page, "Page truncated");
        CHECK(full && s_page.truncated && s_page.blocks[s_page.nblocks - 1].kind == BK_NOTE, "fill");
    }
    printf(s_fail ? "%d FAILED\n" : "all unit checks passed\n", s_fail);
}

static void page(const char *path, const char *url)
{
    FILE *f = fopen(path, "rb");
    static char buf[4 << 20];
    size_t n;
    br_http_t h;
    int r = 0, plain;
    size_t i = 0;
    if (!f) { perror(path); exit(1); }
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    srand(1234);
    br_http_begin(&h);
    /* Headers first (so we know the content type), then the rest in random pieces. */
    while (i < n && !br_http_headers_done(&h) && r == 0) { r = br_http_feed(&h, buf + i, 1, 0, 0); i++; }
    plain = strstr(h.content_type, "text/plain") != 0;
    br_html_begin(&s_html, &s_page, url, plain, h.latin1);
    printf("status %d  type %s  location %s\n", h.status, h.content_type, h.location);
    while (i < n && r == 0) {
        size_t k = 1 + (size_t)(rand() % 1500);
        if (k > n - i) k = n - i;
        r = br_http_feed(&h, buf + i, (int)k, sink, 0);
        i += k;
    }
    if (r == 0) br_http_eof(&h);
    br_html_end(&s_html);
    printf("http result %d, state %d, body %u bytes\n", r, h.state, h.body_seen);
    print_page(&s_page, 60);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "unit")) { unit(); return s_fail != 0; }
    if (argc >= 4 && !strcmp(argv[1], "page")) { page(argv[2], argv[3]); return 0; }
    fprintf(stderr, "usage: host_test unit | page RAW URL\n");
    return 2;
}
