#include "web/web.h"

#include "core/util.h"
#include "net/tls.h"
#include "services/edit.h"
#include "web/files.h"
#include "web/http.h"
#include "web/lock.h"
#include "web/state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>
#include <yyjson.h>

#define ANSWER_MS 10000 /* for the masters, or a worker */
#define LOGS_MAX  16    /* people waiting for the output of a container */
#define LOG_LINES 500
#define RETRY_S   5

static at_web_host host;
static at_http    *server;
static char        ip[64];
static int         port;
static int         secure;
static char        page_tls[1024]; /* where the page's certificate is */

/* The change that is being saved. */
static at_http_request *saving;
static int              save_busy;
static char             save_base[17]; /* what the description will be, see at_web_base */
static uint64_t         save_since;

/* Who waits for the output of a container; the first one has been asked for. */
static struct {
    at_http_request *r; /* NULL if they have gone */
    char             task[AT_ID_MAX + 1];
} logs[LOGS_MAX];

static size_t   nlogs;
static uint64_t logs_since;

/**
 * Returns the time.
 * @return  milliseconds since some moment
 */
static uint64_t now_ms(void) {
    return uv_now(at_net_loop(host.net));
}

/* ---- answering ---- */

/**
 * Answers with JSON, or other text.
 * @param r       the request
 * @param status  the HTTP status
 * @param json    the text
 */
static void answer_json(at_http_request *r, int status, const char *json) {
    at_http_answer(r, status, "application/json", "", json, strlen(json));
}

/**
 * Answers that something is wrong.
 * @param r       the request
 * @param status  the HTTP status
 * @param error   what is wrong, for the person
 */
static void refuse(at_http_request *r, int status, const char *error) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "error", error);

    char *json = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL);
    answer_json(r, status, json ? json : "{}");
    free(json);
    yyjson_mut_doc_free(doc);
}

/* ---- logging in ---- */

/**
 * Finds what shows that someone is logged in, among a browser's cookies. The
 * port is in its name, as cookies do not tell ports apart.
 * @param r      the request
 * @param token  set to it, or to ""
 */
static void find_token(const at_http_request *r, char token[AT_TOKEN_LEN + 1]) {
    char name[32];
    snprintf(name, sizeof name, "atlas_%d=", port);
    const char *at = strstr(r->cookie, name);
    token[0]       = '\0';
    if (!at) {
        return;
    }

    /* The token follows the name, and is exactly AT_TOKEN_LEN hex digits. */
    at += strlen(name);
    size_t n = strspn(at, "0123456789abcdef");
    if (n != AT_TOKEN_LEN) {
        return;
    }
    memcpy(token, at, n);
    token[n] = '\0';
}

/**
 * Answers with a cookie.
 * @param r      the request
 * @param token  what to put in it, or "" to remove it
 */
static void give_token(at_http_request *r, const char *token) {
    char header[256];
    snprintf(header, sizeof header, "Set-Cookie: atlas_%d=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%u%s\r\n", port, token, *token ? AT_LOGIN_LASTS / 1000u : 0u, secure ? "; Secure" : "");
    at_http_answer(r, 200, "application/json", header, "{}", 2);
}

/**
 * Logs someone in.
 * @param r     the request
 * @param body  its JSON
 */
static void log_in(at_http_request *r, yyjson_val *body) {
    const char *typed = yyjson_get_str(yyjson_obj_get(body, "password"));
    char        token[AT_TOKEN_LEN + 1];
    switch (at_lock_open(r->from, typed ? typed : "", now_ms(), token)) {
    case AT_LOCK_OPENED:
        at_log("someone at %s has logged in on the web page", r->from);
        give_token(r, token);
        break;

    case AT_LOCK_WAIT:
        refuse(r, 429, "There were too many wrong passwords. Wait a moment, and try again.");
        break;

    case AT_LOCK_NONE:
        refuse(r, 403, "No password has been set yet.");
        break;

    default:
        at_log("someone at %s gave a wrong password on the web page", r->from);
        refuse(r, 403, "That is not the password.");
        break;
    }
}

/**
 * Answers someone who is not logged in.
 * @param r  the request
 */
static void ask_password(at_http_request *r) {
    char json[AT_ID_MAX + 64];
    snprintf(json, sizeof json, "{\"password\":false,\"id\":\"%s\"}", host.id);
    answer_json(r, 401, at_lock_is_set() ? "{\"password\":true}" : *host.connected ? json
                                                                                   : "{\"connected\":false}");
}

