#include "master/api/lookup.h"

#include "core/lookup.h"
#include "master/api/api.h"
#include "master/master.h"
#include "master/state/replica.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define JSON "application/json"

/**
 * Answers with a JSON document, and frees it.
 * @param r    the request
 * @param doc  the document
 */
static void answer(at_http_request *r, yyjson_mut_doc *doc) {
    size_t len  = 0;
    char  *json = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    at_http_answer(r, 200, JSON, "", json ? json : "{}", json ? len : 2);
    free(json);
}

/**
 * Checks who may look things up. With TLS that is the certificate of the
 * role lookup, or of a manager, which sees all of it on its stream anyway; if
 * it has not been blocked. Without TLS, only this machine.
 * @param r       the request
 * @param secure  whether there is TLS
 * @return        NULL, or why not
 */
static const char *who_may_not(const at_http_request *r, int secure) {
    if (!secure) {
        return r->loopback ? NULL : "without TLS, only this machine may connect";
    }
    if (strcmp(r->role, "lookup") != 0 && strcmp(r->role, "manager") != 0) {
        return "this takes the certificate of the role lookup, or of a manager";
    }
    return at_cluster_is_blocked(at_master_cluster(), r->id, r->made) ? "this certificate has been blocked" : NULL;
}

/**
 * Answers with the API addresses of all masters: where a program asks when
 * the one that it knows does not answer.
 * @param r  the request
 */
static void list_masters(at_http_request *r) {
    /* Until it has been taken in, it knows no masters, nor which one leads:
     * the replica stops asking to join once it knows them. */
    const at_raft_members *list = at_replica_members(at_master_replica());
    if (!list || !list->n) {
        at_api_error(r, 503, "joining", "this master has not joined the cluster yet: ask another one", NULL);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o   = yyjson_mut_obj(doc);
    yyjson_mut_val *all = yyjson_mut_obj_add_arr(doc, o, "masters");
    yyjson_mut_doc_set_root(doc, o);

    for (size_t i = 0; i < list->n; i++) {
        if (!*list->members[i].api) {
            continue;
        }
        yyjson_mut_arr_add_strcpy(doc, all, list->members[i].api);
    }
    answer(r, doc);
}

/**
 * Adds a copy to the answer: its node's address, and the ports that others
 * can reach, as HOST:CONTAINER, with /udp for UDP.
 * @param doc     the answer
 * @param copies  the list of copies
 * @param t       the copy
 */
static void add_copy(yyjson_mut_doc *doc, yyjson_mut_val *copies, const at_cluster_task *t) {
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, copies);
    yyjson_mut_obj_add_strcpy(doc, o, "address", t->node->address);
    yyjson_mut_val *ports = yyjson_mut_obj_add_arr(doc, o, "ports");

    for (uint32_t i = 0; i < t->spec.task.nports; i++) {
        const at_port *p = &t->spec.task.ports[i];
        char           text[32];
        if (!at_lookup_port_public(p)) {
            continue;
        }
        snprintf(text, sizeof text, "%u:%u%s", (unsigned)p->host, (unsigned)p->container, p->protocol == AT_UDP ? "/udp" : "");
        yyjson_mut_arr_add_strcpy(doc, ports, text);
    }
}

/**
 * Answers that a name is of more than one manager, and names them.
 * @param r  the request
 * @param l  what the lookup found
 */
static void ambiguous(at_http_request *r, const at_lookup *l) {
    char message[512];
    int  n = snprintf(message, sizeof message, "more than one manager has this name: add ?manager= with one of");
    for (size_t i = 0; i < l->nowners && i < AT_LOOKUP_OWNERS && n > 0 && (size_t)n < sizeof message; i++) {
        n += snprintf(message + n, sizeof message - (size_t)n, "%s %s", i ? "," : "", l->owners[i]);
    }
    at_api_error(r, 409, "ambiguous", message, NULL);
}

/**
 * Answers with the copies that a lookup found.
 * @param r  the request
 * @param l  what it found
 */
static void list_copies(at_http_request *r, const at_lookup *l) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o   = yyjson_mut_obj(doc);
    yyjson_mut_val *all = yyjson_mut_obj_add_arr(doc, o, "copies");
    yyjson_mut_doc_set_root(doc, o);

    for (size_t i = 0; i < l->ncopies; i++) {
        add_copy(doc, all, l->copies[i]);
    }
    answer(r, doc);
}

/**
 * Answers a lookup, from this master's own copy of the state.
 * @param r  the request
 */
static void look_up(at_http_request *r) {
    char      name[AT_ID_MAX + 1], manager[AT_ID_MAX + 1];
    at_lookup l;
    if (!at_lookup_parse(r->url, name, manager)) {
        at_api_error(r, 400, "invalid", "a lookup is " AT_LOOKUP_PATH "NAME, or with ?manager=ID", NULL);
        return;
    }

    at_lookup_find(at_master_cluster(), name, manager, &l);
    if (l.result == AT_LOOKUP_UNKNOWN) {
        at_api_error(r, 404, "not_found", "no manager runs anything of that name", NULL);
    } else if (l.result == AT_LOOKUP_AMBIGUOUS) {
        ambiguous(r, &l);
    } else {
        list_copies(r, &l);
    }
    at_lookup_free(&l);
}

/**
 * Checks whether a request is for a lookup, or for the masters' addresses.
 * @param r  the request
 * @return   nonzero if it is one
 */
static int is_lookup(const at_http_request *r) {
    if (strncmp(r->url, AT_LOOKUP_PATH, strlen(AT_LOOKUP_PATH)) == 0) {
        return 1;
    }
    return strcmp(r->url, AT_MASTERS_PATH) == 0;
}

/**
 * Handles a request, if it is for a lookup or for the masters. Any master
 * answers; only one that knows no leader refuses a lookup, as it may not have
 * seen what changed. The list of masters it still gives, as that is how a
 * program finds another one.
 * @param r       the request
 * @param secure  whether there is TLS
 * @return        nonzero if it was one, and has been answered
 */
int at_lookup_request(at_http_request *r, int secure) {
    if (!is_lookup(r)) {
        return 0;
    }

    const char *why = who_may_not(r, secure);
    if (strcmp(r->method, "GET") != 0) {
        at_api_error(r, 405, "invalid", "lookups are GET requests", NULL);
        return 1;
    }
    if (why) {
        at_api_error(r, 403, "denied", why, NULL);
        return 1;
    }

    /* A master that was removed, or is stopping, does not answer at all. */
    if (at_replica_removed(at_master_replica())) {
        at_api_error(r, 410, "removed", "this master was removed from the cluster: ask another one", NULL);
        return 1;
    }
    if (at_master_stopping()) {
        at_api_error(r, 503, "stopping", "this master is stopping: ask another one", NULL);
        return 1;
    }

    if (strcmp(r->url, AT_MASTERS_PATH) == 0) {
        list_masters(r);
    } else if (!at_replica_has_leader(at_master_replica())) {
        at_api_error(r, 503, "no_leader", "this master is cut off from the others: ask another one", NULL);
    } else {
        look_up(r);
    }
    return 1;
}
