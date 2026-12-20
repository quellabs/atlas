#include "net/tls.h"

#include "core/util.h"

#include <mbedtls/oid.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#ifdef _WIN32
#include <windows.h> /* before wincrypt.h */

#include <wincrypt.h>
#endif

#define WARN_DAYS 30 /* before our certificate expires */

struct at_tls {
    mbedtls_x509_crt   ca, cert;
    mbedtls_pk_context key;
    mbedtls_ssl_config client, server;
    int                page;     /* for browsers, which have no certificate */
    int public;                  /* the public CAs, for servers outside the cluster */
    char cluster[AT_ID_MAX + 1]; /* its name, from the CA */
};

struct at_tls_session {
    mbedtls_ssl_context ssl;
    int                 page;
    int public;        /* the other side has no role and ID */
    const uint8_t *in; /* received and not yet read by mbedTLS */
    size_t         in_len;
    uint8_t        record[7];   /* the header and first two bytes of the last record mbedTLS read */
    size_t         record_seen; /* bytes of it, the header included */
    size_t         record_left; /* bytes of it still to come */
    uint8_t       *out;         /* to be sent */
    size_t         out_len, out_cap;
    char           role[AT_TLS_NAME_MAX + 1], id[AT_TLS_NAME_MAX + 1];
    uint64_t       made; /* when the other side's certificate was */
    char           error[256];
};

/* ---- certificates ---- */

/**
 * Copies a part of a certificate's subject, which must occur exactly once.
 * @param cert  the certificate
 * @param oid   which part
 * @param len   length of oid
 * @param out   set to its text
 * @return      nonzero on success
 */
static int subject_part(const mbedtls_x509_crt *cert, const char *oid, size_t len, char out[AT_TLS_NAME_MAX + 1]) {
    int found = 0;
    for (const mbedtls_x509_name *n = &cert->subject; n; n = n->next) {
        if (n->oid.len != len || memcmp(n->oid.p, oid, len) != 0) {
            continue;
        }

        if (found++ || n->val.len > AT_TLS_NAME_MAX || memchr(n->val.p, '\0', n->val.len)) {
            return 0;
        }
        memcpy(out, n->val.p, n->val.len);
        out[n->val.len] = '\0';
    }
    return found && *out;
}

/**
 * Reads the role and ID in a certificate.
 * @param cert  the certificate
 * @param role  set to the role
 * @param id    set to the ID
 * @return      nonzero on success
 */
static int read_names(const mbedtls_x509_crt *cert, char role[AT_TLS_NAME_MAX + 1], char id[AT_TLS_NAME_MAX + 1]) {
    return subject_part(cert, MBEDTLS_OID_AT_ORG_UNIT, MBEDTLS_OID_SIZE(MBEDTLS_OID_AT_ORG_UNIT), role) && subject_part(cert, MBEDTLS_OID_AT_CN, MBEDTLS_OID_SIZE(MBEDTLS_OID_AT_CN), id);
}

/**
 * Converts a time in a certificate.
 * @param t  the time
 * @return   the time, in seconds since 1970
 */
static int64_t seconds_of(const mbedtls_x509_time *t) {
    /* Years that start in March have their leap day at the end. */
    int64_t year  = t->mon > 2 ? t->year : t->year - 1;
    int64_t month = (t->mon + 9) % 12;
    int64_t days  = 365 * year + year / 4 - year / 100 + year / 400 + (153 * month + 2) / 5 + t->day - 1 - 719468;
    return days * 86400 + t->hour * 3600 + t->min * 60 + t->sec;
}

/**
 * Tells when a certificate was made.
 * @param cert  the certificate
 * @return      the time, in seconds since 1970
 */
static uint64_t time_made(const mbedtls_x509_crt *cert) {
    int64_t seconds = seconds_of(&cert->valid_from) + AT_CERT_EARLY;
    return seconds > 0 ? (uint64_t)seconds : 0;
}

/**
 * Reads a certificate, and checks that our CA made it. Dates do not count
 * here: anything else that is wrong does.
 * @param t     our certificates
 * @param der   the certificate
 * @param len   its length
 * @param cert  set to it, to be freed by the caller
 * @param who   set to what it says, its dates included
 * @return      nonzero if it is valid
 */
