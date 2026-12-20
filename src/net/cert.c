/* Making certificates. The private keys never leave the directories they are
 * written to. */
#include "atlas/msg.h"
#include "atlas/tls.h"
#include "net/tls.h"

#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define PEM_MAX 8192
#define CA_NAME "O=%s,CN=Atlas CA" /* with the name of the cluster */
#define CA_DAYS 7300
#define DAY     86400

/* Where to report what is wrong. */
typedef struct {
    char  *text;
    size_t size;
} report;

/* A certificate to make. */
typedef struct {
    const char         *subject, *issuer;
    mbedtls_pk_context *key, *issuer_key;
    int                 is_ca, is_server;
    int                 days;
    const char         *dns;    /* a name to add, or NULL */
    const char *const  *names;  /* or these: addresses or names */
    size_t              nnames; /* how many */
} request;

/**
 * Reports what is wrong.
 * @param r     where to
 * @param what  what went wrong
 * @param path  with which file
 * @return      0
 */
static int fail(const report *r, const char *what, const char *path) {
    snprintf(r->text, r->size, "%s %s", what, path);
    return 0;
}

/**
 * Makes a key pair.
 * @param pk  set to the key
 * @return    nonzero on success
 */
static int make_key(mbedtls_pk_context *pk) {
    psa_key_attributes_t a  = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t         id = PSA_KEY_ID_NULL;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    psa_set_key_algorithm(&a, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT | PSA_KEY_USAGE_COPY);

    int ok = psa_generate_key(&a, &id) == PSA_SUCCESS && mbedtls_pk_copy_from_psa(id, pk) == 0;
    psa_destroy_key(id);
    return ok;
}

/**
 * Sets the time between which a certificate is valid. It starts a day early,
 * for the sake of clocks that are behind.
 * @param w     the certificate
 * @param days  for how many days from now
 * @return      nonzero on success
 */
static int set_validity(mbedtls_x509write_cert *w, int days) {
    char             from[16] = "", to[16] = "";
    time_t           now  = time(NULL);
    time_t           end  = now + (time_t)days * DAY;
    const struct tm *when = NULL;

    now -= AT_CERT_EARLY;
    if ((when = gmtime(&now)) != NULL) {
        strftime(from, sizeof from, "%Y%m%d%H%M%S", when);
    }
    if ((when = gmtime(&end)) != NULL) {
        strftime(to, sizeof to, "%Y%m%d%H%M%S", when);
    }
    return mbedtls_x509write_crt_set_validity(w, from, to) == 0;
}

/**
 * Sets what a certificate may be used for. Only masters may be connected to,
 * and they also connect to each other.
 * @param w  the certificate
 * @param q  the request
 * @return   nonzero on success
 */
static int set_usage(mbedtls_x509write_cert *w, const request *q) {
    if (q->is_ca) {
        return mbedtls_x509write_crt_set_key_usage(w, MBEDTLS_X509_KU_KEY_CERT_SIGN | MBEDTLS_X509_KU_CRL_SIGN) == 0;
    }

    mbedtls_asn1_sequence server = {
        { MBEDTLS_ASN1_OID, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH), (unsigned char *)(uintptr_t)MBEDTLS_OID_SERVER_AUTH },
        NULL
    };
    mbedtls_asn1_sequence client = {
        { MBEDTLS_ASN1_OID, MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH), (unsigned char *)(uintptr_t)MBEDTLS_OID_CLIENT_AUTH },
        NULL
    };
    if (q->is_server) {
        client.next = &server;
    }
    return mbedtls_x509write_crt_set_key_usage(w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0 && mbedtls_x509write_crt_set_ext_key_usage(w, &client) == 0;
}

/**
 * Makes an entry of the names that a certificate is checked against: an IP
 * address if it is one, or else a DNS name.
 * @param name  the address or name
 * @param san   set to the entry
 * @param ip    room for the address, which the entry points to
 */
