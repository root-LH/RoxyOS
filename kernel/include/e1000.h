#ifndef E1000_H
#define E1000_H

#include "pci.h"

/*
 * Intel 8254x (e1000) Ethernet: 82540EM (QEMU's default NIC, also
 * VirtualBox's) and 82545EM. Each card is registered as the next "ethN".
 * Called after net_init (the receive path needs netd).
 */

/* Drives pci if it is an e1000. Returns 1 if it was taken, 0 if not ours or unusable. */
int e1000_attach(const pci_device_t *pci);

#endif