static int check_cert(at_tls *t, const uint8_t *der, size_t len, mbedtls_x509_crt *cert, at_signer *who) {
    const uint32_t dates = MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE;
    uint32_t       flags = 0;
    if (mbedtls_x509_crt_parse_der(cert, der, len) != 0) {
        return 0;
    }
    mbedtls_x509_crt_verify(cert, &t->ca, NULL, NULL, &flags, NULL, NULL);
    if (flags & ~dates || !read_names(cert, who->role, who->id)) {
        return 0;
    }

    /* Its dates are only told. */
    int64_t expires = seconds_of(&cert->valid_to);
    who->made       = time_made(cert);
    who->expires    = expires > 0 ? (uint64_t)expires : 0;
    return 1;
}

/**
 * Checks a certificate that comes with something that it signed: our CA made
 * it, and its key made the signature. Whether it was valid at the time that
 * matters is for the caller to decide: the dates are only told.
 * @param t          our certificates
 * @param der        the certificate
 * @param len        its length
 * @param hash       what was signed
 * @param signature  the signature
 * @param sig_len    its length
 * @param who        set to what the certificate says
 * @return           nonzero if both are valid
 */
int at_tls_check_signer(at_tls *t, const uint8_t *der, size_t len, const uint8_t hash[32], const uint8_t *signature, size_t sig_len, at_signer *who) {
    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    int ok = check_cert(t, der, len, &cert, who) && mbedtls_pk_verify(&cert.pk, MBEDTLS_MD_SHA256, hash, 32, signature, sig_len) == 0;
    mbedtls_x509_crt_free(&cert);
    return ok;
}

/**
 * Checks a certificate that another master passes on: one that someone used
 * to connect to it (docs/security.md). Whether it is valid now is for the
 * caller to decide: the dates are only told.
 * @param t    our certificates
 * @param der  the certificate
 * @param len  its length
 * @param who  set to what the certificate says
 * @return     nonzero if our CA made it
 */
int at_tls_check_cert(at_tls *t, const uint8_t *der, size_t len, at_signer *who) {
    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    int ok = check_cert(t, der, len, &cert, who);
    mbedtls_x509_crt_free(&cert);
    return ok;
}

/**
 * Checks whether the certificate of someone who signed something is valid at
 * a time: it has started, and has not expired. For what is accepted now, such
 * as a proof or a new block, that time is now: a signature does not show when
 * it was made, so a certificate outside its dates could make one up.
 * @param who  as at_tls_check_signer found it
 * @param now  the time, in seconds since 1970
 * @return     nonzero if it is valid then
 */
int at_tls_signer_valid(const at_signer *who, uint64_t now) {
    /* A certificate is valid from AT_CERT_EARLY before it was made. */
    return now + AT_CERT_EARLY >= who->made && now <= who->expires;
}

/**
 * Explains what is wrong with a certificate.
 * @param out    set to the explanation
 * @param size   room in out
 * @param flags  mbedTLS's findings
 */
static void explain(char *out, size_t size, uint32_t flags) {
    mbedtls_x509_crt_verify_info(out, size, "", flags);
    for (char *p = strchr(out, '\n'); p; p = strchr(p, '\n')) {
        *p = p[1] ? ' ' : '\0';
    }
}

/* ---- loading ---- */

/**
 * Reads one of the files.
 * @param t     where to put it
 * @param dir   the directory
 * @param name  the file's name
 * @return      nonzero on success
 */
static int load_file(at_tls *t, const char *dir, const char *name) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
        return 0;
    }
    if (strcmp(name, "key.pem") == 0) {
        return mbedtls_pk_parse_keyfile(&t->key, path, NULL) == 0;
    }
    return mbedtls_x509_crt_parse_file(strcmp(name, "ca.pem") == 0 ? &t->ca : &t->cert, path) == 0;
}

/**
 * Finds the name of a cluster in the certificate of its CA.
 * @param cert  the certificate
 * @param out   set to the name
 * @param size  room in out
 * @return      nonzero if it has a valid one
 */
int at_tls_cluster_of(const mbedtls_x509_crt *cert, char *out, size_t size) {
    char name[AT_TLS_NAME_MAX + 1];
    if (!subject_part(cert, MBEDTLS_OID_AT_ORGANIZATION, MBEDTLS_OID_SIZE(MBEDTLS_OID_AT_ORGANIZATION), name) || !at_id_valid(name) || strlen(name) >= size) {
        return 0;
    }
    strcpy(out, name);
    return 1;
}

