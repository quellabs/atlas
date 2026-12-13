#include "names/access.h"

#include <string.h>
#include <uv.h>

#define NETWORKS_MAX 128

static uint8_t networks[NETWORKS_MAX][2][4]; /* our address, and the mask */
static size_t  nnetworks;

/**
 * Checks whether an address cannot be one on the internet (RFC 1918 and 6598,
 * and those of the machine itself).
 * @param ip  the address
 * @return    nonzero if so
 */
int at_access_private(const uint8_t ip[4]) {
    return ip[0] == 10 || ip[0] == 127 || (ip[0] == 172 && (ip[1] & 0xf0) == 16) || (ip[0] == 192 && ip[1] == 168) || (ip[0] == 100 && (ip[1] & 0xc0) == 64);
}

/**
 * Checks whether an address is in one of our networks, and is not one on the
 * internet.
 * @param ip    the address
 * @param own   our own in that network
 * @param mask  which bits all addresses in it have in common
 * @return      nonzero if so
 */
int at_access_near(const uint8_t ip[4], const uint8_t own[4], const uint8_t mask[4]) {
    for (int i = 0; i < 4; i++) {
        if ((ip[i] & mask[i]) != (own[i] & mask[i])) {
            return 0;
        }
    }
    return at_access_private(ip);
}

/**
 * Finds out which networks we are on. Docker can make new ones at any time.
 */
void at_access_refresh(void) {
    uv_interface_address_t *all;
    int                     n;
    if (uv_interface_addresses(&all, &n) != 0) {
        return;
    }

    /* Keep the address and netmask of every IPv4 interface. */
    nnetworks = 0;
    for (int i = 0; i < n && nnetworks < NETWORKS_MAX; i++) {
        if (all[i].address.address4.sin_family != AF_INET) {
            continue;
        }
        memcpy(networks[nnetworks][0], &all[i].address.address4.sin_addr, 4);
        memcpy(networks[nnetworks++][1], &all[i].netmask.netmask4.sin_addr, 4);
    }
    uv_free_interface_addresses(all, n);
}

/**
 * Checks whether an address is on one of our own networks.
 * @param ip  the address
 * @return    nonzero if it is
 */
int at_access_local(const uint8_t ip[4]) {
    for (size_t i = 0; i < nnetworks; i++) {
        if (at_access_near(ip, networks[i][0], networks[i][1])) {
            return 1;
        }
    }
    return ip[0] == 127;
}
