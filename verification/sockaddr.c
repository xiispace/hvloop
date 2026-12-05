/* Exercise the address decoder's public outputs for every representable
 * socket family on this platform. Build against the configured libhv headers. */
#include "hvloop_shim.h"
#include <assert.h>
#include <limits.h>
#include <string.h>

int main(void) {
    struct sockaddr_storage storage = {0};
    struct sockaddr* addr = (struct sockaddr*)&storage;
    char ip[64];
    int port;
    uint32_t flow, scope;

    for (unsigned family = 0; family <= USHRT_MAX; ++family) {
        addr->sa_family = family;
        if ((unsigned)addr->sa_family != family) break;
        memset(ip, 'x', sizeof(ip));
        port = 123;
        flow = scope = 456;
        assert(hvloop_sockaddr_info(addr, ip, sizeof(ip), &port, &flow, &scope) == (int)family);
        assert(port == 0 && flow == 0 && scope == 0);
        if (family == AF_INET) {
            assert(strcmp(ip, "0.0.0.0") == 0);
        } else if (family == AF_INET6) {
            assert(strcmp(ip, "::") == 0);
        } else {
            assert(ip[0] == '\0');
        }
    }
    return 0;
}