/* ---- changing services ---- */

/**
 * Tells why nothing can be changed now.
 * @return  the reason, or NULL
 */
static const char *why_fixed(void) {
    return host.fixed ? "The services are in a file on the supervisor's server, so they cannot be changed here." : NULL;
}

/**
 * Sends the new description of the services to the masters. The answer follows
 * when it comes back from there.
 * @param r     the request
 * @param text  the description
 * @param len   its length
 */
static void save(at_http_request *r, const char *text, size_t len) {
    at_document m = { host.id, (const uint8_t *)text, (uint32_t)len };
    at_buf      b = { 0 };
    if (at_encode_document(&b, &m) != AT_OK || at_upstream_send(host.upstream, AT_MSG_DOCUMENT_SET, 0, &b) != AT_OK) {
        refuse(r, 503, "The masters cannot be reached.");
    } else {
        /* It is saved once the masters have it, see at_web_saved. */
        saving     = r;
        save_busy  = 1;
        save_since = now_ms();
        at_web_base(text, len, save_base);
    }

    at_buf_free(&b);
}

/**
 * Checks whether a change can be made.
 * @param name  the service
 * @param body  the request's JSON
 * @return      NULL, or why not
 */
static const char *check_change(const char *name, yyjson_val *body) {
    size_t      len    = 0;
    const char *text   = host.description(&len);
    const char *base   = yyjson_get_str(yyjson_obj_get(body, "base"));
    int         is_new = yyjson_is_true(yyjson_obj_get(body, "new"));
    char        current[17];
    at_web_base(text, len, current);

    if (why_fixed()) {
        return why_fixed();
    }
    if (save_busy) {
        return "Another change is being saved. Try again in a moment.";
    }

    /* The change has to be made to the services as they are now. */
    if (!base || strcmp(base, current) != 0) {
        return "Someone else has changed the services in the meantime. Look at them, and try again.";
    }
    if (is_new && at_services_find(host.services, name)) {
        return "There is a service with that name already.";
    }
    return is_new || at_services_find(host.services, name) ? NULL : "There is no such service.";
}

/**
 * Changes, adds or removes a service.
 * @param r     the request
 * @param body  its JSON
 */
static void change_service(at_http_request *r, yyjson_val *body) {
    const char *name  = yyjson_get_str(yyjson_obj_get(body, "name"));
    yyjson_val *value = yyjson_obj_get(body, "service");
    const char *why   = name && value ? check_change(name, body) : "That request is not valid.";
    if (why) {
        refuse(r, 409, why);
        return;
    }

    /* The description, with the change made in it. */
    size_t      len = 0, new_len = 0;
    char        error[512];
    const char *text  = host.description(&len);
    char       *fresh = at_edit_service(text, text ? len : 0, name, yyjson_is_null(value) ? NULL : value, time(NULL), &new_len, error, sizeof error);
    if (!fresh) {
        refuse(r, 400, error);
        return;
    }

    at_log("someone at %s has %s service %s on the web page", r->from, yyjson_is_null(value) ? "removed" : "changed", name);
    save(r, fresh, new_len);
    free(fresh);
}

/**
 * Replaces all copies of a service.
 * @param r     the request
 * @param body  its JSON
 */
static void restart_service(at_http_request *r, yyjson_val *body) {
    const char *name = yyjson_get_str(yyjson_obj_get(body, "name"));
    if (!name || !at_services_find(host.services, name)) {
        refuse(r, 404, "There is no such service.");
        return;
    }
    at_log("someone at %s restarts service %s on the web page", r->from, name);
    host.restart(name);
    answer_json(r, 200, "{}");
}

/**
 * Called when the masters have stored a description of the services. If it is
 * the one that we sent, that has been saved.
 */
void at_web_saved(void) {
    if (!save_busy) {
        return;
    }

    /* Is it the one that we sent? */
    size_t      len = 0;
    char        base[17];
    const char *text = host.description(&len);
    at_web_base(text, len, base);
    if (strcmp(base, save_base) != 0) {
        return;
    }

    save_busy = 0;
    if (!saving) {
        return;
    }
    at_http_request *r = saving;
    saving             = NULL;
    answer_json(r, 200, "{}");
}

/* ---- the output of containers ---- */

/**
 * Asks for the output that the first in line wants.
 */
