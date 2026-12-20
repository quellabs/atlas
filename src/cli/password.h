/* Asks for the password of an account of the web page, and scrambles it on
 * this computer: the masters never see it. */
#ifndef ATLAS_CLI_PASSWORD_H
#define ATLAS_CLI_PASSWORD_H

#include "net/password.h"

void at_ask_password(const char *account, char out[AT_PASSWORD_HASH]);

#endif
