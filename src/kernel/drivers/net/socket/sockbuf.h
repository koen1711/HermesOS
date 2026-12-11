#ifndef NET_SOCKET_SOCKBUF_H
#define NET_SOCKET_SOCKBUF_H

#include <os/stdint.h>
#include <os/stddef.h>
#include <os/stdbool.h>
#include <utils/sync/spinlock.h>
#include <drivers/net/socket/sockaddr.h>

#define SOCKBUF_DEFAULT_SIZE (64 * 1024)

enum sockbuf_flags
{
    SB_WAIT = 0x01,
    SB_NOINTR = 0x02,
    SB_CANTMORE = 0x04,
    SB_AUTOSIZE = 0x08
};

#define NETBUF_SOCKADDR 0x0100

struct netbuf;

#if defined(HERMES_TCP_TX_ZEROCOPY) || defined(HERMES_TCP_AUTOTUNE)
#define HERMES_SOCKBUF_CURSOR
#endif

struct sockbuf {
    struct netbuf* head;
    struct netbuf* tail;
    struct netbuf* last;
    size_t cc;
    size_t hiwat;
    size_t lowat;
    uint32_t flags;
    spinlock_t lock;
#ifdef HERMES_SOCKBUF_CURSOR
    struct netbuf* cur;
    size_t cur_off;
#endif
};

void sockbuf_init(struct sockbuf* sb, size_t hiwat);
void sockbuf_release(struct sockbuf* sb);

void sockbuf_append(struct sockbuf* sb, struct netbuf* nb);

bool sockbuf_append_addr(struct sockbuf* sb, const struct sockaddr* from, socklen_t from_len, struct netbuf* nb);

void sockbuf_drop(struct sockbuf* sb, size_t len);
void sockbuf_drop_record(struct sockbuf* sb);
size_t sockbuf_space(const struct sockbuf* sb);
bool sockbuf_writable(const struct sockbuf* sb);

size_t sockbuf_copy(const struct sockbuf* sb, size_t offset, size_t len, void* out);
#ifdef HERMES_TCP_TX_ZEROCOPY
struct netbuf* sockbuf_ref_range(struct sockbuf* sb, size_t offset, size_t len, uint32_t max_frags);
#endif

int sockbuf_wait(struct sockbuf* sb);
int sockbuf_timedwait(struct sockbuf* sb, uint64_t timeout);
void sockbuf_wakeup(struct sockbuf* sb);

#endif //NET_SOCKET_SOCKBUF_H
