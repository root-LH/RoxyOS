#include "../include/e1000.h"
#include "../include/net/netdev.h"
#include "../include/pci.h"
#include "../include/mmio.h"
#include "../include/memory.h"
#include "../include/irq.h"
#include "../include/cpu.h"
#include "../include/string.h"
#include "../include/printk.h"

/* Registers (byte offsets in BAR0) */
#define REG_CTRL    0x0000
#define REG_STATUS  0x0008
#define REG_EERD    0x0014
#define REG_ICR     0x00C0      /* read clears */
#define REG_IMS     0x00D0
#define REG_IMC     0x00D8
#define REG_RCTL    0x0100
#define REG_TCTL    0x0400
#define REG_TIPG    0x0410
#define REG_RDBAL   0x2800
#define REG_RDBAH   0x2804
#define REG_RDLEN   0x2808
#define REG_RDH     0x2810
#define REG_RDT     0x2818
#define REG_RDTR    0x2820
#define REG_TDBAL   0x3800
#define REG_TDBAH   0x3804
#define REG_TDLEN   0x3808
#define REG_TDH     0x3810
#define REG_TDT     0x3818
#define REG_MTA     0x5200      /* multicast table, 128 dwords */
#define REG_RAL0    0x5400
#define REG_RAH0    0x5404

#define CTRL_ASDE     (1u << 5)     /* auto speed detection */
#define CTRL_SLU      (1u << 6)     /* set link up */
#define CTRL_LRST     (1u << 3)
#define CTRL_ILOS     (1u << 7)
#define CTRL_RST      (1u << 26)
#define CTRL_VME      (1u << 30)
#define CTRL_PHY_RST  (1u << 31)

#define STATUS_LU     (1u << 1)
#define STATUS_SPEED(s) (((s) >> 6) & 3)

#define EERD_START    (1u << 0)
#define EERD_DONE     (1u << 4)

#define ICR_TXDW      (1u << 0)
#define ICR_LSC       (1u << 2)
#define ICR_RXDMT0    (1u << 4)
#define ICR_RXO       (1u << 6)
#define ICR_RXT0      (1u << 7)

#define RCTL_EN       (1u << 1)
#define RCTL_BAM      (1u << 15)    /* accept broadcast */
#define RCTL_SECRC    (1u << 26)    /* strip the CRC */
/* BSIZE = 00, BSEX = 0: 2048-byte receive buffers */

#define TCTL_EN       (1u << 1)
#define TCTL_PSP      (1u << 3)     /* pad short frames to 64 bytes */
#define TCTL_CT(x)    ((uint32_t)(x) << 4)
#define TCTL_COLD(x)  ((uint32_t)(x) << 12)

/* IPGT 10, IPGR1 8, IPGR2 6: the manual's values for copper */
#define TIPG_DEFAULT  (10u | (8u << 10) | (6u << 20))

#define RAH_AV        (1u << 31)

/* Descriptor status / command bits */
#define DESC_DD       0x01          /* status: descriptor done */
#define RX_EOP        0x02          /* status: last descriptor of a frame */
#define TX_CMD_EOP    0x01
#define TX_CMD_IFCS   0x02          /* insert the CRC */
#define TX_CMD_RS     0x08          /* report status (sets DD) */

#define RX_DESCS      64
#define TX_DESCS      64
#define BUF_SIZE      2048

typedef struct
{
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} __attribute__((packed)) rx_desc_t;

typedef struct
{
    uint64_t addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} __attribute__((packed)) tx_desc_t;

typedef struct
{
    const pci_device_t *pci;
    volatile void *regs;

    volatile rx_desc_t *rx;
    volatile tx_desc_t *tx;
    uint8_t *rx_buf;            /* RX_DESCS * BUF_SIZE */
    uint8_t *tx_buf;            /* TX_DESCS * BUF_SIZE */

    uint32_t rx_next;           /* next descriptor the card fills */
    uint32_t tx_tail;           /* next descriptor we fill */

    netdev_t dev;
} e1000_t;

#define E1000_MAX 4                 /* cards driven at once (eth0, eth1, ...) */

static e1000_t nics[E1000_MAX];
static int nic_count;

static uint32_t rd(e1000_t *nic, uint32_t reg)
{
    return mmio_read32(nic->regs, reg);
}

static void wr(e1000_t *nic, uint32_t reg, uint32_t value)
{
    mmio_write32(nic->regs, reg, value);
}

static int eeprom_read(e1000_t *nic, uint8_t addr, uint16_t *out)
{
    wr(nic, REG_EERD, ((uint32_t)addr << 8) | EERD_START);

    for (int i = 0; i < 100000; i++)
    {
        uint32_t v = rd(nic, REG_EERD);

        if (v & EERD_DONE)
        {
            *out = (uint16_t)(v >> 16);
            return 0;
        }
    }

    return -1;
}