static void make_san(const char *name, mbedtls_x509_san_list *san, unsigned char ip[16]) {
    size_t len = at_tls_ip_of(name, ip);
    memset(san, 0, sizeof *san);
    san->node.type                      = len ? MBEDTLS_X509_SAN_IP_ADDRESS : MBEDTLS_X509_SAN_DNS_NAME;
    san->node.san.unstructured_name.p   = len ? ip : (unsigned char *)(uintptr_t)name;
    san->node.san.unstructured_name.len = len ? len : strlen(name);
}

/**
 * Adds the names that a certificate is checked against, if it has any: that
 * of masters, for clients that check names, as HTTPS ones do; or the
 * addresses of a master's web page.
 * @param w  the certificate
 * @param q  the request
 * @return   nonzero on success
 */
static int set_name(mbedtls_x509write_cert *w, const request *q) {
    mbedtls_x509_san_list san[AT_PAGE_NAMES_MAX];
    unsigned char         ip[AT_PAGE_NAMES_MAX][16];
    size_t                n = q->dns ? 1 : q->nnames;
    if (!n || n > AT_PAGE_NAMES_MAX) {
        return !n;
    }

    /* A list, each entry pointing to the next. */
    for (size_t i = 0; i < n; i++) {
        make_san(q->dns ? q->dns : q->names[i], &san[i], ip[i]);
        san[i].next = i + 1 < n ? &san[i + 1] : NULL;
    }
    return mbedtls_x509write_crt_set_subject_alternative_name(w, san) == 0;
}

/**
 * Makes a certificate.
 * @param q    the request
 * @param pem  set to the certificate
 * @return     nonzero on success
 */
static int make_cert(const request *q, unsigned char pem[PEM_MAX]) {
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, q->key);
    mbedtls_x509write_crt_set_issuer_key(&w, q->issuer_key);

    /* The serial number is a positive number without leading zeros. */
    unsigned char serial[16];
    int           ok = psa_generate_random(serial, sizeof serial) == PSA_SUCCESS;
    serial[0]        = (unsigned char)((serial[0] & 0x7f) | 0x40);
    ok               = ok && mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof serial) == 0;

    ok = ok && mbedtls_x509write_crt_set_subject_name(&w, q->subject) == 0;
    ok = ok && mbedtls_x509write_crt_set_issuer_name(&w, q->issuer) == 0;
    ok = ok && mbedtls_x509write_crt_set_basic_constraints(&w, q->is_ca, q->is_ca ? 0 : -1) == 0;
    ok = ok && mbedtls_x509write_crt_set_subject_key_identifier(&w) == 0;
    ok = ok && mbedtls_x509write_crt_set_authority_key_identifier(&w) == 0;
    ok = ok && set_validity(&w, q->days) && set_usage(&w, q) && set_name(&w, q);

    /* Signs it with the issuer's key. */
    ok = ok && mbedtls_x509write_crt_pem(&w, pem, PEM_MAX) == 0;
    mbedtls_x509write_crt_free(&w);
    return ok;
}

/* ---- files ---- */

/**
 * Makes a directory that only we can use, unless it exists.
 * @param dir  the directory
 * @param r    where to report what is wrong
 * @return     nonzero on success
 */
static int make_dir(const char *dir, const report *r) {
    uv_fs_t req;
    int     result = uv_fs_mkdir(NULL, &req, dir, 0700, NULL);
    uv_fs_req_cleanup(&req);
    return result == 0 || result == UV_EEXIST ? 1 : fail(r, "cannot create", dir);
}

/**
 * Writes a file that only we can read. Never replaces one, which might be a
 * key that cannot be made again.
 * @param dir   the directory
 * @param name  the file's name
 * @param text  its contents
 * @param r     where to report what is wrong
 * @return      nonzero on success
 */
