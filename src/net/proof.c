#include "net/proof.h"

#include "core/util.h"
#include "net/program.h"

#include <stdio.h>
#include <string.h>

/* So that nothing else a master's key signs can pass for a task. */
#define PURPOSE "atlas task 1\n"

/**
 * Leaves out of a task what may be secret, as a container's label has it:
 * the arguments, the environment and the health check.
 * @param start  the task
 */
void at_task_strip(at_task_start *start) {
    at_task *t = &start->task;
    t->args = t->env = t->check = NULL;
    t->nargs = t->nenv = t->ncheck = 0;
    t->check_ms = t->grace_ms = 0;
}

/**
 * Computes what a master signs of a task: the cluster, the node, and the
 * proof without its signature, of the task as a label has it.
 * @param cluster  the cluster's name
 * @param node     the node that it is for
 * @param p        the proof
 * @param hash     set to the hash
 * @return         nonzero on success
 */
static int proof_hash(const char *cluster, const char *node, const at_task_proof *p, uint8_t hash[AT_HASH]) {
    at_task_proof plain = *p;
    at_buf        e = { 0 }, all = { 0 };
    at_task_strip(&plain.start);
    plain.signature     = NULL;
    plain.signature_len = 0;

    /* Both names end in a zero byte, so that they cannot run into each other. */
    at_buf_add(&all, cluster, strlen(cluster) + 1);
    at_buf_add(&all, node, strlen(node) + 1);
    int ok = at_encode_task_proof(&e, &plain) == AT_OK;
    at_buf_add(&all, e.data, e.len);
    ok = ok && at_ca_hash(PURPOSE, &all, hash);
    at_buf_free(&e);
    at_buf_free(&all);
    return ok;
}

/**
 * Signs a task with our own key, as the master whose certificate it is.
 * @param p          the proof, with the task and the instance; its master and signature are set
 * @param cluster    the cluster's name
 * @param node       the node that the task is for
 * @param cert       our certificate
 * @param dir        the directory with our key, key.pem
 * @param signature  room for the signature, which must stay
 * @return           nonzero on success
 */
int at_proof_sign(at_task_proof *p, const char *cluster, const char *node, const at_cert *cert, const char *dir, uint8_t signature[AT_MAX_SIGNATURE]) {
    char    path[1024];
    uint8_t hash[AT_HASH];
    size_t  len = 0;
    snprintf(path, sizeof path, "%s/key.pem", dir);
    p->master = *cert;

    int ok           = proof_hash(cluster, node, p, hash) && at_key_sign(path, hash, signature, &len);
    p->signature     = signature;
    p->signature_len = ok ? (uint32_t)len : 0;
    if (!ok) {
        p->master = (at_cert){ NULL, 0 };
    }
    return ok;
}

/**
 * Checks who signed a task: a master whose certificate our CA made, and whose
 * key made the signature, for this cluster and node. Whether that master may
 * still be trusted is for the caller to decide.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param node     the node that has the task
 * @param p        the proof
 * @param who      set to what the certificate says
 * @return         nonzero if it is valid
 */
int at_proof_check(at_tls *tls, const char *cluster, const char *node, const at_task_proof *p, at_signer *who) {
    uint8_t hash[AT_HASH];
    if (!tls || !p->master.len || !proof_hash(cluster, node, p, hash)) {
        return 0;
    }
    return at_tls_check_signer(tls, p->master.data, p->master.len, hash, p->signature, p->signature_len, who) && strcmp(who->role, "master") == 0;
}

/**
 * Checks whether the certificate of a master that signed a proof is valid
 * now: a signature does not show when it was made, so a certificate that has
 * expired, or is not valid yet, could make up proofs (docs/recovery.md).
 * @param who  the master, as at_proof_check found it
 * @param now  the time now, in seconds since 1970
 * @return     nonzero if it is valid now
 */
int at_proof_in_time(const at_signer *who, uint64_t now) {
    /* A certificate is valid from AT_CERT_EARLY before it was made. */
    return now + AT_CERT_EARLY >= who->made && now <= who->expires;
}
