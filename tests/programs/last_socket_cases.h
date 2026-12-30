/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary socket calls. Everything stays on this machine:
 * pairs, and TCP and UDP on 127.0.0.1 with ports that the kernel picks. */
struct last_address { uint16_t family, port; uint8_t ip[4], padding[8]; };
struct last_message {
    void *name;
    unsigned name_length, pad;
    struct last_iovec *parts;
    unsigned long count;
    void *control;
    unsigned long control_length;
    int flags, tail;
};
struct last_batch { struct last_message message; unsigned length, pad; };
_Static_assert(sizeof(struct last_message) == 56 && sizeof(struct last_batch) == 64, "LP64 messages");
enum { LAST_UNIX = 1, LAST_INET = 2, LAST_STREAM = 1, LAST_DATAGRAM = 2, LAST_DONTWAIT = 0x40, LAST_NOSIGNAL = 0x4000 };

static long last_bound(long type, struct last_address *own) {
    unsigned length = sizeof(*own);
    long fd = SYS(socket, LAST_INET, type | O_CLOEXEC, 0, 0, 0, 0);
    *own = (struct last_address){.family = LAST_INET, .ip = {127, 0, 0, 1}};
    if (fd < 0 || SYS(bind, fd, own, sizeof(*own), 0, 0, 0) != 0 ||
        SYS(getsockname, fd, own, &length, 0, 0, 0) != 0) finish(213);
    return fd;
}

static void last_udp(void) {
    struct last_address first, second, from = {0, 0, {0}, {0}};
    unsigned char bytes[8] = {0};
    unsigned length = sizeof(from);
    long a = last_bound(LAST_DATAGRAM, &first), b = last_bound(LAST_DATAGRAM, &second);
    REC(bind, 900, first.port != 0 && second.port != 0 && first.port != second.port);
    REC(getsockname, 900, first.family == LAST_INET && little_value(first.ip, 4) == 16777343);
    REC(sendto, 900, SYS(sendto, a, "hello!", d13_negative ? 6 : 5, 0, &second, sizeof(second)));
    REC(recvfrom, 900, SYS(recvfrom, b, bytes, sizeof(bytes), 0, &from, &length) > 0);
    REC(recvfrom, 901, bytes[0]);
    REC(recvfrom, 902, length);
    REC(recvfrom, 903, from.family == LAST_INET && from.port == first.port && little_value(from.ip, 4) == 16777343);
    int value = -1;
    length = sizeof(value);
    REC(getsockopt, 900, SYS(getsockopt, b, 1, 3, &value, &length, 0));
    REC(getsockopt, 901, value);
    close_fd(a);
    close_fd(b);
}

static void last_tcp(void) {
    struct last_address own, peer;
    unsigned char byte = 0;
    long listener = last_bound(LAST_STREAM, &own);
    last_done(SYS(listen, listener, 4, 0, 0, 0, 0));
    /* The connection is made while the call has long returned. */
    long client = SYS(socket, LAST_INET, LAST_STREAM | O_NONBLOCK, 0, 0, 0, 0);
    REC(connect, 900, SYS(connect, client, &own, sizeof(own), 0, 0, 0));
    struct last_pollfd ready = {(int)client, 4, 0};
    const struct __kernel_timespec limit = {20, 0};
    REC(connect, 901, SYS(ppoll, &ready, 1, &limit, 0, 8, 0));
    int error = -1;
    unsigned length = sizeof(error);
    last_done(SYS(getsockopt, client, 1, 4, &error, &length, 0));
    REC(connect, 902, error);
    REC(connect, 903, SYS(connect, client, &own, sizeof(own), 0, 0, 0));
    /* Only four bytes of the address fit. The rest of the buffer stays. */
    volatile unsigned char *raw = (volatile unsigned char *)&peer;
    for (unsigned i = 0; i < sizeof(peer); ++i) raw[i] = 0xa5;
    length = d13_negative ? sizeof(peer) : 4;
    long server = SYS(accept, listener, &peer, &length, 0, 0, 0);
    REC(accept, 900, server >= 0 ? 1 : server);
    REC(accept, 901, length);
    REC(accept, 902, peer.family);
    REC(accept, 903, raw[4] == 127);
    REC(accept, 904, raw[15]);
    /* A second connection on the same listener, taken without any flags. */
    long second = SYS(socket, LAST_INET, LAST_STREAM, 0, 0, 0, 0);
    struct last_address local;
    length = sizeof(local);
    REC(listen, 900, SYS(connect, second, &own, sizeof(own), 0, 0, 0));
    last_done(SYS(getsockname, second, &local, &length, 0, 0, 0));
    length = sizeof(peer);
    long other = SYS(accept4, listener, &peer, &length, 0, 0, 0);
    REC(accept4, 900, other >= 0 ? 1 : other);
    REC(accept4, 901, length);
    REC(accept4, 902, peer.family == LAST_INET && peer.port == local.port && little_value(peer.ip, 4) == 16777343);
    REC(accept4, 903, SYS(fcntl, other, F_GETFD, 0, 0, 0, 0));
    REC(accept4, 904, flags_of(other) & O_NONBLOCK);
    last_done(SYS(sendto, second, "2", 1, 0, 0, 0) != 1 || SYS(sendto, client, "1", 1, 0, 0, 0) != 1);
    REC(listen, 901, SYS(recvfrom, other, &byte, 1, 0, 0, 0) == 1 ? byte : -1);
    REC(listen, 902, SYS(recvfrom, server, &byte, 1, 0, 0, 0) == 1 ? byte : -1);
    close_fd(other);
    close_fd(second);
    close_fd(server);
    close_fd(client);
    close_fd(listener);
}