static int write_file(const char *dir, const char *name, const unsigned char *text, const report *r) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
        return fail(r, "the name is too long:", dir);
    }

    uv_fs_t req;
    uv_file file = uv_fs_open(NULL, &req, path, UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_EXCL, 0600, NULL);
    uv_fs_req_cleanup(&req);
    if (file < 0) {
        return fail(r, file == UV_EEXIST ? "will not replace" : "cannot write", path);
    }

    size_t   len = strlen((const char *)text);
    uv_buf_t buf = uv_buf_init((char *)(uintptr_t)text, (unsigned)len);
    int      n   = uv_fs_write(NULL, &req, file, &buf, 1, 0, NULL);
    uv_fs_req_cleanup(&req);
    uv_fs_close(NULL, &req, file, NULL);
    uv_fs_req_cleanup(&req);
    return n == (int)len ? 1 : fail(r, "cannot write", path);
}

/**
 * Makes a key and a certificate for it, and writes both to files.
 * @param q          the request; without the issuer's key, it signs itself
 * @param dir        the directory
 * @param cert_name  the certificate's file name
 * @param key_name   the key's file name
 * @param r          where to report what is wrong
 * @return           nonzero on success
 */
static int make_files(const request *q, const char *dir, const char *cert_name, const char *key_name, const report *r) {
    unsigned char      cert[PEM_MAX], key[PEM_MAX];
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);

    request full = *q;
    full.key     = &pk;
    if (!q->issuer_key) {
        full.issuer_key = &pk;
    }

    int ok = 1;
    if (!make_key(&pk) || !make_cert(&full, cert) || mbedtls_pk_write_key_pem(&pk, key, sizeof key) != 0) {
        ok = fail(r, "cannot make the certificate for", dir);
    }
    ok = ok && make_dir(dir, r) && write_file(dir, key_name, key, r) && write_file(dir, cert_name, cert, r);
    mbedtls_pk_free(&pk);
    return ok;
}

/* ---- the CA ---- */

/**
 * Creates the certificate authority of a cluster, which names it.
 * @param dir      the directory to put it in
 * @param cluster  the name of the cluster
 * @param error    set to what is wrong
 * @param size   room in error
 * @return       nonzero on success
 */
int at_cert_create_ca(const char *dir, const char *cluster, char *error, size_t size) {
    report r = { error, size };
    char   name[128];
    if (!at_id_valid(cluster)) {
        return fail(&r, "this is not a valid name for a cluster:", cluster);
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        return fail(&r, "cannot initialize", "cryptography");
    }

    snprintf(name, sizeof name, CA_NAME, cluster);
    request q = { .subject = name, .issuer = name, .is_ca = 1, .days = CA_DAYS };
    return make_files(&q, dir, "ca.pem", "ca-key.pem", &r);
}

/**
 * Tells which cluster a CA is of.
 * @param dir   the CA's directory
 * @param out   set to the name of the cluster
 * @param size  room in out
 * @return      nonzero on success
 */
int at_cert_ca_cluster(const char *dir, char *out, size_t size) {
    char             path[1024];
    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    snprintf(path, sizeof path, "%s/ca.pem", dir);
    int ok = psa_crypto_init() == PSA_SUCCESS && mbedtls_x509_crt_parse_file(&cert, path) == 0 && at_tls_cluster_of(&cert, out, size);
    mbedtls_x509_crt_free(&cert);
    return ok;
}

/**
 * Makes the certificate of a master's web page, signed by itself, in place of
 * any that is there.
 * @param dir      the directory to put it in
 * @param subject  who it is, such as "CN=Atlas master m1"
 * @param names    the addresses and names that it is for
 * @param n        how many; at most AT_PAGE_NAMES_MAX
 * @param error    set to what is wrong
 * @param size     room in error
 * @return         nonzero on success
 */
