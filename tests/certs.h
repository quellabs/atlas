#ifndef CERTS_H
#define CERTS_H
#include <stdio.h>
#include <uv.h>

/* Removes folders with certificates that a test made. */
static inline void remove_cert_folders(const char *const *folders, size_t n) {
    static const char *const files[] = { "ca.pem", "ca-key.pem", "cert.pem", "key.pem" };
    for (size_t i = 0; i < n; i++) {
        uv_fs_t req;
        char    path[256];
        for (size_t k = 0; k < sizeof files / sizeof *files; k++) {
            snprintf(path, sizeof path, "%s/%s", folders[i], files[k]);
            remove(path);
        }
        uv_fs_rmdir(NULL, &req, folders[i], NULL);
        uv_fs_req_cleanup(&req);
    }
}
#endif