static void last_datagram_pair(void) {
    int pair[2];
    unsigned char bytes[8] = {0};
    REC(socketpair, 900, SYS(socketpair, LAST_UNIX, LAST_DATAGRAM, 0, pair, 0, 0));
    last_done(SYS(sendto, pair[0], "abc", 3, 0, 0, 0) != 3 || SYS(sendto, pair[0], "de", 2, 0, 0, 0) != 2);
    REC(socketpair, 901, SYS(recvfrom, pair[1], bytes, 8, 0, 0, 0));
    REC(socketpair, 902, SYS(recvfrom, pair[1], bytes, 8, 0, 0, 0));
    REC(socketpair, 903, little_value(bytes, 3));
    struct last_iovec part = {(void *)"longer", 6};
    struct last_message message = {.parts = &part, .count = 1};
    REC(sendmsg, 900, SYS(sendmsg, pair[0], &message, 0, 0, 0, 0));
    part = (struct last_iovec){bytes, d13_negative ? 8 : 4};
    REC(recvmsg, 900, SYS(recvmsg, pair[1], &message, 0, 0, 0, 0) >= 4);
    REC(recvmsg, 901, message.flags);
    REC(recvmsg, 902, little_value(bytes, 4));
    REC(recvmsg, 903, SYS(recvfrom, pair[1], bytes, 8, LAST_DONTWAIT, 0, 0));
    /* One packet is there, and the array has room for three. */
    part = (struct last_iovec){(void *)"one", 3};
    struct last_batch out = {{.parts = &part, .count = 1}, 99, 0};
    REC(sendmmsg, 900, SYS(sendmmsg, pair[0], &out, 1, 0, 0, 0));
    REC(sendmmsg, 901, out.length);
    static unsigned char room[3][8];
    static struct last_iovec parts[3];
    static struct last_batch in[3];
    for (unsigned i = 0; i < 3; ++i) {
        parts[i] = (struct last_iovec){room[i], 8};
        in[i].message.parts = &parts[i];
        in[i].message.count = 1;
        in[i].length = 88;
    }
    REC(recvmmsg, 900, SYS(recvmmsg, pair[1], in, 3, LAST_DONTWAIT, 0, 0));
    REC(recvmmsg, 901, in[0].length);
    REC(recvmmsg, 902, in[1].length);
    REC(recvmmsg, 903, little_value(room[0], 3));
    close_fd(pair[0]);
    close_fd(pair[1]);
}

static void last_stream_pair(void) {
    int pair[2];
    unsigned char byte = 0;
    last_done(SYS(socketpair, LAST_UNIX, LAST_STREAM, 0, pair, 0, 0));
    int value = d13_negative ? 1 : 7;
    unsigned length = sizeof(value);
    REC(setsockopt, 900, SYS(setsockopt, pair[0], 1, 18, &value, sizeof(value), 0));
    value = -1;
    REC(getsockopt, 900, SYS(getsockopt, pair[0], 1, 18, &value, &length, 0));
    REC(getsockopt, 901, value);
    REC(getsockopt, 902, length);
    REC(getsockopt, 903, SYS(getsockopt, pair[0], 1, 9999, &value, &length, 0));
    struct { uint16_t family; char path[14]; } peer = {0, {0}};
    length = sizeof(peer);
    REC(getpeername, 900, SYS(getpeername, pair[0], &peer, &length, 0, 0, 0));
    REC(getpeername, 901, peer.family);
    REC(getpeername, 902, length);
    /* Shut for reading: an end of data here and a broken pipe over there. */
    REC(shutdown, 900, SYS(shutdown, pair[0], 0, 0, 0, 0, 0));
    REC(shutdown, 901, SYS(recvfrom, pair[0], &byte, 1, 0, 0, 0));
    REC(shutdown, 902, SYS(sendto, pair[1], "x", 1, LAST_NOSIGNAL, 0, 0));
    REC(shutdown, 903, SYS(sendto, pair[0], "y", 1, 0, 0, 0));
    REC(shutdown, 904, SYS(recvfrom, pair[1], &byte, 1, 0, 0, 0) == 1 ? byte : -1);
    close_fd(pair[0]);
    close_fd(pair[1]);
}
