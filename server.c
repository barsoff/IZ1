#include "net.h"
#include "output.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { PEERS = 32, OBS_MAX = PEERS - 3, WAIT = -1, OBS = 2, TX_N = 2 * (HDR + MSG_N), END_N = 1024 };

typedef struct {
    struct sockaddr_in addr;
    uint32_t id, seq;
    int role, job, close;
    long long due, seen, retry;
    size_t part, left, sent, txn;
    unsigned char tx[TX_N];
} Peer;

typedef struct {
    Peer peer[PEERS];
    Battle *b;
    Plan plan[MAX_TANKS];
    unsigned char job[JOB_N];
    unsigned char view[MSG_N];
    size_t jn, vn;
    int fd, out, active, ready[2], workers[2], end;
    struct { uint32_t id; long long due; } old[PEERS * 2];
    unsigned tail;
} Srv;

static void obs_send(Srv *s, unsigned type, const void *buf, size_t n);

static void side_status(Srv *s, int side, const char *state) {
    char msg[128];
    int n = snprintf(msg, sizeof(msg), "Сторона %c %s\n", 'A' + side, state);
    dprintf(STDOUT_FILENO, "%s", msg);
    obs_send(s, INFO, msg, (size_t) n);
}

static void drop(Srv *s, int i) {
    Peer *p = &s->peer[i];
    if (p->role == 0 || p->role == 1) {
        s->workers[p->role] = -1;
        s->ready[p->role] = 0;
        if (!s->end) side_status(s, p->role, "отключилась");
    }
    unsigned j = s->tail++ % (PEERS * 2);
    s->old[j].id = p->id;
    s->old[j].due = ms() + LEASE;
    p->id = 0;
}

/* Очередь хранит сообщения до подтверждения доставки */
static int queue(Peer *p, unsigned type, const void *buf, size_t n) {
    size_t cap = sizeof(p->tx) - (type == END || type == ERR ? 0 : END_N);
    if (p->sent == p->txn) p->sent = p->txn = 0;
    if (p->txn + HDR + n > cap && p->sent) {
        memmove(p->tx, p->tx + p->sent, p->txn - p->sent);
        p->txn -= p->sent;
        p->sent = 0;
    }
    if (p->txn + HDR + n > cap) return 0;
    net_put(p->tx + p->txn, type);
    net_put(p->tx + p->txn + 4, (uint32_t) n);
    memcpy(p->tx + p->txn + HDR, buf, n);
    p->txn += HDR + n;
    return 1;
}

static void reject(Peer *p, const char *msg) {
    p->close = 1;
    p->due = ms() + 1000;
    queue(p, ERR, msg, strlen(msg));
}

static void job_send(Srv *s, int i) {
    Peer *p = &s->peer[i];
    if (!queue(p, JOB, s->job, s->jn)) {
        drop(s, i);
        return;
    }
    p->job = 1;
    p->due = ms() + LEASE;
}

static void join(Srv *s, int i, unsigned char ch) {
    Peer *p = &s->peer[i];
    int role = ch == 'O' ? OBS : (int) ch - 'A';
    if (ch != 'A' && ch != 'B' && ch != 'O') {
        reject(p, "Неизвестная роль\n");
        return;
    }
    if (role != OBS && s->workers[role] >= 0) {
        reject(p, "Сторона уже подключена\n");
        return;
    }
    if (role == OBS) {
        int cnt = 0;
        for (int j = 0; j < PEERS; ++j) cnt += s->peer[j].id && s->peer[j].role == OBS;
        if (cnt >= OBS_MAX) {
            reject(p, "Достигнут предел подключений наблюдателей\n");
            return;
        }
    }
    p->role = role;
    if (role == OBS) {
        if (!queue(p, VIEW, s->view, s->vn)) drop(s, i);
    } else {
        s->workers[role] = i;
        side_status(s, role, "подключилась");
        if (s->active) job_send(s, i);
    }
}

static void peer_plan(Srv *s, int i, const Pkt *pk) {
    Peer *p = &s->peer[i];
    if (p->role < 0 || p->role == OBS || pk->n < 8) return;
    unsigned long long step = (unsigned long long) net_get(pk->buf) << 32 | net_get(pk->buf + 4);
    if (step <= s->b->step || (!p->job && step == s->b->step + 1 && s->ready[p->role])) {
        pkt_send(s->fd, &p->addr, p->id, GOT, 0, pk->buf, 8);
        return;
    }
    if (!p->job || step != s->b->step + 1) return;
    if (!plan_read(pk->buf, pk->n, s->b, p->role, s->plan)) {
        reject(p, "Некорректный план\n");
        return;
    }
    pkt_send(s->fd, &p->addr, p->id, GOT, 0, pk->buf, 8);
    s->ready[p->role] = 1;
    p->job = 0;
    p->due = 0;
    dprintf(STDOUT_FILENO, "Такт %llu: получен план стороны %c\n",
            step, 'A' + p->role);
}

