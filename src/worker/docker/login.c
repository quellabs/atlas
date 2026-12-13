#include "worker/docker/login.h"

#include "core/util.h"

#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define DOCKER_HUB "https://index.docker.io/v1/" /* what Docker calls it here */

/**
 * Describes a login in JSON.
 * @param l  the login
 * @return   the JSON, to be freed; or NULL if it is not UTF-8
 */
char *at_login_json(const at_login *l) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "username", l->username);
    yyjson_mut_obj_add_str(doc, root, "password", l->password);
    yyjson_mut_obj_add_str(doc, root, "serveraddress", strcmp(l->registry, "docker.io") == 0 ? DOCKER_HUB : l->registry);

    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

/**
 * Describes a login as the value of the header X-Registry-Auth: its JSON in
 * base64url (RFC 4648, section 5), with padding.
 * @param l  the login
 * @return   the value, to be freed; or NULL if it is not UTF-8
 */
char *at_login_header(const at_login *l) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    char             *json     = at_login_json(l);
    if (!json) {
        return NULL;
    }

    /* Every three bytes become four digits of six bits. */
    size_t               len = strlen(json);
    const unsigned char *in  = (const unsigned char *)json;
    char                *out = at_xcalloc(1, (len + 2) / 3 * 4 + 1), *p = out;
    for (size_t i = 0; i < len; i += 3) {
        unsigned second = i + 1 < len ? in[i + 1] : 0, third = i + 2 < len ? in[i + 2] : 0;
        unsigned bits = (unsigned)in[i] << 16 | second << 8 | third;

        /* Where the bytes run out, '=' fills up the four. */
        *p++ = digits[bits >> 18];
        *p++ = digits[bits >> 12 & 63];
        *p++ = i + 1 < len ? digits[bits >> 6 & 63] : '=';
        *p++ = i + 2 < len ? digits[bits & 63] : '=';
    }
    free(json);
    return out;
}