static int read_mac(e1000_t *nic, uint8_t mac[6])
{
    uint32_t rah = rd(nic, REG_RAH0);

    if (rah & RAH_AV)
    {
        uint32_t ral = rd(nic, REG_RAL0);

        for (int i = 0; i < 4; i++)
            mac[i] = (uint8_t)(ral >> (i * 8));

        mac[4] = (uint8_t)rah;
        mac[5] = (uint8_t)(rah >> 8);
        return 0;
    }

    /* Words 0~2 of the EEPROM, little-endian. */
    for (int i = 0; i < 3; i++)
    {
        uint16_t w;

        if (eeprom_read(nic, (uint8_t)i, &w) != 0)
            return -1;

        mac[i * 2] = (uint8_t)w;
        mac[i * 2 + 1] = (uint8_t)(w >> 8);
    }

    return 0;
}

static void update_link(e1000_t *nic)
{
    static const uint32_t speeds[4] = { 10, 100, 1000, 1000 };
    uint32_t status = rd(nic, REG_STATUS);

    if (status & STATUS_LU)
    {
        nic->dev.flags |= NETDEV_RUNNING;
        nic->dev.speed = speeds[STATUS_SPEED(status)];
    }
    else
    {
        nic->dev.flags &= ~NETDEV_RUNNING;
        nic->dev.speed = 0;
    }
}

/* Takes every finished receive descriptor and gives it back to the card. */
static void receive(e1000_t *nic)
{
    for (;;)
    {
        uint32_t i = nic->rx_next;
        volatile rx_desc_t *d = &nic->rx[i];

        if (!(d->status & DESC_DD))
            break;

        uint16_t len = d->length;

        /* Frames never span buffers (2KB > 1518), so a frame without EOP is bad. */
        if (d->errors || !(d->status & RX_EOP) || len == 0 || len > BUF_SIZE)
        {
            nic->dev.stats.rx_errors++;
        }
        else
        {
            netbuf_t *nb = netbuf_alloc();

            if (nb && netbuf_put(nb, len))
            {
                memcpy(nb->data, nic->rx_buf + i * BUF_SIZE, len);
                netdev_receive(&nic->dev, nb);
            }
            else
            {
                nic->dev.stats.rx_dropped++;
                netbuf_free(nb);
            }
        }

        d->status = 0;
        nic->rx_next = (i + 1) % RX_DESCS;

        /* RDT = the last descriptor the card may fill. */
        wr(nic, REG_RDT, i);
    }
}

static void e1000_irq(void *ctx)
{
    e1000_t *nic = ctx;
    uint32_t icr = rd(nic, REG_ICR);

    /* Shared line: nothing set means it was another device. */
    if (!icr)
        return;

    if (icr & ICR_LSC)
    {
        update_link(nic);
        klog("[e1000] %s: link %s\n", nic->dev.name,
             (nic->dev.flags & NETDEV_RUNNING) ? "up" : "down");
    }

    if (icr & ICR_RXO)
        nic->dev.stats.rx_dropped++;

    if (icr & (ICR_RXT0 | ICR_RXDMT0 | ICR_RXO))
        receive(nic);
}

static int e1000_transmit(netdev_t *dev, netbuf_t *nb)
{
    e1000_t *nic = dev->priv;

    if (nb->len > BUF_SIZE)
    {
        netbuf_free(nb);
        return -1;
    }

    uint32_t flags = irq_save();
    uint32_t i = nic->tx_tail;
    volatile tx_desc_t *d = &nic->tx[i];

    /* Still owned by the card: the ring is full. */
    if (!(d->status & DESC_DD))
    {
        irq_restore(flags);
        netbuf_free(nb);
        return -1;
    }

    memcpy(nic->tx_buf + i * BUF_SIZE, nb->data, nb->len);

    d->length = (uint16_t)nb->len;
    d->cso = 0;
    d->cmd = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    d->status = 0;
    d->css = 0;
    d->special = 0;

    nic->tx_tail = (i + 1) % TX_DESCS;
    wr(nic, REG_TDT, nic->tx_tail);

    irq_restore(flags);

    netbuf_free(nb);
    return 0;
}

