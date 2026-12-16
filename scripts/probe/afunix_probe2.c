/* Fork-only probe: Windows AF_UNIX stream teardown semantics, one thread,
 * every interleaving forced in program order (no timing). Prints one line per
 * scenario iteration and a tally per scenario. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ITERS 20

static char g_path[MAX_PATH];

static const char *
wsa_name(int e)
{
    switch (e) {
    case WSAECONNRESET: return "WSAECONNRESET";
    case WSAECONNABORTED: return "WSAECONNABORTED";
    case WSAESHUTDOWN: return "WSAESHUTDOWN";
    case WSAENOTCONN: return "WSAENOTCONN";
    case WSAEWOULDBLOCK: return "WSAEWOULDBLOCK";
    case WSAECONNREFUSED: return "WSAECONNREFUSED";
    case WSAETIMEDOUT: return "WSAETIMEDOUT";
    case WSAEINVAL: return "WSAEINVAL";
    default: return "other";
    }
}

static void
nonblock(SOCKET s)
{
    u_long one = 1;
    ioctlsocket(s, FIONBIO, &one);
}

static SOCKET
mk_listener(int backlog)
{
    SOCKADDR_UN sa;
    SOCKET l = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy_s(sa.sun_path, sizeof(sa.sun_path), g_path);
    DeleteFileA(g_path);
    if (l == INVALID_SOCKET || bind(l, (SOCKADDR *)&sa, sizeof(sa)) != 0 ||
        listen(l, backlog) != 0) {
        printf("listener setup failed: %d\n", WSAGetLastError());
        exit(2);
    }
    nonblock(l);
    return l;
}

/* non-blocking connect; *imm = immediate WSA error (0 = connected at once) */
static SOCKET
connect_nb(int *imm, int *soerr, short *rev, int poll_ms)
{
    SOCKADDR_UN sa;
    SOCKET c = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy_s(sa.sun_path, sizeof(sa.sun_path), g_path);
    nonblock(c);
    *imm = 0;
    *soerr = 0;
    *rev = 0;
    if (connect(c, (SOCKADDR *)&sa, sizeof(sa)) != 0) {
        *imm = WSAGetLastError();
        if (*imm == WSAEWOULDBLOCK) {
            WSAPOLLFD p = {0};
            int sl = (int)sizeof(*soerr);
            p.fd = c;
            p.events = POLLWRNORM;
            WSAPoll(&p, 1, poll_ms);
            *rev = p.revents;
            getsockopt(c, SOL_SOCKET, SO_ERROR, (char *)soerr, &sl);
        }
    }
    return c;
}

static SOCKET
connect_ok(void)
{
    int imm, soerr;
    short rev;
    SOCKET c = connect_nb(&imm, &soerr, &rev, 2000);
    if ((imm != 0 && imm != WSAEWOULDBLOCK) || soerr != 0) {
        printf("connect failed: imm=%d soerr=%d\n", imm, soerr);
        exit(2);
    }
    return c;
}

static short
wait_rd(SOCKET s, int ms)
{
    WSAPOLLFD p = {0};
    p.fd = s;
    p.events = POLLRDNORM;
    return WSAPoll(&p, 1, ms) > 0 ? p.revents : 0;
}

static SOCKET
accept_one(SOCKET l)
{
    SOCKET s;
    wait_rd(l, 2000);
    s = accept(l, NULL, NULL);
    if (s == INVALID_SOCKET) {
        printf("accept failed: %d\n", WSAGetLastError());
        exit(2);
    }
    nonblock(s);
    return s;
}

/* recv until EOF/error/1 s of silence; appends a description to out */
static void
read_report(SOCKET c, char *out, size_t cap)
{
    char buf[256];
    for (int i = 0; i < 10; i++) {
        short rev = wait_rd(c, 1000);
        int r = recv(c, buf, (int)sizeof(buf) - 1, 0);
        size_t n = strlen(out);
        if (r > 0) {
            buf[r] = 0;
            for (int k = 0; k < r; k++)
                if (buf[k] == '\n') buf[k] = '|';
            snprintf(out + n, cap - n, " data(rev=0x%x)='%s'", (unsigned)rev, buf);
            continue;
        }
        if (r == 0) {
            snprintf(out + n, cap - n, " EOF(rev=0x%x)", (unsigned)rev);
            return;
        }
        int e = WSAGetLastError();
        snprintf(out + n, cap - n, " ERR(rev=0x%x)=%s(%d)", (unsigned)rev, wsa_name(e), e);
        if (e != WSAEWOULDBLOCK) return;
    }
}

static void
send_report(SOCKET c, const char *what, char *out, size_t cap)
{
    int r = send(c, what, (int)strlen(what), 0);
    size_t n = strlen(out);
    if (r >= 0)
        snprintf(out + n, cap - n, " send=%d", r);
    else
        snprintf(out + n, cap - n, " send=ERR %s(%d)", wsa_name(WSAGetLastError()),
                 WSAGetLastError());
}

