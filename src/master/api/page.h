/* Where a master serves the web page: its own address, the setting "web",
 * apart from the manager API. With TLS the master signs the page's
 * certificate itself, for its own addresses and names, and makes a new one
 * when one of them is missing from it; browsers need no certificate of their
 * own. See docs/web.md. */
#ifndef ATLAS_MASTER_PAGE_H
#define ATLAS_MASTER_PAGE_H

int  at_page_start(const char *addr);
void at_page_stop(void);

#endif
