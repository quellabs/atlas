/* What the worker makes of Docker's statuses and IDs of containers. */
#include "check.h"
#include "worker/docker/container.h"

#include <stdio.h>
#include <string.h>

static void test_states(void) {
    CHECK(at_container_state(NULL) == AT_CONTAINER_GONE);
    CHECK(at_container_state("running") == AT_CONTAINER_RUNNING);
    CHECK(at_container_state("paused") == AT_CONTAINER_RUNNING);
    CHECK(at_container_state("restarting") == AT_CONTAINER_RUNNING);
    CHECK(at_container_state("exited") == AT_CONTAINER_STOPPED);
    CHECK(at_container_state("dead") == AT_CONTAINER_STOPPED);
    CHECK(at_container_state("created") == AT_CONTAINER_CREATED);

    /* docker rm -f kills the container first: that is no end of its task. */
    CHECK(at_container_state("removing") == AT_CONTAINER_REMOVING);
}

static void test_ids(void) {
    char id[AT_CONTAINER_ID_LEN + 2];
    memset(id, 'a', AT_CONTAINER_ID_LEN);
    id[AT_CONTAINER_ID_LEN] = '\0';
    CHECK(at_container_id_valid(id));
    CHECK(at_container_id_valid("1f2e3d4c5b6a79801f2e3d4c5b6a79801f2e3d4c5b6a79801f2e3d4c5b6a7980"));

    /* Nothing else goes into a request's path. */
    CHECK(!at_container_id_valid(NULL) && !at_container_id_valid("") && !at_container_id_valid("atlas-cli-T-a"));
    id[0] = 'A';
    CHECK(!at_container_id_valid(id));
    id[0] = '/';
    CHECK(!at_container_id_valid(id));
    id[0]                       = 'a';
    id[AT_CONTAINER_ID_LEN]     = 'a';
    id[AT_CONTAINER_ID_LEN + 1] = '\0';
    CHECK(!at_container_id_valid(id));
}

int main(void) {
    test_states();
    test_ids();
    puts("test_container ok");
    return 0;
}