int at_cert_make_page(const char *dir, const char *subject, const char *const *names, size_t n, char *error, size_t size) {
    static const char *const files[] = { AT_PAGE_CERT, AT_PAGE_KEY };
    report                   r       = { error, size };
    request                  q       = { .subject = subject, .issuer = subject, .is_server = 1, .days = AT_CERT_DAYS, .names = names, .nnames = n };
    if (psa_crypto_init() != PSA_SUCCESS) {
        return fail(&r, "cannot initialize", "cryptography");
    }

    for (size_t i = 0; i < 2; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        remove(path);
    }
    return make_files(&q, dir, AT_PAGE_CERT, AT_PAGE_KEY, &r);
}

/**
 * Reads a CA's certificate and key.
 * @param dir  its directory
 * @param pem   set to the certificate
 * @param name  set to its name, which certificates that it issues name
 * @param key   set to the key
 * @param r    where to report what is wrong
 * @return     nonzero on success
 */
static int read_ca(const char *dir, unsigned char pem[PEM_MAX], char name[128], mbedtls_pk_context *key, const report *r) {
    char path[1024];
    snprintf(path, sizeof path, "%s/ca-key.pem", dir);
    if (mbedtls_pk_parse_keyfile(key, path, NULL) != 0) {
        return fail(r, "cannot read", path);
    }

    snprintf(path, sizeof path, "%s/ca.pem", dir);
    FILE  *f = fopen(path, "rb");
    size_t n = f ? fread(pem, 1, PEM_MAX - 1, f) : 0;
    pem[n]   = '\0';
    if (f) {
        fclose(f);
    }

    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    char cluster[AT_ID_MAX + 1];
    int  ok = mbedtls_x509_crt_parse(&cert, pem, n + 1) == 0 && mbedtls_pk_check_pair(&cert.pk, key) == 0 && at_tls_cluster_of(&cert, cluster, sizeof cluster);
    snprintf(name, 128, CA_NAME, ok ? cluster : "");
    mbedtls_x509_crt_free(&cert);
    return ok ? 1 : fail(r, "this is not the CA's certificate:", path);
}

/**
 * Checks whether a role is one of those we know.
 * @param role  the role
 * @return      nonzero if it is
 */
static int role_valid(const char *role) {
    static const char *const roles[] = { "master", "worker", "manager", "admin", "lookup" };
    for (size_t i = 0; i < sizeof roles / sizeof *roles; i++) {
        if (strcmp(role, roles[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Issues a certificate.
 * @param ca_dir  the CA's directory
 * @param role    the role it is for
 * @param id      the ID it is for
 * @param dir     the directory to put it in, with its key and the CA's
 *                certificate
 * @param days    for how long it is valid
 * @param error   set to what is wrong
 * @param size    room in error
 * @return        nonzero on success
 */
int at_cert_issue(const char *ca_dir, const char *role, const char *id, const char *dir, int days, char *error, size_t size) {
    report r = { error, size };
    if (psa_crypto_init() != PSA_SUCCESS) {
        return fail(&r, "cannot initialize", "cryptography");
    }
    if (!role_valid(role)) {
        return fail(&r, "the role must be master, worker, manager or admin, not", role);
    }
    if (!at_id_valid(id)) {
        return fail(&r, "this is not a valid ID:", id);
    }

    unsigned char      ca[PEM_MAX];
    char               issuer[128];
    mbedtls_pk_context key;
    char               subject[128];
    int                master = strcmp(role, "master") == 0;
    mbedtls_pk_init(&key);

    /* Signs with the CA's key; the CA's certificate goes into the directory
     * along with the new one. Only masters' certificates have a name. */
    int ok = read_ca(ca_dir, ca, issuer, &key, &r);
    if (ok) {
        request q = { .subject = subject, .issuer = issuer, .issuer_key = &key, .is_server = master, .days = days, .dns = master ? AT_MASTER_NAME : NULL };
        snprintf(subject, sizeof subject, "OU=%s,CN=%s", role, id);
        ok = make_files(&q, dir, "cert.pem", "key.pem", &r) && write_file(dir, "ca.pem", ca, &r);
    }
    mbedtls_pk_free(&key);
    return ok;
}