static void
drain(SOCKET s)
{
    char junk[512];
    while (recv(s, junk, sizeof(junk), 0) > 0) {}
}

/* server side of the lingering close: read until EOF or error */
static void
server_until_eof(SOCKET s, char *out, size_t cap)
{
    size_t n = strlen(out);
    snprintf(out + n, cap - n, " | server:");
    read_report(s, out, cap);
}


/* mqvpnctl's connect: connect() (non-blocking) -> WSAPoll(POLLWRNORM) ->
 * SO_ERROR. Here the endpoint acts between connect() and the poll. */
static SOCKET
connect_start(int *imm)
{
    SOCKADDR_UN sa;
    SOCKET c = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy_s(sa.sun_path, sizeof(sa.sun_path), g_path);
    nonblock(c);
    *imm = connect(c, (SOCKADDR *)&sa, sizeof(sa)) == 0 ? 0 : WSAGetLastError();
    return c;
}

static void
connect_finish(SOCKET c, int imm, char *out, size_t cap)
{
    WSAPOLLFD p = {0};
    int soerr = -1, sl = (int)sizeof(soerr), n;
    SOCKADDR_UN peer;
    int pl = (int)sizeof(peer), gp;
    size_t k = strlen(out);
    p.fd = c;
    p.events = POLLWRNORM;
    n = WSAPoll(&p, 1, 2000);
    getsockopt(c, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl);
    gp = getpeername(c, (SOCKADDR *)&peer, &pl) == 0 ? 0 : WSAGetLastError();
    snprintf(out + k, cap - k,
             " connect=%s poll=%d rev=0x%x so_error=%d getpeername=%s%s", imm ? wsa_name(imm) : "0",
             n, (unsigned)p.revents, soerr, gp ? wsa_name(gp) : "ok",
             (p.revents & (POLLERR | POLLHUP)) && soerr == 0 ? " [mqvpnctl: REFUSED, exit 5]" : "");
}

/* C0: the poll runs before the accept (the usual order) */
static void
c0(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c = connect_start(&imm);
    connect_finish(c, imm, out, cap);
    SOCKET s = accept_one(l);
    closesocket(s);
    closesocket(c);
}

/* C1: busy line + shutdown(SD_SEND), endpoint still open (this PR) */
static void
c1(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c = connect_start(&imm), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    connect_finish(c, imm, out, cap);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
    server_until_eof(s, out, cap);
    closesocket(s);
}

/* C2: main's reject_busy (line, shutdown, drain, close) before the poll */
static void
c2(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c = connect_start(&imm), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    closesocket(s);
    connect_finish(c, imm, out, cap);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
}

/* C3: accepted, nothing written yet (the endpoint before its write) */
static void
c3(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c = connect_start(&imm), s = accept_one(l);
    connect_finish(c, imm, out, cap);
    closesocket(s);
    closesocket(c);
}

/* C4: the listener closes with the connection still pending (never accepted) */
static void
c4(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c, l2;
    (void)l;
    l2 = mk_listener(4);
    c = connect_start(&imm);
    closesocket(l2);
    DeleteFileA(g_path);
    connect_finish(c, imm, out, cap);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
}

/* C5: a socket file whose listener is gone */
static void
c5(SOCKET l, char *out, size_t cap)
{
    int imm;
    SOCKET c, l2;
    (void)l;
    l2 = mk_listener(4);
    closesocket(l2); /* the socket file stays */
    c = connect_start(&imm);
    connect_finish(c, imm, out, cap);
    closesocket(c);
    DeleteFileA(g_path);
}

typedef void (*scenario_fn)(SOCKET l, char *out, size_t cap);

static void
run(const char *name, scenario_fn fn)
{
    char outs[ITERS][1024];
    int seen[ITERS] = {0};
    for (int i = 0; i < ITERS; i++) {
        SOCKET l = mk_listener(16);
        outs[i][0] = 0;
        fn(l, outs[i], sizeof(outs[i]));
        closesocket(l);
        DeleteFileA(g_path);
    }
    for (int i = 0; i < ITERS; i++) {
        int count = 0;
        if (seen[i]) continue;
        for (int k = i; k < ITERS; k++)
            if (!seen[k] && strcmp(outs[i], outs[k]) == 0) {
                seen[k] = 1;
                count++;
            }
        printf("%-4s %2d/%d:%s\n", name, count, ITERS, outs[i]);
    }
    fflush(stdout);
}

int
main(void)
{
    WSADATA wsa;
    char tmp[MAX_PATH];
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    GetTempPathA(sizeof(tmp), tmp);
    snprintf(g_path, sizeof(g_path), "%safunix-probe-%lu.sock", tmp,
             (unsigned long)GetCurrentProcessId());
    printf("connect completion as mqvpnctl checks it (src/cli/ctl_sock_win.c)\n");
    run("C0", c0);
    run("C1", c1);
    run("C2", c2);
    run("C3", c3);
    run("C4", c4);
    run("C5", c5);
    WSACleanup();
    return 0;
}
