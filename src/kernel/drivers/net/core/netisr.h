#ifndef NET_CORE_NETISR_H
#define NET_CORE_NETISR_H

#include <os/stdint.h>

enum netisr_proto {
    NETISR_IP = 1,
    NETISR_IPV6,
    NETISR_ARP,
    NETISR_ETHER,
    NETISR_TCP4,
    NETISR_MAX,
};

struct netbuf;
struct netif;

typedef void (*netisr_handler_t)(struct netbuf* nb);
typedef unsigned (*netisr_poller_t)(unsigned budget, bool arm);
typedef bool (*netisr_poke_t)();

void netisr_initialize();
int netisr_register(enum netisr_proto proto, netisr_handler_t handler, uint32_t queue_len);
int netisr_register_mpsafe(enum netisr_proto proto, netisr_handler_t handler, uint32_t queue_len);
void netisr_unregister(enum netisr_proto proto);

int netisr_dispatch(enum netisr_proto proto, struct netbuf* nb);

int netisr_queue(enum netisr_proto proto, struct netbuf* nb);
int netisr_queue_flow(enum netisr_proto proto, struct netbuf* nb, uint32_t hash);

void netisr_poll();
void netisr_softintr();
void netisr_start();
bool netisr_owns_cpu(int cpu);
void netisr_poll_forever();
int netisr_register_poller(netisr_poller_t poller);
int netisr_register_poke(netisr_poke_t poke);
bool netisr_halt_poll();
void netisr_rx_schedule();
bool netisr_wanted();
void netisr_unregister_poller(netisr_poller_t poller);
bool netisr_pending();

bool netisr_poll_pending();
void netisr_purge(struct netif* nif);

#endif //NET_CORE_NETISR_H
