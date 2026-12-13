/*
 * fetch.h — load one web page over netd without blocking: DNS, TCP, TLS for
 * https, the request, then the response streamed straight into the page builder.
 * Redirects are followed. Errors become a short page explaining what went wrong.
 *
 *     fetch_begin(net, "https://text.npr.org/", &page);
 *     ...every frame: if (fetch_step() != FS_BUSY) show(&page);
 */
#ifndef FETCH_H
#define FETCH_H

#include "bcore.h"
#include "hb_net.h"

enum { FS_IDLE = 0, FS_BUSY, FS_DONE, FS_FAIL };

void        fetch_begin(const hb_net_api_t *net, const char *url, br_page_t *pg);
int         fetch_step(void);
/* Stop now and keep what has arrived (the page notes that it stopped). */
void        fetch_stop(void);
/* Short progress or error text: "Connecting to example.com", "Loading 34 KB". */
const char *fetch_status(void);
/* The page's address after redirects. */
const char *fetch_url(void);

#endif
