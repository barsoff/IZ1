#ifndef NET_H
#define NET_H

#include <netinet/in.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include "battle.h"

/* Заголовок сообщения содержит тип и длину тела */
enum { HELLO = 1, JOB, PLANS, VIEW, INFO, END, ERR };
enum { HDR = 8, PLAN_N = 8 + 12 * MAX_TANKS, JOB_N = 28 + MAX_W * MAX_H + 24 * MAX_TANKS };
enum { MSG_N = 128 * 1024 };
enum { JOIN = 1, DATA, ACK, PING, PONG, LEAVE, REPLY, GOT, CLOSED };
enum { PK_HDR = 16, PK_N = 1200, PART_N = PK_N - PK_HDR };
enum { RETRY = 100, BEAT = 500, LEASE = 5000 };

typedef struct {
    uint32_t id, seq, kind;
    size_t n;
    unsigned char buf[PART_N];
} Pkt;

void net_put(unsigned char *buf, uint32_t val);
uint32_t net_get(const unsigned char *buf);
long long ms(void);
int net_open(const char *ip, const char *port, int server);
void pkt_send(int fd, const struct sockaddr_in *addr, uint32_t id, unsigned kind,
              uint32_t seq, const void *buf, size_t n);
int pkt_read(int fd, struct sockaddr_in *addr, Pkt *pk);
size_t job_pack(unsigned char *buf, const Battle *b, unsigned long long step);
int job_read(const unsigned char *buf, size_t n, Battle *b);
size_t plan_pack(unsigned char *buf, const Battle *b, int side, const Plan plan[]);
int plan_read(const unsigned char *buf, size_t n, const Battle *b, int side, Plan plan[]);
int net_run(const char *ip, const char *port, Battle *b, const Cfg *cfg, const char *log, const char *src,
            const volatile sig_atomic_t *stop);

#endif
