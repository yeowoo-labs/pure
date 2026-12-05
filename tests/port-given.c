#define _GNU_SOURCE
/* LD_PRELOAD: the system's choice of a port made the worst one. A UDP socket
 * connected with no port named is given a free port of the system's range,
 * any of them; here it is first given the port PORT_GIVEN names, where that
 * port is free, as a system whose range holds it may, and the process says on
 * standard error how it went: {"port_given":N,"given":true}, or false where
 * the port was held (the system then chooses, as it would have). A node told
 * to listen on that port must hold it before a link of its opens such a
 * socket (tests/check.py). */
#include <dlfcn.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

/* (glibc's own type of the argument with _GNU_SOURCE, which RTLD_NEXT needs: a union of pointers.) */
int connect(int fd, __CONST_SOCKADDR_ARG where, socklen_t size) {
    static int (*real)(int, __CONST_SOCKADDR_ARG, socklen_t);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "connect"); /* as POSIX's dlsym example does */
    const struct sockaddr *to = where.__sockaddr__;
    const char *port = getenv("PORT_GIVEN");
    int type = 0;
    socklen_t type_size = sizeof(type);
    if (port && to && to->sa_family == AF_INET && !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) &&
        type == SOCK_DGRAM) {
        struct sockaddr_in own = {.sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port))};
        char line[64];
        int length = snprintf(line, sizeof(line), "{\"port_given\":%d,\"given\":%s}\n", atoi(port),
                              bind(fd, (struct sockaddr *)&own, sizeof(own)) ? "false" : "true");
        if (write(2, line, (size_t)length) < 0) { /* said nowhere */ }
    }
    return real(fd, where, size);
}