static int peer_find(Srv *s, const struct sockaddr_in *addr, uint32_t id) {
    for (int i = 0; i < PEERS; ++i) {
        Peer *p = &s->peer[i];
        if (p->id == id && p->addr.sin_port == addr->sin_port
            && p->addr.sin_addr.s_addr == addr->sin_addr.s_addr) return i;
    }
    return -1;
}

static int peer_add(Srv *s, const struct sockaddr_in *addr, const Pkt *pk, long long now) {
    for (unsigned j = 0; j < PEERS * 2; ++j) {
        if (s->old[j].id == pk->id && s->old[j].due > now) return -1;
    }
    for (int i = 0; i < PEERS; ++i) {
        Peer *p = &s->peer[i];
        if (p->id) continue;
        p->addr = *addr;
        p->id = pk->id;
        p->seq = 1;
        p->role = WAIT;
        p->job = p->close = 0;
        p->due = p->retry = 0;
        p->seen = now;
        p->part = p->left = p->sent = p->txn = 0;
        join(s, i, pk->buf[0]);
        return p->id ? i : -1;
    }
    return -1;
}

static void peer_read(Srv *s, long long now) {
    struct sockaddr_in addr;
    Pkt pk;
    if (!pkt_read(s->fd, &addr, &pk)) return;
    int i = peer_find(s, &addr, pk.id);
    if (i < 0 && !s->end && pk.kind == JOIN && pk.n == 1) i = peer_add(s, &addr, &pk, now);
    if (i < 0) return;
    Peer *p = &s->peer[i];
    p->seen = now;
    if (pk.kind == ACK && !pk.n && p->part && pk.seq == p->seq) {
        p->sent += p->part;
        p->left -= p->part;
        p->part = 0;
        p->retry = 0;
        ++p->seq;
        if (p->close && p->sent == p->txn) {
            for (int j = 0; j < 3; ++j) pkt_send(s->fd, &p->addr, p->id, CLOSED, pk.seq, NULL, 0);
            drop(s, i);
        }
    } else if (pk.kind == LEAVE && !pk.n) {
        drop(s, i);
    } else if (pk.kind == PING || pk.kind == JOIN) {
        pkt_send(s->fd, &p->addr, p->id, PONG, 0, NULL, 0);
    } else if (!s->end && !p->close && pk.kind == REPLY && pk.n <= PLAN_N) {
        peer_plan(s, i, &pk);
    }
}

static void peer_send(Srv *s, Peer *p, long long now) {
    if (p->sent == p->txn || now < p->retry) return;
    if (!p->part) {
        if (!p->left) p->left = HDR + net_get(p->tx + p->sent + 4);
        p->part = p->left < PART_N ? p->left : PART_N;
    }
    pkt_send(s->fd, &p->addr, p->id, DATA, p->seq, p->tx + p->sent, p->part);
    p->retry = now + RETRY;
}

static int net_poll(Srv *s, int wait) {
    long long now = ms();
    for (int i = 0; i < PEERS; ++i) {
        Peer *p = &s->peer[i];
        if (!p->id) continue;
        if ((p->close && p->sent == p->txn) || (p->due && now >= p->due)
            || now - p->seen >= LEASE) {
            drop(s, i);
            continue;
        }
        peer_send(s, p, now);
        if (p->sent != p->txn && p->retry - now < wait) wait = (int) (p->retry - now);
    }
    struct pollfd fd = {.fd = s->fd, .events = POLLIN};
    if (poll(&fd, 1, wait) < 0) return errno == EINTR;
    if (fd.revents & (POLLHUP | POLLNVAL)) return 0;
    if (fd.revents & POLLERR) {
        int err;
        socklen_t len = sizeof(err);
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) return 0;
    }
    if (fd.revents & POLLIN) peer_read(s, ms());
    return 1;
}

/* Повторно используем вывод модели для сводного потока наблюдателей */
static int view_reset(int fd) {
    return ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0;
}

static int view_read(Srv *s, size_t *n) {
    off_t len = lseek(s->out, 0, SEEK_CUR);
    if (len < 0 || len > MSG_N) return 0;
    size_t pos = 0;
    while (pos < (size_t) len) {
        ssize_t k = pread(s->out, s->view + pos, (size_t) len - pos, (off_t) pos);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        pos += (size_t) k;
    }
    *n = pos;
    return 1;
}

