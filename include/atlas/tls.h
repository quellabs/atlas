/* Mutual TLS: both ends of a connection prove who they are.
 *
 * A cluster has its own certificate authority (CA). It gives everyone who may
 * connect a certificate, which says what they are (a role: master, worker,
 * manager or admin) and what they are called (an ID). Each of them keeps
 * three files in a directory: ca.pem, cert.pem and key.pem. */
#ifndef ATLAS_TLS_H
#define ATLAS_TLS_H

#include <stddef.h>

#define AT_TLS_NAME_MAX 63
#define AT_CERT_EARLY   86400 /* seconds that they are valid before they are made */
#define AT_CERT_DAYS    1825  /* how long certificates are valid: five years */

/* The name in every master's certificate, in every cluster. A manager that
 * uses the API checks a master's certificate against its cluster's CA and
 * this name, whatever address it connects to (docs/managers.md). */
#define AT_MASTER_NAME "atlas-master"

/* Each master's web page has a certificate that the master has signed itself,
 * for its own addresses: browsers warn about it until it is trusted. */
#define AT_PAGE_CERT      "page-cert.pem"
#define AT_PAGE_KEY       "page-key.pem"
#define AT_PAGE_NAMES_MAX 64 /* addresses and names in it */

typedef struct at_tls at_tls;

at_tls *at_tls_load(const char *dir, char *error, size_t size);
void    at_tls_free(at_tls *t);

const char *at_tls_cluster(const at_tls *t);

int at_cert_create_ca(const char *dir, const char *cluster, char *error, size_t size);
int at_cert_ca_cluster(const char *dir, char *out, size_t size);
int at_cert_issue(const char *ca_dir, const char *role, const char *id, const char *dir, int days, char *error, size_t size);
int at_cert_make_page(const char *dir, const char *subject, const char *const *names, size_t n, char *error, size_t size);

#endif
