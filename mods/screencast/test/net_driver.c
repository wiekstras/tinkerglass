// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <net/if.h>
#include <unistd.h>

#include "../bridge/net.h"

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int port_of(int fd) {
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    CHECK(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
    return ntohs(a.sin_port);
}

static int readable(int fd, int ms) {
    struct pollfd pf = { fd, POLLIN, 0 };
    return poll(&pf, 1, ms) == 1;
}

static struct sockaddr_in addr(const char *ip, int port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    CHECK(inet_pton(AF_INET, ip, &a.sin_addr) == 1);
    return a;
}

static void tcp(void) {
    char err[200] = "";
    int ls = net_listen("127.0.0.1", 0, err, sizeof err);
    CHECK(ls >= 0);
    int port = port_of(ls);
    const unsigned lo = if_nametoindex("lo");
    CHECK(lo && net_link_matches(ls, "lo", lo, addr("127.0.0.1", 0).sin_addr));
    CHECK(!net_link_matches(ls, "lo", lo, addr("127.0.0.2", 0).sin_addr));
    CHECK(port > 0);
    CHECK(net_accept(ls) < 0 && errno == EAGAIN);
    printf("accept with nobody waiting: EAGAIN\n");

    int c = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = addr("127.0.0.1", port);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof a) == 0);
    CHECK(readable(ls, 2000));
    int s = net_accept(ls);
    CHECK(s >= 0);
    int v = 0;
    socklen_t n = sizeof v;
    CHECK(getsockopt(s, IPPROTO_TCP, TCP_NODELAY, &v, &n) == 0 && v);
    CHECK(getsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &v, &n) == 0 && v);
    CHECK(getsockopt(s, SOL_SOCKET, SO_SNDBUF, &v, &n) == 0 && v >= 256 * 1024);
    CHECK(fcntl(s, F_GETFD) & FD_CLOEXEC);
    CHECK(fcntl(ls, F_GETFD) & FD_CLOEXEC);
    CHECK(!(fcntl(s, F_GETFL) & O_NONBLOCK));
    CHECK(send(c, "hello", 5, 0) == 5);
    char b[8] = "";
    CHECK(recv(s, b, sizeof b, 0) == 5 && !memcmp(b, "hello", 5));
    printf("accepted client: nodelay keepalive sndbuf cloexec blocking, bytes cross\n");
    close(s);
    close(c);

    CHECK(net_listen("127.0.0.1", port, err, sizeof err) < 0 && errno == EADDRINUSE);
    CHECK(strstr(err, "cannot listen on TCP port") && strstr(err, "in use"));
    printf("port taken: reported\n");
    CHECK(net_listen(NULL, 70000, err, sizeof err) < 0 && !strcmp(err, "cannot listen on TCP port 70000: out of range"));
    CHECK(net_listen("x", 1, err, sizeof err) < 0 && !strcmp(err, "cannot listen on TCP port 1: bad address"));
    close(ls);

    ls = net_listen("127.0.0.2", 0, err, sizeof err);
    CHECK(ls >= 0);
    port = port_of(ls);
    c = socket(AF_INET, SOCK_STREAM, 0);
    a = addr("127.0.0.1", port);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof a) < 0 && errno == ECONNREFUSED);
    close(c);
    printf("bound to one address: not reachable on another\n");
    close(ls);
}

static int ask(int cli, const char *to, int port, const char *msg, size_t len) {
    struct sockaddr_in a = addr(to, port);
    return sendto(cli, msg, len, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)len;
}

static void udp(void) {
    char err[200] = "";
    int d = net_discovery_open(0, err, sizeof err);
    CHECK(d >= 0);
    CHECK(fcntl(d, F_GETFD) & FD_CLOEXEC);
    int port = port_of(d);
    int cli = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(cli >= 0);
    struct sockaddr_in me = addr("0.0.0.0", 0);
    CHECK(bind(cli, (struct sockaddr *)&me, sizeof me) == 0);

    unsigned lo = if_nametoindex("lo");
    struct in_addr local = addr("127.0.0.1", 0).sin_addr;
    const char *hosts[] = { "127.0.0.1", "127.0.0.2" };
    for (int i = 0; i < 2; i++) {
        CHECK(ask(cli, hosts[i], port, "TGD?", 4));
        CHECK(readable(d, 2000));
        CHECK(net_discovery_handle(d, 4242, lo, addr(hosts[i], 0).sin_addr) == 1);
        CHECK(readable(cli, 2000));
        char b[64] = "";
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t r = recvfrom(cli, b, sizeof b - 1, 0, (struct sockaddr *)&from, &fl);
        CHECK(r > 0);
        char want[64], src[INET_ADDRSTRLEN];
        snprintf(want, sizeof want, "TGD! %s 4242\n", hosts[i]);
        CHECK(!strcmp(b, want));
        inet_ntop(AF_INET, &from.sin_addr, src, sizeof src);
        CHECK(!strcmp(src, hosts[i]) && ntohs(from.sin_port) == port);
        printf("asked %s: reply %.*s from %s\n", hosts[i], (int)(r - 1), b, src);
    }

    CHECK(ask(cli, "127.0.0.1", port, "TGD?", 4));
    CHECK(readable(d, 2000));
    CHECK(net_discovery_handle(d, 4242, lo + 1000, local) == 0);
    CHECK(!readable(cli, 200));
    printf("a request on another interface: no reply\n");
    CHECK(ask(cli, "127.0.0.2", port, "TGD?", 4));
    CHECK(readable(d, 2000));
    CHECK(net_discovery_handle(d, 4242, lo, local) == 0);
    CHECK(!readable(cli, 200));

    const struct { const char *msg; size_t len; } junk[] = {
        { "TGD", 3 }, { "TGD?\n", 5 }, { "TGD?x", 5 }, { "tgd?", 4 }, { "TGD! 1 2\n", 9 }, { "", 0 },
        { "TGD?TGD?TGD?TGD?TGD?TGD?TGD?TGD?", 32 },
    };
    for (size_t i = 0; i < sizeof junk / sizeof *junk; i++) CHECK(ask(cli, "127.0.0.1", port, junk[i].msg, junk[i].len));
    CHECK(readable(d, 2000));
    usleep(50000);
    CHECK(net_discovery_handle(d, 4242, lo, local) == 0);
    CHECK(!readable(cli, 200));
    printf("malformed requests: no reply\n");

    usleep(1100000);
    int sent = 0, got = 0;
    for (int i = 0; i < 100; i++) sent += ask(cli, "127.0.0.1", port, "TGD?", 4);
    usleep(50000);
    while (readable(d, 100)) net_discovery_handle(d, 4242, lo, local);
    while (readable(cli, 100)) {
        char b[64];
        CHECK(recv(cli, b, sizeof b, 0) > 0);
        got++;
    }
    CHECK(sent == 100 && got >= 1 && got <= 16);
    printf("flood of 100: replies bounded\n");

    usleep(1100000);
    CHECK(ask(cli, "127.0.0.1", port, "TGD?", 4));
    CHECK(readable(d, 2000));
    CHECK(net_discovery_handle(d, 4242, lo, local) == 1);
    CHECK(readable(cli, 2000));
    printf("after the window: answers again\n");

    close(cli);
    close(d);
    CHECK(net_discovery_open(70000, err, sizeof err) < 0 && strstr(err, "out of range"));
}

int main(void) {
    tcp();
    udp();
    printf("done\n");
    return 0;
}
