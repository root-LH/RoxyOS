#ifndef PCI_H
#define PCI_H

#include "types.h"

#define PCI_MAX_DEVICES 32

/* One function found on the bus (configuration mechanism #1). */
typedef struct
{
    uint8_t bus;
    uint8_t slot;
    uint8_t func;

    uint16_t vendor_id;
    uint16_t device_id;

    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t revision;
    uint8_t header_type;    /* without the multi-function bit */

    uint8_t irq_line;       /* 0xFF = none */
    uint8_t irq_pin;        /* 0 = none, 1~4 = INTA~INTD */

    uint32_t bar[6];        /* raw BARs (header type 0 only) */
} pci_device_t;

/* Scans every bus/slot/function and records what it finds. */
void pci_init(void);

int pci_device_count(void);

/* Device i (0 <= i < pci_device_count()), or 0. */
const pci_device_t *pci_get_device(int i);

/* First device with this class/subclass (0xFF = any subclass), or 0. */
const pci_device_t *pci_find_class(uint8_t class_code, uint8_t subclass);

/* Human-readable class name, e.g. "IDE controller". */
const char *pci_class_name(const pci_device_t *dev);

/* Known vendor names (Intel, QEMU/Bochs, ...), or 0. */
const char *pci_vendor_name(uint16_t vendor_id);

/* First device with this vendor/device ID, or 0. */
const pci_device_t *pci_find_device(uint16_t vendor_id, uint16_t device_id);

/* Command register bits (configuration offset 0x04). */
#define PCI_CMD_IO            0x0001
#define PCI_CMD_MEMORY        0x0002
#define PCI_CMD_BUS_MASTER    0x0004
#define PCI_CMD_INTX_DISABLE  0x0400

/* Sets bits in the command register (e.g. PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER). */
void pci_enable(const pci_device_t *dev, uint16_t bits);
uint16_t pci_command(const pci_device_t *dev);

/* A decoded base address register. */
typedef struct
{
    uint32_t base;          /* physical address or I/O port */
    uint32_t size;          /* bytes (or ports) the device decodes */
    uint8_t is_io;
    uint8_t prefetchable;
    uint8_t is_64bit;       /* uses BAR i+1 for the high half (which must be 0) */
} pci_bar_t;

/*
 * Decodes BAR i of a header type 0 device, probing its size. Returns 0,
 * or -1 if the BAR is unused, out of range, or above 4GB.
 */
int pci_bar(const pci_device_t *dev, int i, pci_bar_t *out);

/* Configuration space access (offset is rounded down to 4 bytes). */
uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset,
                        uint32_t value);

#endif
