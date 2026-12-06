#ifndef _ROXY_H
#define _ROXY_H

#include "abi.h"    /* struct procinfo, meminfo, statfs, pciinfo, netinfo, arpinfo, netconfig, sockinfo, REBOOT_* */

/* RoxyOS system information calls (user/lib/syscall.S). -1 = failure. */

/* Process table slot: 1 filled in, 0 if the slot is free, -1 past the last slot. */
int procinfo(int slot, struct procinfo *out);

int meminfo(struct meminfo *out);

/* Usage of the file system that holds path. */
int statfs(const char *path, struct statfs *out);

/* PCI function index (0, 1, ...): 0, or -1 past the last one. */
int pciinfo(int index, struct pciinfo *out);

/* Network interface index (0, 1, ...): 0, or -1 past the last one (ENODEV). */
int netinfo(int index, struct netinfo *out);

/* ARP cache slot: 1 filled in, 0 if the slot is free, -1 past the last slot. */
int arpinfo(int slot, struct arpinfo *out);

/* Changes what config->set names on interface ifname (address, netmask, gateway, up/down). */
int netconfig(const char *ifname, const struct netconfig *config);

/* Socket or TCP connection index (0, 1, ...): 0, or -1 past the last one (ENOENT). */
int sockinfo(int index, struct sockinfo *out);

/* REBOOT_RESTART or REBOOT_POWEROFF. Returns only on failure. */
int reboot(int how);

#endif