static void ask_log(void) {
    at_log_request m = {
        { host.id, logs[0].task },
        LOG_LINES
    };
    at_buf b   = { 0 };
    logs_since = now_ms();
    if (nlogs && at_encode_log_request(&b, &m) == AT_OK) {
        at_upstream_send(host.upstream, AT_MSG_LOGS, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Puts someone in line for the output of a container.
 * @param r     the request
 * @param task  the container's task
 */
static void want_log(at_http_request *r, const char *task) {
    if (!*host.connected || nlogs == LOGS_MAX || !at_view_find_task(host.view, host.id, task)) {
        refuse(r, 404, "There is no output to be had of that now.");
        return;
    }
    logs[nlogs].r = r;
    snprintf(logs[nlogs].task, sizeof logs[nlogs].task, "%s", task);
    if (++nlogs == 1) {
        ask_log();
    }
}

/**
 * Takes the first in line out of it, and goes on with the next.
 * @return  the request, or NULL if they have gone
 */
static at_http_request *next_log(void) {
    at_http_request *r = logs[0].r;
    memmove(logs, logs + 1, --nlogs * sizeof *logs);
    if (nlogs) {
        ask_log();
    }
    return r;
}

/**
 * Answers with the output of a container, or why there is none.
 * @param r  the request, or NULL if they have gone
 * @param m  what the master sent
 */
static void answer_log(at_http_request *r, const at_log_lines *m) {
    if (!r) {
        return;
    }
    if (m->ok) {
        at_http_answer(r, 200, "text/plain; charset=utf-8", "", m->data, m->len);
        return;
    }

    /* Otherwise it says why there is no output. */
    char why[256];
    snprintf(why, sizeof why, "%.*s", (int)m->len, (const char *)m->data);
    refuse(r, 404, why);
}

/**
 * Handles the output of a container.
 * @param f  the master's message
 */
void at_web_log(const at_frame *f) {
    at_arena     arena = { 0 };
    at_log_lines m;
    if (nlogs && at_decode_log_lines(&arena, f->data, f->len, &m) == AT_OK) {
        answer_log(next_log(), &m);
    }
    at_arena_free(&arena);
}

/* ---- requests ---- */

/**
 * Answers with all that the page shows.
 * @param r  the request
 */
static void send_state(at_http_request *r) {
    size_t       len = 0;
    at_web_state s   = { host.cluster, host.id, host.view, host.services, NULL, 0, *host.connected, why_fixed() };
    s.text           = host.description(&s.len);
    char *json       = at_web_state_json(&s, &len);
    if (json) {
        at_http_answer(r, 200, "application/json", "", json, len);
    } else {
        refuse(r, 503, "out of memory");
    }
    free(json);
}

/**
 * Answers with the description of the services, as a file to keep.
 * @param r  the request
 */
static void send_description(at_http_request *r) {
    static const char none[] = "{ \"services\": {} }\n";
    size_t            len    = 0;
    const char       *text   = host.description(&len);
    at_http_answer(r, 200, "application/octet-stream", "Content-Disposition: attachment; filename=\"services.json\"\r\n", text ? text : none, text ? len : sizeof none - 1);
}

/**
 * Handles a request to see something, of someone who is logged in.
 * @param r  the request
 */
static void handle_get(at_http_request *r) {
    static const char log[] = "/api/logs?task=";
    if (strcmp(r->url, "/api/state") == 0) {
        send_state(r);
    } else if (strcmp(r->url, "/services.json") == 0) {
        send_description(r);
    } else if (strncmp(r->url, log, sizeof log - 1) == 0) {
        want_log(r, r->url + sizeof log - 1);
    } else {
        refuse(r, 404, "There is nothing here.");
    }
}

/**
 * Checks that a request to do something comes from our own page. A cookie does
 * not show that: browsers send it along with requests of other sites too.
 * @param r  the request
 * @return   nonzero if it does
 */
static int from_our_page(const at_http_request *r) {
    char ours[300];
    snprintf(ours, sizeof ours, "%s://%s", secure ? "https" : "http", r->host);
    return strcmp(r->mark, "1") == 0 && (!r->origin[0] || strcmp(r->origin, ours) == 0);
}

/**
 * Does what a request to do something asks, or answers why not.
 * @param r      the request
 * @param token  what shows that they are logged in, or ""
 * @param body   the request's JSON, or NULL
 */
static void route_post(at_http_request *r, const char *token, yyjson_val *body) {
    if (!from_our_page(r)) {
        refuse(r, 403, "That did not come from this page.");
        return;
    }
    if (strcmp(r->url, "/api/login") == 0) {
        log_in(r, body);
        return;
    }

    /* All else is for those who are logged in. */
    if (!at_lock_check(token, now_ms())) {
        ask_password(r);
        return;
    }
    if (strcmp(r->url, "/api/logout") == 0) {
        at_lock_close(token);
        give_token(r, "");
        return;
    }

    /* What is left needs the masters. */
    if (!*host.connected) {
        refuse(r, 503, "The masters cannot be reached.");
        return;
    }

    if (strcmp(r->url, "/api/service") == 0) {
        change_service(r, body);
        return;
    }
    if (strcmp(r->url, "/api/restart") == 0) {
        restart_service(r, body);
        return;
    }
    refuse(r, 404, "There is nothing here.");
}

/**
 * Handles a request to do something.
 * @param r      the request
 * @param token  what shows that they are logged in, or ""
 */
static void handle_post(at_http_request *r, const char *token) {
    yyjson_doc *doc = r->len ? yyjson_read(r->body, r->len, 0) : NULL;
    route_post(r, token, yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);
}

/**
 * Answers a request when another supervisor does the work, and this one is
 * its spare: sends the browser there.
 * @param r  the request
 */
static void handle_spare(at_http_request *r) {
    static const char text[] = "This supervisor is a spare. Open the page of the one that is working.\n";
    const char       *other  = at_upstream_other(host.upstream);
    if (strncmp(r->url, "/api/", 5) == 0) { /* a page that was opened before */
        refuse(r, 503, "Another supervisor has taken over. Reload this page.");
        return;
    }

    /* Where the other one is may not be known, or be of no use to a browser
     * on another machine. */
    if (!*other || strcmp(other, "someone") == 0 || strncmp(other, "127.", 4) == 0) {
        at_http_answer(r, 503, "text/plain", "", text, sizeof text - 1);
        return;
    }

    /* An IPv6 address goes between brackets (RFC 3986, 3.2.2). */
    char where[128];
    int  v6 = strchr(other, ':') != NULL;
    snprintf(where, sizeof where, "Location: %s://%s%s%s:%d/\r\n", secure ? "https" : "http", v6 ? "[" : "", other, v6 ? "]" : "", port);
    at_http_answer(r, 302, "text/plain", where, text, sizeof text - 1);
}

/**
 * Answers with one of the page's own files, if that is what is asked.
 * @param r  the request
 * @return   nonzero if it is
 */
static int send_file(at_http_request *r) {
    const struct {
        const char          *url, *type;
        const unsigned char *data;
        size_t               len;
    } files[] = {
        { "/",         "text/html; charset=utf-8",       at_web_page_html, at_web_page_html_len },
        { "/page.css", "text/css; charset=utf-8",        at_web_page_css,  at_web_page_css_len  },
        { "/page.js",  "text/javascript; charset=utf-8", at_web_page_js,   at_web_page_js_len   },
    };

    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        if (strcmp(r->url, files[i].url) == 0) {
            at_http_answer(r, 200, files[i].type, "", files[i].data, files[i].len);
            return 1;
        }
    }
    return 0;
}

/**
 * Handles a request.
 * @param r  the request
 */
static void on_request(at_http_request *r) {
    char token[AT_TOKEN_LEN + 1];
    int  get = strcmp(r->method, "GET") == 0;
    find_token(r, token);
    if (at_upstream_waiting(host.upstream)) {
        handle_spare(r);
        return;
    }

    if (!get && strcmp(r->method, "POST") != 0) {
        refuse(r, 404, "There is nothing here.");
        return;
    }
    if (!get) {
        handle_post(r, token);
        return;
    }

    /* The page's own files are for anyone; what it shows is for those who
     * are logged in. */
    if (send_file(r)) {
        return;
    }
    if (!at_lock_check(token, now_ms())) {
        ask_password(r);
        return;
    }
    handle_get(r);
}

/**
 * Called when nobody waits for an answer any more.
 * @param r  the request
 */
static void on_gone(at_http_request *r) {
    if (saving == r) {
        saving = NULL;
    }
    for (size_t i = 0; i < nlogs; i++) {
        if (logs[i].r != r) {
            continue;
        }
        logs[i].r = NULL;
    }
}

/* ---- the server ---- */

/**
 * Loads the certificate of the page, or makes it.
 * @return  the certificate, or NULL
 */
static at_tls *get_certificate(void) {
    char    error[512];
    at_tls *tls = at_tls_load_page(page_tls);
    if (!tls && at_cert_make_page(page_tls, error, sizeof error)) {
        tls = at_tls_load_page(page_tls);
        snprintf(error, sizeof error, "cannot use the one in %.400s", page_tls);
    }
    if (!tls) {
        at_log("warning: there is no web page, for want of a certificate: %s", error);
    }
    return tls;
}

/**
 * Tries to open the page, if it is not open.
 */
static void open_page(void) {
    static const at_http_handlers handlers = { on_request, on_gone, 1 };
    static int                    complained;
    char                          name[UV_MAXHOSTNAMESIZE] = "this-server";
    size_t                        size                     = sizeof name;
    at_tls                       *tls                      = NULL;

    /* With TLS other machines can open it too: it needs a certificate, and is
     * shown with the name of this one. */
    if (secure) {
        tls = get_certificate();
        if (!tls) {
            port = 0;
            return;
        }
        uv_os_gethostname(name, &size);
    }

    char addr[96];
    snprintf(addr, sizeof addr, "%s:%d", ip, port);
    server = at_http_start(at_net_loop(host.net), addr, tls, &handlers);
    if (server) {
        at_log("the web page is at %s://%s:%d", secure ? "https" : "http", strcmp(ip, "0.0.0.0") == 0 ? name : ip, port);
    } else if (!complained) {
        at_log("warning: there is no web page, as something else uses port %d; to use another one: --web ADDRESS:PORT", port);
        complained = 1;
    }
}

/**
 * Starts the page. Without certificates, only this machine can open it.
 * @param h  what this needs from the supervisor, which is copied
 */
void at_web_start(const at_web_host *h) {
    const char *dir = h->tls_dir ? h->tls_dir : getenv("ATLAS_TLS");
    host            = *h;
    secure          = at_net_tls(h->net) != NULL;
    port            = AT_WEB_PORT;
    snprintf(ip, sizeof ip, "%s", secure ? "0.0.0.0" : "127.0.0.1");
    snprintf(page_tls, sizeof page_tls, "%s", dir ? dir : "");

    if (h->addr) {
        const char *colon = strrchr(h->addr, ':');
        if (!colon || (size_t)(colon - h->addr) >= sizeof ip || !at_addr_allowed(h->net, h->addr)) {
            at_die("--web takes an ADDRESS:PORT of this machine; without certificates that is 127.0.0.1:PORT");
        }
        snprintf(ip, sizeof ip, "%.*s", (int)(colon - h->addr), h->addr);
        port = atoi(colon + 1);
    }
    open_page();
}

/**
 * Stops the page.
 */
void at_web_stop(void) {
    at_http_stop(server);
    server = NULL;
    port   = 0;
}

/**
 * Handles the password.
 * @param m  the document with it
 */
void at_web_password(const at_document *m) {
    at_lock_set((const char *)m->data, m->len);
}

/**
 * Lets everyone know that the masters cannot be reached.
 */
void at_web_disconnected(void) {
    static const char why[] = "The connection to the masters was lost, so it is not certain that it was saved.";
    if (saving) {
        at_http_request *r = saving;
        saving             = NULL;
        refuse(r, 503, why);
    }
    save_busy = 0;

    /* Nor does anyone get the output of a container. */
    while (nlogs) {
        at_http_request *r = logs[--nlogs].r;
        if (r) {
            refuse(r, 503, "The connection to the masters was lost.");
        }
    }
}

/**
 * Gives up on what takes too long, and on a port that was in use tries again.
 */
void at_web_tick(void) {
    static unsigned ticks;
    if (port && !server && ++ticks % RETRY_S == 0) {
        open_page();
    }

    if (save_busy && now_ms() - save_since > ANSWER_MS) {
        at_http_request *r = saving;
        saving             = NULL;
        save_busy          = 0;
        if (r) {
            refuse(r, 503, "The masters do not answer, so it is not certain that it was saved.");
        }
    }

    if (nlogs && now_ms() - logs_since > ANSWER_MS) {
        at_http_request *r = next_log();
        if (r) {
            refuse(r, 503, "Its machine does not answer.");
        }
    }
}