static int setup_rings(e1000_t *nic)
{
    uint32_t rx_ring_phys, tx_ring_phys, rx_buf_phys, tx_buf_phys;

    nic->rx = dma_alloc(RX_DESCS * sizeof(rx_desc_t), &rx_ring_phys);
    nic->tx = dma_alloc(TX_DESCS * sizeof(tx_desc_t), &tx_ring_phys);
    nic->rx_buf = dma_alloc(RX_DESCS * BUF_SIZE, &rx_buf_phys);
    nic->tx_buf = dma_alloc(TX_DESCS * BUF_SIZE, &tx_buf_phys);

    if (!nic->rx || !nic->tx || !nic->rx_buf || !nic->tx_buf)
        return -1;

    for (uint32_t i = 0; i < RX_DESCS; i++)
        nic->rx[i].addr = rx_buf_phys + i * BUF_SIZE;

    /* Every transmit descriptor starts out free (DD set). */
    for (uint32_t i = 0; i < TX_DESCS; i++)
    {
        nic->tx[i].addr = tx_buf_phys + i * BUF_SIZE;
        nic->tx[i].status = DESC_DD;
    }

    wr(nic, REG_RDBAL, rx_ring_phys);
    wr(nic, REG_RDBAH, 0);
    wr(nic, REG_RDLEN, RX_DESCS * sizeof(rx_desc_t));
    wr(nic, REG_RDH, 0);
    wr(nic, REG_RDT, RX_DESCS - 1);
    wr(nic, REG_RDTR, 0);
    nic->rx_next = 0;

    wr(nic, REG_TDBAL, tx_ring_phys);
    wr(nic, REG_TDBAH, 0);
    wr(nic, REG_TDLEN, TX_DESCS * sizeof(tx_desc_t));
    wr(nic, REG_TDH, 0);
    wr(nic, REG_TDT, 0);
    nic->tx_tail = 0;

    wr(nic, REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    wr(nic, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT(0x10) | TCTL_COLD(0x40));
    wr(nic, REG_TIPG, TIPG_DEFAULT);

    return 0;
}

/* Brings up one card. Returns 0, or -1 if it cannot be used. */
static int e1000_probe(e1000_t *nic, const pci_device_t *pci)
{
    pci_bar_t bar;

    if (pci_bar(pci, 0, &bar) != 0 || bar.is_io)
    {
        klog("[e1000] BAR0 is not a memory BAR\n");
        return -1;
    }

    if (pci->irq_line == 0 || pci->irq_line >= 16)
    {
        klog("[e1000] no usable IRQ line (%u)\n", pci->irq_line);
        return -1;
    }

    nic->pci = pci;
    nic->regs = ioremap(bar.base, bar.size);

    if (!nic->regs)
        return -1;

    pci_enable(pci, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);

    /* Quiet the card, reset it, quiet it again (reset re-enables nothing, but be sure). */
    wr(nic, REG_IMC, 0xFFFFFFFF);
    wr(nic, REG_CTRL, rd(nic, REG_CTRL) | CTRL_RST);

    for (int i = 0; i < 100000 && (rd(nic, REG_CTRL) & CTRL_RST); i++)
        ;

    wr(nic, REG_IMC, 0xFFFFFFFF);
    rd(nic, REG_ICR);

    uint32_t ctrl = rd(nic, REG_CTRL);
    ctrl &= ~(CTRL_LRST | CTRL_ILOS | CTRL_VME | CTRL_PHY_RST);
    ctrl |= CTRL_SLU | CTRL_ASDE;
    wr(nic, REG_CTRL, ctrl);

    netdev_t *dev = &nic->dev;

    if (read_mac(nic, dev->mac) != 0)
    {
        klog("[e1000] cannot read the MAC address\n");
        return -1;
    }

    /* Receive our own address (and broadcast); no multicast for now. */
    wr(nic, REG_RAL0, dev->mac[0] | (dev->mac[1] << 8) | (dev->mac[2] << 16) |
                      ((uint32_t)dev->mac[3] << 24));
    wr(nic, REG_RAH0, dev->mac[4] | (dev->mac[5] << 8) | RAH_AV);

    for (int i = 0; i < 128; i++)
        wr(nic, REG_MTA + i * 4, 0);

    if (setup_rings(nic) != 0)
    {
        klog("[e1000] out of memory for the rings\n");
        return -1;
    }

    netdev_ethernet_name(dev->name);
    strcpy(dev->driver, "e1000");
    dev->type = NETDEV_ETHERNET;
    dev->flags = NETDEV_UP;
    dev->mtu = 1500;
    dev->hard_header_len = 14;
    dev->transmit = e1000_transmit;
    dev->priv = nic;

    update_link(nic);

    if (netdev_register(dev) < 0)
        return -1;

    irq_register(pci->irq_line, e1000_irq, nic);
    wr(nic, REG_IMS, ICR_LSC | ICR_RXT0 | ICR_RXDMT0 | ICR_RXO);

    klog("[e1000] %s: %02x:%02x.%u BAR0 %p IRQ %u, link %s %u Mb/s\n", dev->name,
         pci->bus, pci->slot, pci->func, (void *)(uintptr_t)bar.base, pci->irq_line,
         (dev->flags & NETDEV_RUNNING) ? "up" : "down", dev->speed);

    return 0;
}

int e1000_attach(const pci_device_t *pci)
{
    if (pci->vendor_id != 0x8086 || (pci->device_id != 0x100E && pci->device_id != 0x100F))
        return 0;

    if (nic_count == E1000_MAX)
    {
        klog("[e1000] more than %d cards, %02x:%02x.%u ignored\n", E1000_MAX,
             pci->bus, pci->slot, pci->func);
        return 0;
    }

    if (e1000_probe(&nics[nic_count], pci) != 0)
        return 0;

    nic_count++;
    return 1;
}
