#include "check.h"
#include "net/aws.h"

#include <stdlib.h>
#include <string.h>

/* The cases get-vanilla and post-x-www-form-urlencoded of Amazon's test suite
 * of Signature Version 4 (awslabs/aws-c-auth, tests/aws-signing-test-suite/v4). */
static void test_signature(void) {
    char signature[65];

    at_aws_header get[] = {
        { "host",       "example.amazonaws.com" },
        { "x-amz-date", "20150830T123600Z"      }
    };
    at_aws_request r = { "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20150830T123600Z", "us-east-1", "service", "GET", get, 2, "", 0 };
    CHECK(at_aws_signature(&r, signature) && !strcmp(signature, "5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31"));

    at_aws_header post[] = {
        { "content-length",       "13"                                                               },
        { "content-type",         "application/x-www-form-urlencoded"                                },
        { "host",                 "example.amazonaws.com"                                            },
        { "x-amz-content-sha256", "9095672bbd1f56dfc5b65f3e153adc8731a4a654192329106275f4c7b24d0b6e" },
        { "x-amz-date",           "20150830T123600Z"                                                 },
    };
    r = (at_aws_request){ "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20150830T123600Z", "us-east-1", "service", "POST", post, 5, "Param1=value1", 13 };
    CHECK(at_aws_signature(&r, signature) && !strcmp(signature, "d3875051da38690788ef43de4db0d8f280229d82040bfac253562e56c3f20e0b"));
}

static void test_api(void) {
    char region[AT_REGISTRY_MAX + 1], host[AT_REGISTRY_MAX + 1];
    CHECK(at_aws_api("123456789012.dkr.ecr.eu-west-1.amazonaws.com", region, host));
    CHECK(!strcmp(region, "eu-west-1") && !strcmp(host, "ecr.eu-west-1.amazonaws.com"));
    CHECK(at_aws_api("123456789012.dkr.ecr.cn-north-1.amazonaws.com.cn", region, host));
    CHECK(!strcmp(region, "cn-north-1") && !strcmp(host, "ecr.cn-north-1.amazonaws.com.cn"));

    static const char *const not[] = { "ghcr.io", "dkr.ecr.eu-west-1.amazonaws.com", ".dkr.ecr.eu-west-1.amazonaws.com", "1.dkr.ecr..amazonaws.com", "1.dkr.ecr.eu-west-1.example.com", "1.dkr.ecr.eu-west-1.amazonaws.com.evil" };
    for (size_t i = 0; i < sizeof not/ sizeof *not; i++) {
        CHECK(!at_aws_api(not[i], region, host));
    }
}

static void test_ask(void) {
    char     headers[2048];
    at_login key = { "123456789012.dkr.ecr.eu-west-1.amazonaws.com", "AKIDEXAMPLE", "secret", AT_LOGIN_AWS };
    CHECK(at_aws_ask(&key, 1440938160, headers, sizeof headers)); /* 2015-08-30 12:36:00 */
    CHECK(strstr(headers, "X-Amz-Date: 20150830T123600Z\r\n"));
    CHECK(strstr(headers, "X-Amz-Target: " AT_AWS_TARGET "\r\n"));
    CHECK(strstr(headers, "Authorization: AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/eu-west-1/ecr/aws4_request, SignedHeaders=content-type;host;x-amz-date;x-amz-target, Signature="));
    CHECK(!at_aws_ask(&key, 1440938160, headers, 100)); /* no room */

    key.registry = "ghcr.io";
    CHECK(!at_aws_ask(&key, 1440938160, headers, sizeof headers));
}

static void test_answer(void) {
    char username[64], password[64], why[256];

    /* "AWS:pass:word" */
    const char *ok = "{\"authorizationData\": [{\"authorizationToken\": \"QVdTOnBhc3M6d29yZA==\", \"expiresAt\": 1.6E9, \"proxyEndpoint\": \"https://1.dkr.ecr.eu-west-1.amazonaws.com\"}]}";
    CHECK(at_aws_answer(ok, strlen(ok), username, sizeof username, password, sizeof password, why, sizeof why));
    CHECK(!strcmp(username, "AWS") && !strcmp(password, "pass:word"));
    CHECK(!at_aws_answer(ok, strlen(ok), username, sizeof username, password, 5, why, sizeof why)); /* no room */

    const char *refused = "{\"__type\": \"UnrecognizedClientException\", \"message\": \"The security token included in the request is invalid.\"}";
    CHECK(!at_aws_answer(refused, strlen(refused), username, sizeof username, password, sizeof password, why, sizeof why));
    CHECK(!strcmp(why, "Amazon refused the key: The security token included in the request is invalid."));

    static const char *const bad[] = { "", "{}", "{\"authorizationData\": []}", "{\"authorizationData\": [{\"authorizationToken\": \"!!\"}]}",
                                       "{\"authorizationData\": [{\"authorizationToken\": \"QVdT\"}]}" }; /* "AWS", without a colon */
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(!at_aws_answer(bad[i], strlen(bad[i]), username, sizeof username, password, sizeof password, why, sizeof why) && *why);
    }
}

int main(void) {
    test_signature();
    test_api();
    test_ask();
    test_answer();
    printf("test_aws ok\n");
    return 0;
}
