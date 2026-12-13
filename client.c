#include "net.h"
#include "output.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

typedef struct {
    int fd, side, live, done;
    uint32_t id, seq;
    size_t rxn, pn;
    long long seen, beat, retry, end;
    unsigned char rx[HDR + MSG_N];
    unsigned char plan[PLAN_N];
} Cli;

static volatile sig_atomic_t stop;

static void on_stop(int sig) {
    stop = sig;
}

static int show(const unsigned char *buf, size_t n) {
    while (n) {
        ssize_t k = write(STDOUT_FILENO, buf, n);
        if (k <= 0) return 0;
        buf += k;
        n -= (size_t) k;
    }
    return 1;
}

static int job(Cli *c, const unsigned char *buf, size_t n) {
    Battle b;
    if (!job_read(buf, n, &b)) return 0;
    Plan plan[MAX_TANKS];
    for (int i = 0; i < b.n; ++i) {
        if (b.tank[i].side == c->side) tank_plan(&b, i, &plan[i]);
    }
    c->pn = plan_pack(c->plan, &b, c->side, plan);
    pkt_send(c->fd, NULL, c->id, REPLY, 0, c->plan, c->pn);
    c->retry = ms() + RETRY;
    out_plans_fd(STDOUT_FILENO, &b, plan, c->side);
    return 1;
}

static int msg(Cli *c, unsigned type, const unsigned char *buf, size_t n) {
    if (type == END || type == ERR) {
        c->done = show(buf, n) && type == END ? 1 : -1;
        c->end = ms() + LEASE;
        c->retry = 0;
        return 1;
    }
    if (type == INFO || (WATCH && type == VIEW)) return show(buf, n);
    return !WATCH && type == JOB && job(c, buf, n);
}

/* Собираем сообщения из подтверждённых частей по порядку */
static int feed(Cli *c, const unsigned char *buf, size_t n) {
    while (n && !c->done) {
        size_t need = HDR;
        if (c->rxn >= HDR) need += net_get(c->rx + 4);
        size_t k = need - c->rxn;
        if (k > n) k = n;
        memcpy(c->rx + c->rxn, buf, k);
        c->rxn += k;
        buf += k;
        n -= k;
        if (c->rxn < HDR) continue;
        size_t len = net_get(c->rx + 4);
        if (len > MSG_N) return 0;
        if (c->rxn < HDR + len) continue;
        if (!msg(c, net_get(c->rx), c->rx + HDR, len)) return 0;
        c->rxn = 0;
    }
    return 1;
}

static int cli_read(Cli *c) {
    Pkt pk;
    if (!pkt_read(c->fd, NULL, &pk) || pk.id != c->id) return 1;
    if (c->done && pk.kind == CLOSED && !pk.n && pk.seq == c->seq - 1) {
        c->end = ms();
        return 1;
    }
    if (pk.kind != DATA && pk.kind != PONG && pk.kind != GOT) return 1;
    c->live = 1;
    c->seen = ms();
    if (pk.kind == GOT && pk.n == 8 && c->pn && !memcmp(pk.buf, c->plan, 8)) c->pn = 0;
    if (pk.kind != DATA || !pk.n) return 1;
    if (!c->done && pk.seq == c->seq) {
        if (!feed(c, pk.buf, pk.n)) return 0;
        ++c->seq;
    }
    if (pk.seq == c->seq - 1) pkt_send(c->fd, NULL, c->id, ACK, pk.seq, NULL, 0);
    return 1;
}

static int cli_run(Cli *c, unsigned char role) {
    struct pollfd fd = {.fd = c->fd, .events = POLLIN};
    c->seen = ms();
    while (!stop) {
        long long now = ms();
        if (c->done) {
            if (now >= c->end) break;
            if (now >= c->retry) {
                pkt_send(c->fd, NULL, c->id, ACK, c->seq - 1, NULL, 0);
                c->retry = now + RETRY;
            }
        } else {
            if (now - c->seen >= LEASE) break;
            if (now >= c->beat) {
                if (c->live) pkt_send(c->fd, NULL, c->id, PING, 0, NULL, 0);
                else pkt_send(c->fd, NULL, c->id, JOIN, 0, &role, 1);
                c->beat = now + (c->live ? BEAT : RETRY);
            }
            if (c->pn && now >= c->retry) {
                pkt_send(c->fd, NULL, c->id, REPLY, 0, c->plan, c->pn);
                c->retry = now + RETRY;
            }
        }
        if (poll(&fd, 1, RETRY) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fd.revents & POLLIN) {
            if (!cli_read(c)) break;
        } else if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (c->done) break;
            if (fd.revents & POLLERR) {
                Pkt pk;
                pkt_read(c->fd, NULL, &pk);
            } else {
                break;
            }
        }
    }
    if (c->live && !c->done) {
        for (int i = 0; i < 3; ++i) pkt_send(c->fd, NULL, c->id, LEAVE, 0, NULL, 0);
    }
    return c->done == 1;
}

int main(int argc, char **argv) {
    Cli c = {.side = -1, .seq = 1};
    if (!WATCH && argc == 4 && (!strcmp(argv[3], "A") || !strcmp(argv[3], "B"))) {
        c.side = argv[3][0] - 'A';
    }
    if ((argc == 2 && !strcmp(argv[1], "--help")) || (WATCH ? argc != 3 : c.side < 0)) {
        dprintf(STDOUT_FILENO, "Запуск: %s IP PORT%s\n", argv[0], WATCH ? "" : " A|B");
        return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 1;
    }
    struct sigaction sa = {.sa_handler = on_stop};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) return 1;
    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL) < 0) return 1;
    do {
        if (getrandom(&c.id, sizeof(c.id), 0) != sizeof(c.id)) return 1;
    } while (!c.id);
    c.fd = net_open(argv[1], argv[2], 0);
    if (c.fd < 0) {
        dprintf(STDERR_FILENO, "Не удалось открыть сеанс %s:%s: %s\n", argv[1], argv[2], strerror(errno));
        return stop ? 128 + stop : 1;
    }
    int ok = cli_run(&c, WATCH ? 'O' : 'A' + c.side);
    close(c.fd);
    if (!c.done && !stop) dprintf(STDERR_FILENO, "Нет подтверждения окончания боя\n");
    return stop ? 128 + stop : !ok;
}
