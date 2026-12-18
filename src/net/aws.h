/* Amazon's registry (ECR) has no password that lasts: whoever has an access
 * key asks Amazon's API for one, which works for twelve hours. This is what
 * that takes, without the network: the API's address, the request, signed
 * with Signature Version 4, and the password in the answer. See
 * docs/security.md. */
#ifndef ATLAS_AWS_H
#define ATLAS_AWS_H

#include "atlas/msg.h"

#include <stddef.h>
#include <time.h>

#define AT_AWS_TARGET "AmazonEC2ContainerRegistry_V20150921.GetAuthorizationToken"
#define AT_AWS_TYPE   "application/x-amz-json-1.1"

/* A header that is signed: its name in lower case. In the order of their
 * names. */
typedef struct {
    const char *name, *value;
} at_aws_header;

/* What is signed. */
typedef struct {
    const char          *secret;  /* the access key's */
    const char          *when;    /* such as "20150830T123600Z" */
    const char          *region;  /* such as "us-east-1" */
    const char          *service; /* such as "ecr" */
    const char          *method;  /* such as "POST"; the path is "/" */
    const at_aws_header *headers;
    size_t               nheaders;
    const char          *body;
    size_t               len;
} at_aws_request;

int at_aws_api(const char *registry, char region[AT_REGISTRY_MAX + 1], char host[AT_REGISTRY_MAX + 1]);
int at_aws_signature(const at_aws_request *r, char out[65]);
int at_aws_ask(const at_login *key, time_t now, char *headers, size_t size);
int at_aws_answer(const char *json, size_t len, char *username, size_t usize, char *password, size_t psize, char *why, size_t wsize);

#endif
