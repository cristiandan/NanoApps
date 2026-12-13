/*
 * bcore.h — the browser's portable core: URLs, a streaming HTTP/1.1 response
 * parser and a streaming HTML-to-text page builder. Plain C with no SDK or libc
 * calls, so it builds on the iPod and on a desktop (tests/host_test.c).
 *
 * A page is a list of blocks (paragraph, heading, list item, ...); each block is
 * a run of spans, and a span is text that is either plain or one link. Span texts
 * and link URLs live NUL-terminated in the page's text arena, so the UI can hand
 * them to LVGL without copying.
 */
#ifndef BCORE_H
#define BCORE_H

#include <stdint.h>

#define BR_URL_MAX     512
#define BR_HOST_MAX    128
#define BR_TEXT_MAX    (64 * 1024)
#define BR_BLOCKS_MAX  400
#define BR_SPANS_MAX   1600
#define BR_LINKS_MAX   600
#define BR_TITLE_MAX   80

/* ---- URLs ---------------------------------------------------------------- */

typedef struct {
    int      https;
    char     host[BR_HOST_MAX];
    uint16_t port;
    char     path[BR_URL_MAX];      /* path + query, always starts with '/' */
} br_url_t;

/* Split an absolute http(s) URL. Returns 1 on success. */
int br_url_parse(const char *s, br_url_t *u);

/* Resolve `ref` (an href) against the absolute `base`. The fragment is dropped,
 * spaces and non-ASCII bytes are percent-encoded. Returns 1 and writes `out`, or 0
 * when the reference is not something we can follow (mailto:, javascript:, "#x"). */
int br_url_resolve(const char *base, const char *ref, char *out, int cap);

/* What the user typed in the address bar: a URL ("example.com/x" gets https://)
 * or, when it has spaces or no dot, a search. */
void br_url_from_input(const char *in, char *out, int cap);

#define BR_SEARCH_PREFIX "https://lite.duckduckgo.com/lite/?q="

/* ---- Page model ------------------------------------------------------------ */

typedef enum {
    BK_P = 0, BK_H1, BK_H2, BK_H3, BK_LI, BK_PRE, BK_QUOTE, BK_HR, BK_NOTE
} br_block_kind_t;

typedef struct {
    uint8_t  kind;          /* br_block_kind_t */
    uint8_t  depth;         /* list / quote nesting, for indent */
    uint16_t nspans;
    uint16_t first_span;
} br_block_t;

typedef struct {
    uint32_t off;           /* NUL-terminated text in page->text */
    int16_t  link;          /* index into links, or -1 */
    uint16_t len;
} br_span_t;

typedef struct {
    char       text[BR_TEXT_MAX];
    uint32_t   text_len;
    br_block_t blocks[BR_BLOCKS_MAX];
    int        nblocks;
    br_span_t  spans[BR_SPANS_MAX];
    int        nspans;
    uint32_t   links[BR_LINKS_MAX];   /* offsets of NUL-terminated absolute URLs */
    int        nlinks;
    char       title[BR_TITLE_MAX];
    int        truncated;             /* ran out of room: the rest was dropped */
} br_page_t;

static inline const char *br_span_text(const br_page_t *p, const br_span_t *s)
{ return p->text + s->off; }
static inline const char *br_link_url(const br_page_t *p, int i)
{ return p->text + p->links[i]; }

/* ---- HTML -> page ---------------------------------------------------------- */

typedef struct {
    br_page_t *pg;
    char  base[BR_URL_MAX];
    int   plain;          /* text/plain: everything is one preformatted block   */
    int   latin1;         /* bytes are ISO-8859-1 / windows-1252, not UTF-8     */
    int   full;           /* page is out of room; further input is ignored      */

    int   state;
    char  tag[1024];      /* the inside of the tag being read                   */
    int   taglen;
    char  quote;          /* quote char while inside an attribute value         */
    char  ent[12];        /* entity being read after '&'                        */
    int   entlen;
    char  raw_end[12];    /* "</script" etc. while skipping raw text            */
    int   raw_match;

    uint32_t cp;          /* UTF-8 decoder */
    int   cp_need;

    int   in_head, in_title, skip_depth, pre;
    int   cur_link;
    int   block_open, span_open, block_has_text, pending_space, newlines;
    br_block_kind_t next_kind;
    int   depth;
    int   list_ord[8];    /* 0 = bullets, else the next number of an <ol>      */
    int   list_depth;
    int   quote_depth;
    int   last_unknown;   /* collapse runs of unshowable characters into one '?' */
} br_html_t;

/* Start a page; `base` is the page's URL (for resolving links). */
void br_html_begin(br_html_t *h, br_page_t *pg, const char *base, int plain, int latin1);
/* Feed body bytes. Returns 0 to continue, 1 once the page is full. */
int  br_html_feed(br_html_t *h, const char *data, int len);
/* Finish: close what is open, drop empty blocks. */
void br_html_end(br_html_t *h);
/* Add a notice block (errors, "page truncated"). */
void br_page_note(br_page_t *pg, const char *text);

/* ---- HTTP response ----------------------------------------------------------- */

enum { HT_STATUS = 0, HT_HEADERS, HT_BODY, HT_CHUNK_SIZE, HT_CHUNK_DATA,
       HT_CHUNK_END, HT_TRAILERS, HT_DONE, HT_ERROR };

typedef struct {
    int      state;
    char     line[1024];
    int      linelen;
    int      status;
    int      chunked;
    int32_t  content_length;      /* -1 when unknown */
    uint32_t body_seen;
    uint32_t chunk_left;
    char     location[BR_URL_MAX];
    char     content_type[64];
    int      latin1;
} br_http_t;

typedef int (*br_body_sink_t)(void *ctx, const char *data, int len);

void br_http_begin(br_http_t *h);
/* Feed response bytes. Body bytes go to `sink` (de-chunked) once the headers are
 * complete; a sink returning nonzero stops the parse. Returns 0 to continue,
 * 1 when the response is complete (or the sink stopped it), -1 on a bad response. */
int  br_http_feed(br_http_t *h, const char *data, int len, br_body_sink_t sink, void *ctx);
/* The connection closed: returns 1 if that is a normal end of the body. */
int  br_http_eof(br_http_t *h);
static inline int br_http_headers_done(const br_http_t *h) { return h->state >= HT_BODY; }

/* Build the request for `u` into `out`; returns its length. */
int  br_http_request(const br_url_t *u, char *out, int cap);

/* ---- small string helpers shared with the UI ------------------------------- */

int   br_strlen(const char *s);
char *br_stpcpy(char *d, const char *s);              /* returns the end */
void  br_strlcpy(char *d, const char *s, int cap);
char *br_utoa(char *d, uint32_t v);                   /* returns the end */

#endif
