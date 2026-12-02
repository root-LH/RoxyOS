#include "../include/net/netdev.h"

/*
 * "lo": what is sent comes straight back in. There is no link header;
 * the sender sets nb->protocol to say what the payload is.
 */
static int loopback_transmit(netdev_t *dev, netbuf_t *nb)
{
    netdev_receive(dev, nb);
    return 0;
}

static netdev_t loopback =
{
    .name = "lo",
    .type = NETDEV_LOOPBACK,
    .flags = NETDEV_UP | NETDEV_RUNNING,
    .mtu = 1500,
    .hard_header_len = 0,
    .driver = "loopback",
    .transmit = loopback_transmit,
};

netdev_t *loopback_init(void)
{
    netdev_register(&loopback);
    return &loopback;
}
