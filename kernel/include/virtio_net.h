#ifndef VIRTIO_NET_H
#define VIRTIO_NET_H

#include "pci.h"

/*
 * virtio-net through the legacy virtio PCI interface (1af4:1000, what
 * QEMU's "-device virtio-net-pci,disable-modern=on" offers). Each card is
 * registered as the next "ethN". Called after net_init, like e1000_attach.
 */

/* Drives pci if it is a virtio-net. Returns 1 if it was taken, 0 if not. */
int virtio_net_attach(const pci_device_t *pci);

#endif
