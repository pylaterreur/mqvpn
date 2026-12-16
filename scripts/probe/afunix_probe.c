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

typedef void (*scenario_fn)(SOCKET l, char *out, size_t cap);

/* S1: hello unread at the server's close (no shutdown, no drain) */
static void
s1(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send_report(c, "hello\n", out, cap);
    wait_rd(s, 2000);
    send(s, "BUSY\n", 5, 0);
    closesocket(s);
    read_report(c, out, cap);
    closesocket(c);
}

/* S1b: BUSY already readable at the client when the server closes with the
 * hello unread */
static void
s1b(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send_report(c, "hello\n", out, cap);
    wait_rd(s, 2000);
    send(s, "BUSY\n", 5, 0);
    wait_rd(c, 2000);
    closesocket(s);
    read_report(c, out, cap);
    closesocket(c);
}

/* S1c: as S1b with shutdown(SD_SEND) before the close (main's reject_busy
 * when the hello lands between the drain and the close) */
static void
s1c(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    send_report(c, "hello\n", out, cap);
    wait_rd(s, 2000);
    closesocket(s);
    read_report(c, out, cap);
    closesocket(c);
}

/* S2: main's reject_busy, then the client sends its hello */
static void
s2(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    closesocket(s);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
}

/* S2b: as S2, but the client waits until BUSY is readable before sending */
static void
s2b(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    closesocket(s);
    wait_rd(c, 2000);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
}

/* S2c: main's reject_busy and a client that never sends (control) */
static void
s2c(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    closesocket(s);
    read_report(c, out, cap);
    closesocket(c);
}

/* S3: the hello is already at the server when reject_busy runs */
static void
s3(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok();
    send_report(c, "hello\n", out, cap);
    SOCKET s = accept_one(l);
    wait_rd(s, 2000);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    closesocket(s);
    read_report(c, out, cap);
    closesocket(c);
}

/* S4: lingering close: BUSY, shutdown(SD_SEND), the server keeps reading
 * until the client's EOF, then closes */
static void
s4(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    drain(s);
    send_report(c, "hello\n", out, cap);
    read_report(c, out, cap);
    closesocket(c);
    server_until_eof(s, out, cap);
    closesocket(s);
}

/* S4b: lingering close, the client closes without sending */
static void
s4b(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok(), s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    read_report(c, out, cap);
    closesocket(c);
    server_until_eof(s, out, cap);
    closesocket(s);
}

/* S4c: lingering close, the hello arrives before the accept */
static void
s4c(SOCKET l, char *out, size_t cap)
{
    SOCKET c = connect_ok();
    send_report(c, "hello\n", out, cap);
    SOCKET s = accept_one(l);
    send(s, "BUSY\n", 5, 0);
    shutdown(s, SD_SEND);
    read_report(c, out, cap);
    closesocket(c);
    server_until_eof(s, out, cap);
    closesocket(s);
}

static void
run(const char *name, scenario_fn fn)
{
    char outs[ITERS][1024];
    int seen[ITERS] = {0};
    SOCKET l = mk_listener(16);
    for (int i = 0; i < ITERS; i++) {
        outs[i][0] = 0;
        fn(l, outs[i], sizeof(outs[i]));
    }
    closesocket(l);
    DeleteFileA(g_path);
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

/* S6: backlog: connect without ever accepting */
static void
s6(int backlog)
{
    SOCKET l = mk_listener(backlog), cs[80];
    int n = 0;
    printf("S6   listen(%d), never accept:\n", backlog);
    for (int i = 0; i < 80; i++) {
        int imm, soerr;
        short rev;
        cs[n] = connect_nb(&imm, &soerr, &rev, 300);
        n++;
        if (imm != 0 || soerr != 0 || i < 2)
            printf("  connect #%d: immediate=%s(%d) poll_rev=0x%x so_error=%s(%d)\n", i + 1,
                   imm ? wsa_name(imm) : "0", imm, (unsigned)rev,
                   soerr ? wsa_name(soerr) : "0", soerr);
        if ((imm != 0 && imm != WSAEWOULDBLOCK) || soerr != 0 ||
            (imm == WSAEWOULDBLOCK && !(rev & POLLWRNORM)))
            break;
    }
    printf("  stopped after %d connects\n", n);
    for (int i = 0; i < n; i++)
        closesocket(cs[i]);
    closesocket(l);
    DeleteFileA(g_path);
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
    printf("path %s\n", g_path);
    printf("legend: client-side results; rev = WSAPoll revents before the recv\n");
    run("S1", s1);
    run("S1b", s1b);
    run("S1c", s1c);
    run("S2", s2);
    run("S2b", s2b);
    run("S2c", s2c);
    run("S3", s3);
    run("S4", s4);
    run("S4b", s4b);
    run("S4c", s4c);
    s6(1);
    s6(32);
    WSACleanup();
    return 0;
}