static void obs_send(Srv *s, unsigned type, const void *buf, size_t n) {
    for (int i = 0; i < PEERS; ++i) {
        Peer *p = &s->peer[i];
        if (p->id && p->role == OBS && !p->close && !queue(p, type, buf, n)) drop(s, i);
    }
}

static int view_field(Srv *s) {
    if (!view_reset(s->out)) return 0;
    out_field_fd(s->out, s->b);
    return view_read(s, &s->vn);
}

static void tick_start(Srv *s) {
    s->active = 1;
    s->jn = job_pack(s->job, s->b, s->b->step + 1);
    for (int side = 0; side < 2; ++side) job_send(s, s->workers[side]);
}

static int tick_done(Srv *s, const Cfg *cfg) {
    ++s->b->step;
    s->active = s->ready[0] = s->ready[1] = 0;
    if (!view_reset(s->out)) return 0;
    battle_step_fd(s->out, s->b, cfg, s->plan);
    if (!battle_valid(s->b)) return 0;
    out_field_fd(s->out, s->b);
    size_t n;
    if (!view_read(s, &n)) return 0;
    obs_send(s, VIEW, s->view, n);
    for (int side = 0; side < 2; ++side) {
        int i = s->workers[side];
        char msg[160];
        int len = snprintf(msg, sizeof(msg), "Такт %llu: план %c применён, в строю %d\n",
                           s->b->step, 'A' + side, alive(s->b, side));
        if (i >= 0 && !queue(&s->peer[i], INFO, msg, (size_t) len)) drop(s, i);
    }
    return view_field(s);
}

static void finish(Srv *s, End end) {
    size_t n = 0;
    int ok = view_reset(s->out) && out_stats(s->out, s->b, end) && view_read(s, &n) && n <= END_N - HDR;
    char msg[160];
    size_t len = (size_t) snprintf(msg, sizeof(msg), "Бой завершён: %s\n", out_end(end));
    unsigned type = end == FAIL ? ERR : END;
    s->end = 1;
    long long due = ms() + LEASE;
    for (int i = 0; i < PEERS; ++i) {
        Peer *p = &s->peer[i];
        if (!p->id) continue;
        if (!p->close) {
            if (p->role == OBS && ok) queue(p, type, s->view, n);
            else queue(p, type, msg, len);
        }
        p->close = 1;
        p->due = due;
    }
    while (ms() < due) {
        int left = 0;
        for (int i = 0; i < PEERS; ++i) left += s->peer[i].id != 0;
        if (!left || !net_poll(s, 50)) break;
    }
    for (int i = 0; i < PEERS; ++i) if (s->peer[i].id != 0) drop(s, i);
}

int net_run(const char *ip, const char *port, Battle *b, const Cfg *cfg, const char *log, const char *src,
            const volatile sig_atomic_t *stop) {
    int fd = net_open(ip, port, 1);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "Не удалось открыть сервер %s:%s: %s\n", ip, port, strerror(errno));
        return 1;
    }
    FILE *out = tmpfile();
    Srv *s = calloc(1, sizeof(*s));
    if (!out || !s) {
        dprintf(STDERR_FILENO, "Не удалось подготовить вывод сервера\n");
        if (out) fclose(out);
        free(s);
        close(fd);
        return 1;
    }
    int logfd = out_open(log, src);
    if (logfd < 0) {
        fclose(out);
        free(s);
        close(fd);
        return 1;
    }
    s->fd = fd;
    s->out = fileno(out);
    s->b = b;
    s->workers[0] = s->workers[1] = -1;
    dprintf(STDOUT_FILENO, "Сервер готов на %s:%s, ожидает стороны A и B\n", ip, port);
    End end = view_field(s) ? battle_end(b, cfg) : FAIL;
    long long next = ms() + cfg->delay;
    while (end == RUN && !*stop) {
        int both = s->workers[0] >= 0 && s->workers[1] >= 0;
        int wait = 1000;
        if (both && !s->active) {
            long long left = next - ms();
            wait = left <= 0 ? 0 : left < wait ? (int) left : wait;
        }
        if (!net_poll(s, wait)) {
            end = FAIL;
            break;
        }
        if (*stop) break;
        if (s->ready[0] && s->ready[1]) {
            end = tick_done(s, cfg) ? battle_end(b, cfg) : FAIL;
            next = ms() + cfg->delay;
        } else if (!s->active && s->workers[0] >= 0 && s->workers[1] >= 0 && ms() >= next) {
            tick_start(s);
        }
    }
    if (*stop && end == RUN) end = STOP;
    finish(s, end);
    close(fd);
    int ok = out_stats(logfd, b, end);
    if (close(logfd) < 0) ok = 0;
    fclose(out);
    free(s);
    if (!ok || end == FAIL) return 1;
    return *stop ? 128 + *stop : 0;
}
