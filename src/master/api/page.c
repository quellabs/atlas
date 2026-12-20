#include "master/api/page.h"

#include "atlas/tls.h"
#include "cli/files.h"
#include "core/util.h"
#include "master/api/admin.h"
#include "master/api/documents.h"
#include "master/api/forward.h"
#include "master/api/output.h"
#include "master/api/sessions.h"
#include "master/master.h"
#include "net/tls.h"
#include "web/http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define NAME_MAX 256 /* of a host */

/* The addresses and names that the page's certificate is for. */
typedef struct {
    char   names[AT_PAGE_NAMES_MAX][NAME_MAX];
    size_t n;
} names;

static at_http *server;

/* ---- the certificate ---- */

/**
 * Adds an address or name, unless it is there already or there is no room.
 * @param all   the list
 * @param name  the address or name
 */
static void add_name(names *all, const char *name) {
    if (!*name || all->n == AT_PAGE_NAMES_MAX || strlen(name) >= NAME_MAX) {
        return;
    }
    for (size_t i = 0; i < all->n; i++) {
        if (strcmp(all->names[i], name) == 0) {
            return;
        }
    }
    snprintf(all->names[all->n++], NAME_MAX, "%s", name);
}

/**
 * Adds the addresses of this machine's network interfaces, as a master that
 * listens on every address can be reached at any of them. IPv6 addresses
 * that are only for the link are left out: a browser cannot use them in an
 * address without more.
 * @param all  the list
 */
static void add_interfaces(names *all) {
    uv_interface_address_t *ifs = NULL;
    int                     n   = 0;
    if (uv_interface_addresses(&ifs, &n) != 0) {
        return;
    }

    for (int i = 0; i < n; i++) {
        char ip[64];
        if (ifs[i].address.address4.sin_family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&ifs[i].address.address6.sin6_addr)) {
            continue;
        }
        if (uv_ip_name((const struct sockaddr *)&ifs[i].address, ip, sizeof ip) == 0) {
            add_name(all, ip);
        }
    }
    uv_free_interface_addresses(ifs, n);
}

/**
 * Finds what the page's certificate has to be for: this machine by every
 * name that a browser on it uses, by its host name, and the address where the
 * page listens; or every address of the machine, if it listens on all of
 * them.
 * @param addr  where the page listens, such as "0.0.0.0:7402"
 * @param all   set to the addresses and names
 */
static void find_names(const char *addr, names *all) {
    char host[NAME_MAX];
    add_name(all, "localhost");
    add_name(all, "127.0.0.1");
    add_name(all, "::1");

    /* A host name is checked without regard to case: we write it in small letters. */
    size_t len = sizeof host;
    if (uv_os_gethostname(host, &len) == 0) {
        for (char *c = host; *c; c++) {
            *c = (char)tolower((unsigned char)*c);
        }
        add_name(all, host);
    }

    /* The address without its port, and without brackets around IPv6. */
    if (at_addr_anywhere(addr)) {
        add_interfaces(all);
        return;
    }
    const char *colon = strrchr(addr, ':');
    int         n     = colon ? (int)(colon - addr) : (int)strlen(addr);
    snprintf(host, sizeof host, "%.*s", addr[0] == '[' ? n - 2 : n, addr[0] == '[' ? addr + 1 : addr);
    add_name(all, host);
}

/**
 * Loads the page's certificate, or makes a new one if there is none that is
 * for every address and name.
 * @param dir   the master's folder of certificates
 * @param addr  where the page listens
 * @return      the certificate, or NULL
 */
static at_tls *load_certificate(const char *dir, const char *addr) {
    names       all                     = { 0 };
    const char *list[AT_PAGE_NAMES_MAX] = { 0 };
    char        subject[160], error[512];
    find_names(addr, &all);
    for (size_t i = 0; i < all.n; i++) {
        list[i] = all.names[i];
    }

    at_tls *tls = at_tls_load_page(dir, list, all.n);
    if (tls) {
        return tls;
    }

    /* A new one, which says whose it is: browsers show that. */
    char path[1024];
    snprintf(path, sizeof path, "%s/" AT_PAGE_CERT, dir);
    int had = at_path_exists(path);
    snprintf(subject, sizeof subject, "O=%s,CN=Atlas master %s", at_net_cluster(at_master_net()), at_master_options()->id);
    if (!at_cert_make_page(dir, subject, list, all.n, error, sizeof error)) {
        at_log("cannot make a certificate for the web page: %s", error);
        return NULL;
    }

    at_log("made a certificate for the web page, %s%s", path, had ? ", in place of one that is not for all of this master's addresses: browsers that trusted that one have to trust this one" : "");
    return at_tls_load_page(dir, list, all.n);
}

/* ---- the server ---- */

/**
 * Called when the browser of a request has gone: nobody waits for its answer.
 * @param r  the request
 */
static void on_gone(at_http_request *r) {
    at_forward_gone(r);
    at_output_gone(r);
    at_documents_gone(r);
    at_sessions_gone(r);
}

/**
 * Starts serving the web page. With TLS, it has a certificate of its own.
 * @param addr  where to listen
 * @return      0 if that cannot be done
 */
int at_page_start(const char *addr) {
    static const at_http_handlers handlers = { at_admin_page, on_gone, 1 };
    const char                   *dir      = at_master_tls_dir();
    at_tls                       *tls      = dir ? load_certificate(dir, addr) : NULL;
    if (dir && !tls) {
        return 0;
    }
    server = at_http_start(at_net_loop(at_master_net()), addr, tls, &handlers);
    return server != NULL;
}

/**
 * Stops serving the web page, and ends every session.
 */
void at_page_stop(void) {
    at_http_stop(server);
    server = NULL;
    at_sessions_stop();
}
