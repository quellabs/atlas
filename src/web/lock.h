/* Who may use the web page: whoever knows the password. Times come from the
 * caller, so that it can be tested. */
#ifndef ATLAS_WEB_LOCK_H
#define ATLAS_WEB_LOCK_H

#include <stddef.h>
#include <stdint.h>

#define AT_TOKEN_LEN   64                    /* digits */
#define AT_LOGIN_LASTS (7u * 24u * 3600000u) /* ms, since the page was last used */

enum at_lock_result {
    AT_LOCK_OPENED,
    AT_LOCK_WRONG,
    AT_LOCK_WAIT, /* not yet, after wrong passwords */
    AT_LOCK_NONE  /* no password has been set */
};

void at_lock_set(const char *hash, size_t len);
int  at_lock_is_set(void);

int  at_lock_open(const char *who, const char *typed, uint64_t now, char token[AT_TOKEN_LEN + 1]);
int  at_lock_check(const char *token, uint64_t now);
void at_lock_close(const char *token);

#endif
