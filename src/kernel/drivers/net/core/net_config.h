#ifndef NET_CORE_NET_CONFIG_H
#define NET_CORE_NET_CONFIG_H

#include <os/stdbool.h>

static inline bool net_offload()
{
#ifdef HERMES_NET_NO_OFFLOAD
    return false;
#else
    return true;
#endif
}

static inline bool net_tx_batching()
{
#ifdef HERMES_NET_NO_TX_BATCH
    return false;
#else
    return true;
#endif
}

static inline bool net_giant_lock()
{
#ifdef HERMES_NET_GIANT
    return true;
#else
    return false;
#endif
}

#endif //NET_CORE_NET_CONFIG_H