/**
 * Checks our own certificate, so that a mistake shows at once and not when
 * someone refuses us.
 * @param t      what has been loaded
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is right
 */
static int check_own(at_tls *t, char *error, size_t size) {
    uint32_t flags = 0;
    if (mbedtls_x509_crt_verify(&t->cert, &t->ca, NULL, NULL, &flags, NULL, NULL) != 0) {
        char why[256];
        explain(why, sizeof why, flags);
        snprintf(error, size, "cert.pem is not valid: %s", why);
        return 0;
    }

    if (mbedtls_pk_check_pair(&t->cert.pk, &t->key) != 0) {
        snprintf(error, size, "key.pem does not belong to cert.pem");
        return 0;
    }

    if (!at_tls_cluster_of(&t->ca, t->cluster, sizeof t->cluster)) {
        snprintf(error, size, "ca.pem does not name a cluster");
        return 0;
    }

    char role[AT_TLS_NAME_MAX + 1], id[AT_TLS_NAME_MAX + 1];
    if (!read_names(&t->cert, role, id)) {
        snprintf(error, size, "cert.pem has no role and ID");
        return 0;
    }

    mbedtls_x509_time soon;
    if (mbedtls_x509_time_gmtime(time(NULL) + WARN_DAYS * 86400, &soon) == 0 && mbedtls_x509_time_cmp(&t->cert.valid_to, &soon) < 0) {
        const mbedtls_x509_time *end = &t->cert.valid_to;
        at_log("warning: the certificate of %s %s expires on %04d-%02d-%02d", role, id, end->year, end->mon, end->day);
    }
    return 1;
}

/**
 * Prepares one kind of connection.
 * @param t         the certificates
 * @param c         set to the configuration
 * @param endpoint  MBEDTLS_SSL_IS_CLIENT or MBEDTLS_SSL_IS_SERVER
 * @return          nonzero on success
 */
