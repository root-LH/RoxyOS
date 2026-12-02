#ifndef E1000_H
#define E1000_H

/*
 * Intel 8254x (e1000) Ethernet: 82540EM (QEMU's default NIC, also
 * VirtualBox's) and 82545EM. Registers "eth0" if one is found.
 * Call after net_init (the receive path needs netd).
 */
void e1000_init(void);

#endif