static int configure(at_tls *t, mbedtls_ssl_config *c, int endpoint) {
    if (mbedtls_ssl_config_defaults(c, endpoint, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return 0;
    }
    mbedtls_ssl_conf_min_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_max_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);

    /* Required on both sides: this is what makes it mutual. Not of a browser:
     * the person who uses the web page logs in with a password. */
    if (t->page) {
        mbedtls_ssl_conf_authmode(c, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        mbedtls_ssl_conf_authmode(c, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(c, &t->ca, NULL);
    }
    return mbedtls_ssl_conf_own_cert(c, &t->cert, &t->key) == 0;
}

/**
 * Makes room for certificates.
 * @return  the room
 */
static at_tls *make_tls(void) {
    at_tls *t = at_xcalloc(1, sizeof *t);
    mbedtls_x509_crt_init(&t->ca);
    mbedtls_x509_crt_init(&t->cert);
    mbedtls_pk_init(&t->key);
    mbedtls_ssl_config_init(&t->client);
    mbedtls_ssl_config_init(&t->server);
    return t;
}

/**
 * Reads an IP address.
 * @param name  the text, such as "10.0.0.2" or "::1"
 * @param out   set to its bytes
 * @return      how many: 4 or 16; 0 if it is not an IP address
 */
size_t at_tls_ip_of(const char *name, unsigned char out[16]) {
    if (uv_inet_pton(AF_INET, name, out) == 0) {
        return 4;
    }
    return uv_inet_pton(AF_INET6, name, out) == 0 ? 16 : 0;
}

/**
 * Checks whether a certificate is for an address or name.
 * @param cert  the certificate
 * @param name  the address or name
 * @return      nonzero if it is
 */
static int has_name(const mbedtls_x509_crt *cert, const char *name) {
    unsigned char ip[16];
    size_t        len  = at_tls_ip_of(name, ip);
    int           type = len ? MBEDTLS_X509_SAN_IP_ADDRESS : MBEDTLS_X509_SAN_DNS_NAME;
    const void   *want = len ? (const void *)ip : (const void *)name;
    len                = len ? len : strlen(name);

    for (const mbedtls_x509_sequence *at = &cert->subject_alt_names; at && at->buf.p; at = at->next) {
        mbedtls_x509_subject_alternative_name san;
        if (mbedtls_x509_parse_subject_alt_name(&at->buf, &san) != 0) {
            continue;
        }

        /* An IP address is its bytes, a DNS name its text. */
        int same = san.type == type && san.san.unstructured_name.len == len && memcmp(san.san.unstructured_name.p, want, len) == 0;
        mbedtls_x509_free_subject_alt_name(&san);
        if (same) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks whether a certificate is for all of some addresses and names.
 * @param cert   the certificate
 * @param names  the addresses and names
 * @param n      how many
 * @return       nonzero if it is
 */
static int has_names(const mbedtls_x509_crt *cert, const char *const *names, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!has_name(cert, names[i])) {
            return 0;
        }
    }
    return 1;
}

/**
 * Loads the certificate of a master's web page, as at_cert_make_page has made
 * it.
 * @param dir    the directory it is in
 * @param names  the addresses and names that it must be for
 * @param n      how many
 * @return       the certificate, or NULL if there is none that is for all of
 *               them and good for another month
 */
at_tls *at_tls_load_page(const char *dir, const char *const *names, size_t n) {
    char              cert[1024], key[1024];
    mbedtls_x509_time soon;
    at_tls           *t = make_tls();
    t->page             = 1;
    snprintf(cert, sizeof cert, "%s/" AT_PAGE_CERT, dir);
    snprintf(key, sizeof key, "%s/" AT_PAGE_KEY, dir);

    int ok = psa_crypto_init() == PSA_SUCCESS && mbedtls_x509_crt_parse_file(&t->cert, cert) == 0 && mbedtls_pk_parse_keyfile(&t->key, key, NULL) == 0;
    ok     = ok && mbedtls_pk_check_pair(&t->cert.pk, &t->key) == 0 && has_names(&t->cert, names, n);
    ok     = ok && mbedtls_x509_time_gmtime(time(NULL) + WARN_DAYS * 86400, &soon) == 0 && mbedtls_x509_time_cmp(&t->cert.valid_to, &soon) > 0;
    ok     = ok && configure(t, &t->server, MBEDTLS_SSL_IS_SERVER);
    if (!ok) {
        at_tls_free(t);
        return NULL;
    }
    return t;
}

/**
 * Loads the public CAs that this machine trusts: on Windows its store of
 * roots; elsewhere the file that the system keeps them in, which differs
 * between Linux distributions.
 * @param ca  set to them
 * @return    nonzero if there are any
 */
static int load_roots(mbedtls_x509_crt *ca) {
#ifdef _WIN32
    HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
    for (PCCERT_CONTEXT c = store ? CertEnumCertificatesInStore(store, NULL) : NULL; c; c = CertEnumCertificatesInStore(store, c)) {
        mbedtls_x509_crt_parse_der(ca, c->pbCertEncoded, c->cbCertEncoded); /* one that mbedTLS cannot read is left out */
    }

    if (store) {
        CertCloseStore(store, 0);
    }
#else
    static const char *const files[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem" };
    for (size_t i = 0; i < sizeof files / sizeof *files && !ca->raw.len; i++) {
        mbedtls_x509_crt_parse_file(ca, files[i]); /* positive if some of them could not be read */
    }
#endif
    return ca->raw.len > 0;
}

/**
 * Loads the public CAs, to connect to servers outside the cluster by name,
 * as a browser does. We show no certificate of our own.
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       the certificates, or NULL
 */
at_tls *at_tls_load_public(char *error, size_t size) {
    at_tls *t = make_tls();
    t->public = 1;
    if (psa_crypto_init() != PSA_SUCCESS || !load_roots(&t->ca)) {
        snprintf(error, size, "cannot find the public CAs that this machine trusts");
        at_tls_free(t);
        return NULL;
    }

    mbedtls_ssl_config *c = &t->client;
    if (mbedtls_ssl_config_defaults(c, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        snprintf(error, size, "cannot set up TLS");
        at_tls_free(t);
        return NULL;
    }

    /* As in the cluster: TLS 1.3, and the server's certificate checked. */
    mbedtls_ssl_conf_min_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_max_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_authmode(c, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(c, &t->ca, NULL);
    return t;
}

/**
 * Loads the certificates in a directory.
 * @param dir    the directory
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       the certificates, or NULL
 */
at_tls *at_tls_load(const char *dir, char *error, size_t size) {
    static const char *const files[] = { "ca.pem", "cert.pem", "key.pem" };

    at_tls *t  = make_tls();
    int     ok = psa_crypto_init() == PSA_SUCCESS;
    snprintf(error, size, "cannot initialize cryptography");
    for (size_t i = 0; ok && i < sizeof files / sizeof *files; i++) {
        ok = load_file(t, dir, files[i]);
        snprintf(error, size, "cannot read %s/%s", dir, files[i]);
    }

    ok = ok && check_own(t, error, size);
    if (ok && (!configure(t, &t->client, MBEDTLS_SSL_IS_CLIENT) || !configure(t, &t->server, MBEDTLS_SSL_IS_SERVER))) {
        snprintf(error, size, "cannot set up TLS");
        ok = 0;
    }
    if (!ok) {
        at_tls_free(t);
        return NULL;
    }
    return t;
}

/**
 * Frees certificates. Nothing may be using them.
 * @param t  the certificates, or NULL
 */
void at_tls_free(at_tls *t) {
    if (!t) {
        return;
    }
    mbedtls_ssl_config_free(&t->client);
    mbedtls_ssl_config_free(&t->server);
    mbedtls_x509_crt_free(&t->ca);
    mbedtls_x509_crt_free(&t->cert);
    mbedtls_pk_free(&t->key);
    free(t);
}

/**
 * Tells which cluster the certificates are of.
 * @param t  the certificates
 * @return   the name of the cluster
 */
const char *at_tls_cluster(const at_tls *t) {
    return t->cluster;
}

/**
 * Checks whether our CA has signed something.
 * @param t          the certificates
 * @param hash       the SHA-256 hash of what was signed
 * @param signature  the signature
 * @param len        its length
 * @return           nonzero if it has
 */
int at_tls_signed(at_tls *t, const uint8_t hash[32], const uint8_t *signature, size_t len) {
    return mbedtls_pk_verify(&t->ca.pk, MBEDTLS_MD_SHA256, hash, 32, signature, len) == 0;
}

/* ---- sessions ---- */

/**
 * Takes bytes that mbedTLS wants to send.
 * @param ctx   the session
 * @param data  the bytes
 * @param n     how many
 * @return      how many were taken: all of them
 */
static int on_send(void *ctx, const unsigned char *data, size_t n) {
    at_tls_session *s = ctx;
    if (s->out_len + n > s->out_cap) {
        s->out_cap = (s->out_len + n) * 2;
        s->out     = at_xrealloc(s->out, s->out_cap);
    }
    memcpy(s->out + s->out_len, data, n);
    s->out_len += n;
    return (int)n; /* a record, so 16 KiB or so */
}

/**
 * Keeps the start of the record that mbedTLS is reading, so that a failure can
 * say what the record was. mbedTLS reads one record at a time, the header (5
 * bytes, the length in the last two) first.
 * @param s     the session
 * @param data  bytes that mbedTLS reads
 * @param n     how many
 */
static void watch_records(at_tls_session *s, const uint8_t *data, size_t n) {
    while (n > 0) {
        /* A record has ended; the next one begins. */
        if (s->record_seen >= 5 && s->record_left == 0) {
            s->record_seen = 0;
        }
        size_t want = s->record_seen < 5 ? 5 - s->record_seen : s->record_left;
        size_t take = n < want ? n : want;

        /* Only the first bytes are kept, but all are counted. */
        for (size_t i = 0; i < take && s->record_seen + i < sizeof s->record; i++) {
            s->record[s->record_seen + i] = data[i];
        }
        s->record_left = s->record_seen < 5 ? 0 : s->record_left - take;
        s->record_seen += take;
        if (s->record_seen == 5) {
            s->record_left = ((size_t)s->record[3] << 8) | s->record[4];
        }
        data += take;
        n -= take;
    }
}

/**
 * Gives mbedTLS bytes that were received.
 * @param ctx   the session
 * @param buf   where to put them
 * @param size  how many it wants
 * @return      how many there are
 */
static int on_receive(void *ctx, unsigned char *buf, size_t size) {
    at_tls_session *s = ctx;
    size_t          n = s->in_len < size ? s->in_len : size;
    if (n == 0) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }

    watch_records(s, s->in, n);
    memcpy(buf, s->in, n);
    s->in += n;
    s->in_len -= n;
    return (int)n;
}

/**
 * Starts a session.
 * @param t       the certificates, which must outlive it
 * @param server  nonzero for the end that accepted the connection
 * @param name    for a client, the name that the server's certificate must
 *                have; or NULL
 * @return        the session, or NULL
 */
static at_tls_session *open_session(at_tls *t, int server, const char *name) {
    at_tls_session *s = at_xcalloc(1, sizeof *s);
    mbedtls_ssl_init(&s->ssl);
    s->page   = t->page;
    s->public = t->public;

    /* A client that checks no name says so: mbedTLS wants to be told. */
    if (mbedtls_ssl_setup(&s->ssl, server ? &t->server : &t->client) != 0 || (!server && mbedtls_ssl_set_hostname(&s->ssl, name) != 0)) {
        at_tls_close(s);
        return NULL;
    }
    mbedtls_ssl_set_bio(&s->ssl, s, on_send, on_receive, NULL);
    return s;
}

/**
 * Starts a session of the session layer. There is no host name to check: what
 * matters is the role, which the session layer looks at.
 * @param t       the certificates, which must outlive it
 * @param server  nonzero for the end that accepted the connection
 * @return        the session, or NULL
 */
at_tls_session *at_tls_open(at_tls *t, int server) {
    return open_session(t, server, NULL);
}

/**
 * Starts the session of a client that checks the server's certificate by its
 * name, as HTTPS does: a manager that connects to a master's API.
 * @param t     the certificates, which must outlive it
 * @param name  the name, such as AT_MASTER_NAME
 * @return      the session, or NULL
 */
at_tls_session *at_tls_open_to(at_tls *t, const char *name) {
    return open_session(t, 0, name);
}

/**
 * Frees a session.
 * @param s  the session, or NULL
 */
void at_tls_close(at_tls_session *s) {
    if (!s) {
        return;
    }
    mbedtls_ssl_free(&s->ssl);
    free(s->out);
    free(s);
}

/**
 * Gives a session bytes that were received. They must stay where they are
 * until it has read them all.
 * @param s     the session
 * @param data  the bytes
 * @param n     how many
 */
void at_tls_feed(at_tls_session *s, const uint8_t *data, size_t n) {
    s->in     = data;
    s->in_len = n;
}

/**
 * Says in words what an error of mbedTLS means, for those that people meet.
 * @param r  mbedTLS's error
 * @return   the words, or NULL for any other error
 */
static const char *error_words(int r) {
    if (r == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
        return "the other side refused us; perhaps our certificate has expired or is of another cluster";
    }
    if (r == MBEDTLS_ERR_SSL_NO_CLIENT_CERTIFICATE) {
        return "the other side has no certificate";
    }
    if (r == MBEDTLS_ERR_SSL_INVALID_RECORD) {
        return "this is not TLS";
    }
    return NULL;
}

/**
 * Notes why a session failed.
 * @param s  the session
 * @param r  mbedTLS's error
 * @return   AT_TLS_FAIL
 */
static int failed(at_tls_session *s, int r) {
    uint32_t    flags = mbedtls_ssl_get_verify_result(&s->ssl);
    const char *words = error_words(r);
    if (flags != 0 && flags != UINT32_MAX) { /* the maximum: not checked yet */
        explain(s->error, sizeof s->error, flags);
    } else if (words) {
        snprintf(s->error, sizeof s->error, "%s", words);
    } else {
        snprintf(s->error, sizeof s->error, "TLS error -0x%04x", (unsigned)-r);
    }
    return AT_TLS_FAIL;
}

/* The alerts of RFC 8446, 6.2, that refuse a certificate. */
static const struct {
    uint8_t     code;
    const char *words;
} alerts[] = {
    { 42, "bad_certificate: the other side found our certificate corrupt or its signature wrong"   },
    { 44, "certificate_revoked: the other side considers our certificate revoked"                  },
    { 45, "certificate_expired: the other side considers our certificate expired or not yet valid" },
    { 46, "certificate_unknown: the other side could not accept our certificate"                   },
    { 48, "unknown_ca: the other side could not trace our certificate to a CA that it trusts"      },
};

/**
 * Recognises an alert that the other side sent unencrypted during the
 * handshake, which mbedTLS reports as a record whose MAC is wrong: it expects
 * encrypted records by then. A TLS 1.3 client of mbedTLS does that when it
 * refuses our certificate: it encrypts only from its own certificate on
 * (ssl_tls13_client.c, ssl_tls13_write_client_certificate). An encrypted record
 * has type 23 on the outside (RFC 8446, 5.2), so one of type 21 is not.
 * @param s  the session
 * @param r  mbedTLS's error
 * @return   nonzero if that is what happened; the error says which alert
 */
static int plain_alert(at_tls_session *s, int r) {
    if (r != MBEDTLS_ERR_SSL_INVALID_MAC || s->record_seen != 7 || s->record[0] != MBEDTLS_SSL_MSG_ALERT || s->record[3] != 0 || s->record[4] != 2) {
        return 0;
    }

    for (size_t i = 0; i < sizeof alerts / sizeof *alerts; i++) {
        if (alerts[i].code == s->record[6]) {
            snprintf(s->error, sizeof s->error, "the other side refused the handshake with TLS alert %s", alerts[i].words);
            return 1;
        }
    }
    snprintf(s->error, sizeof s->error, "the other side refused the handshake with TLS alert %u", s->record[6]);
    return 1;
}

/**
 * Continues the handshake.
 * @param s  the session
 * @return   1 if it is done, 0 if it needs more bytes, or AT_TLS_FAIL
 */
int at_tls_handshake(at_tls_session *s) {
    int r = mbedtls_ssl_handshake(&s->ssl);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    if (plain_alert(s, r)) {
        return AT_TLS_FAIL;
    }
    if (r != 0) {
        return failed(s, r);
    }

    if (s->page || s->public) {
        return 1;
    }
    const mbedtls_x509_crt *cert = mbedtls_ssl_get_peer_cert(&s->ssl);
    if (!cert || !read_names(cert, s->role, s->id)) {
        snprintf(s->error, sizeof s->error, "the other side's certificate has no role and ID");
        return AT_TLS_FAIL;
    }
    s->made = time_made(cert);
    return 1;
}

/**
 * Reads what the other end wrote.
 * @param s     the session
 * @param buf   where to put it
 * @param size  room in buf
 * @return      how many bytes, 0 if it needs more, AT_TLS_END or AT_TLS_FAIL
 */
int at_tls_read(at_tls_session *s, uint8_t *buf, size_t size) {
    int r = mbedtls_ssl_read(&s->ssl, buf, size);
    if (r > 0) {
        return r;
    }
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    return r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? AT_TLS_END : failed(s, r);
}

/**
 * Writes to the other end.
 * @param s     the session
 * @param data  the bytes
 * @param n     how many
 * @return      0, or AT_TLS_FAIL
 */
int at_tls_write(at_tls_session *s, const uint8_t *data, size_t n) {
    while (n > 0) {
        int r = mbedtls_ssl_write(&s->ssl, data, n);
        if (r <= 0) {
            return failed(s, r);
        }
        data += r;
        n -= (size_t)r;
    }
    return 0;
}

/**
 * Takes the bytes that are to be sent.
 * @param s  the session
 * @param n  set to how many there are
 * @return   the bytes, to be freed, or NULL if there are none
 */
uint8_t *at_tls_take(at_tls_session *s, size_t *n) {
    uint8_t *out = s->out_len ? s->out : NULL;
    *n           = s->out_len;
    if (out) {
        s->out     = NULL;
        s->out_len = s->out_cap = 0;
    }
    return out;
}

/**
 * Tells why a session failed.
 * @param s  the session
 * @return   the reason
 */
const char *at_tls_error(const at_tls_session *s) {
    return s->error;
}

/**
 * Tells the role of the other end, after the handshake.
 * @param s  the session
 * @return   the role
 */
const char *at_tls_peer_role(const at_tls_session *s) {
    return s->role;
}

/**
 * Tells the ID of the other end, after the handshake.
 * @param s  the session
 * @return   the ID
 */
const char *at_tls_peer_id(const at_tls_session *s) {
    return s->id;
}

/**
 * Tells when the certificate of the other end was made, after the handshake.
 * @param s  the session
 * @return   the time, in seconds since 1970
 */
uint64_t at_tls_peer_made(const at_tls_session *s) {
    return s->made;
}
