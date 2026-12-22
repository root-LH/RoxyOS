#include "../include/virtio_net.h"
#include "../include/net/netdev.h"
#include "../include/pci.h"
#include "../include/io.h"
#include "../include/memory.h"
#include "../include/irq.h"
#include "../include/cpu.h"
#include "../include/string.h"
#include "../include/printk.h"

/*
 * Legacy ("virtio 0.9.5") PCI transport: registers in I/O BAR0, one
 * virtqueue per direction, rings in one physically contiguous block whose
 * page number is written to QUEUE_PFN.
 */

/* Registers (I/O port offsets in BAR0) */
#define VIRTIO_HOST_FEATURES   0x00
#define VIRTIO_GUEST_FEATURES  0x04
#define VIRTIO_QUEUE_PFN       0x08
#define VIRTIO_QUEUE_NUM       0x0C
#define VIRTIO_QUEUE_SEL       0x0E
#define VIRTIO_QUEUE_NOTIFY    0x10
#define VIRTIO_STATUS          0x12
#define VIRTIO_ISR             0x13     /* read clears */
#define VIRTIO_NET_MAC         0x14     /* device config, without MSI-X */
#define VIRTIO_NET_STATUS      0x1A

/* Device status */
#define STATUS_ACKNOWLEDGE     0x01
#define STATUS_DRIVER          0x02
#define STATUS_DRIVER_OK       0x04
#define STATUS_FAILED          0x80

/* Feature bits */
#define NET_F_MAC              (1u << 5)
#define NET_F_STATUS           (1u << 16)
#define NET_S_LINK_UP          1

/* ISR bits */
#define ISR_QUEUE              0x01
#define ISR_CONFIG             0x02

/* Descriptor flags */
#define DESC_NEXT              1
#define DESC_WRITE             2        /* the device writes the buffer */

#define QUEUE_ALIGN            4096
#define RX_QUEUE               0
#define TX_QUEUE               1

/* Buffers each way; each uses two descriptors (header, frame). */
#define SLOTS                  64
#define FRAME_MAX              1514     /* Ethernet header + 1500, no CRC */

typedef struct
{
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vring_desc_t;

typedef struct
{
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vring_used_elem_t;

/* What every packet starts with (no merged buffers, no offloads: all zero). */
typedef struct
{
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
} __attribute__((packed)) net_hdr_t;

#define HDR_LEN ((uint32_t)sizeof(net_hdr_t))

/* One buffer: the header, then the frame. */
#define SLOT_SIZE 2048

typedef struct
{
    uint16_t size;                  /* entries, as the device says */
    volatile vring_desc_t *desc;
    volatile uint16_t *avail;       /* flags, idx, ring[size], used_event */
    volatile uint16_t *used;        /* flags, idx, then vring_used_elem_t[size] */
    uint16_t last_used;             /* next used entry to look at */
    uint8_t *buf;                   /* SLOTS * SLOT_SIZE */
    uint32_t buf_phys;
    uint16_t free_slots;            /* TX: slots not owned by the device */
    uint8_t busy[SLOTS];            /* TX: slot is with the device */
} vqueue_t;

typedef struct
{
    const pci_device_t *pci;
    uint16_t io;
    uint32_t features;
    vqueue_t rx, tx;
    netdev_t dev;
} vnet_t;

#define VNET_MAX 4

static vnet_t vnets[VNET_MAX];
static int vnet_count;

/* Full barrier: ring updates must be visible before the index, the index before the notify. */
static inline void barrier(void)
{
    __sync_synchronize();      /* full barrier (lock or / mfence) */
}

static uint16_t avail_idx(vqueue_t *q)
{
    return q->avail[1];
}

static volatile vring_used_elem_t *used_ring(vqueue_t *q)
{
    return (volatile vring_used_elem_t *)(q->used + 2);
}

static uint16_t used_idx(vqueue_t *q)
{
    return q->used[1];
}

/* Offers descriptor chain `head` to the device. */
static void offer(vqueue_t *q, uint16_t head)
{
    uint16_t idx = avail_idx(q);

    q->avail[2 + idx % q->size] = head;
    barrier();
    q->avail[1] = (uint16_t)(idx + 1);
    barrier();
}

/* Sets up virtqueue `index`. Returns 0, or -1. */
static int setup_queue(vnet_t *v, uint16_t index, vqueue_t *q)
{
    outw(v->io + VIRTIO_QUEUE_SEL, index);

    uint16_t size = inw(v->io + VIRTIO_QUEUE_NUM);

    /* Two descriptors per slot; the size is a power of two in practice. */
    if (size < 2 * SLOTS)
    {
        klog("[virtio-net] queue %u too small (%u)\n", index, size);
        return -1;
    }

    uint32_t desc_bytes = 16u * size;
    uint32_t avail_bytes = 6u + 2u * size;
    uint32_t used_off = (desc_bytes + avail_bytes + QUEUE_ALIGN - 1) & ~(QUEUE_ALIGN - 1);
    uint32_t used_bytes = 6u + 8u * size;
    uint32_t total = used_off + ((used_bytes + QUEUE_ALIGN - 1) & ~(QUEUE_ALIGN - 1));
    uint32_t phys;
    uint8_t *ring = dma_alloc(total, &phys);

    q->buf = dma_alloc(SLOTS * SLOT_SIZE, &q->buf_phys);

    if (!ring || !q->buf)
        return -1;

    q->size = size;
    q->desc = (volatile vring_desc_t *)ring;
    q->avail = (volatile uint16_t *)(ring + desc_bytes);
    q->used = (volatile uint16_t *)(ring + used_off);
    q->last_used = 0;

    /* Slot i: descriptor 2i holds the header, 2i+1 the frame. */
    for (uint16_t i = 0; i < SLOTS; i++)
    {
        uint32_t at = q->buf_phys + i * SLOT_SIZE;
        uint16_t flags = index == RX_QUEUE ? DESC_WRITE : 0;

        q->desc[2 * i].addr = at;
        q->desc[2 * i].len = HDR_LEN;
        q->desc[2 * i].flags = (uint16_t)(flags | DESC_NEXT);
        q->desc[2 * i].next = (uint16_t)(2 * i + 1);
        q->desc[2 * i + 1].addr = at + HDR_LEN;
        q->desc[2 * i + 1].len = FRAME_MAX;
        q->desc[2 * i + 1].flags = flags;
        q->desc[2 * i + 1].next = 0;
    }

    outl(v->io + VIRTIO_QUEUE_PFN, phys / QUEUE_ALIGN);
    return 0;
}

static void update_link(vnet_t *v)
{
    int up = 1;

    if (v->features & NET_F_STATUS)
        up = (inw(v->io + VIRTIO_NET_STATUS) & NET_S_LINK_UP) != 0;

    if (up)
    {
        v->dev.flags |= NETDEV_RUNNING;
        v->dev.speed = 1000;            /* virtio has no speed; say what Linux guests show */
    }
    else
    {
        v->dev.flags &= ~NETDEV_RUNNING;
        v->dev.speed = 0;
    }
}

/* Frames the device filled: to the network stack, buffers back to the device. */
static void receive(vnet_t *v)
{
    vqueue_t *q = &v->rx;
    int gave = 0;

    while (q->last_used != used_idx(q))
    {
        barrier();

        volatile vring_used_elem_t *e = &used_ring(q)[q->last_used % q->size];
        uint16_t head = (uint16_t)e->id;
        uint32_t len = e->len;
        uint16_t slot = head / 2;

        q->last_used++;

        if (slot >= SLOTS || len <= HDR_LEN || len > HDR_LEN + FRAME_MAX)
        {
            v->dev.stats.rx_errors++;
        }
        else
        {
            netbuf_t *nb = netbuf_alloc();
            uint32_t n = len - HDR_LEN;

            if (nb && netbuf_put(nb, n))
            {
                memcpy(nb->data, q->buf + slot * SLOT_SIZE + HDR_LEN, n);
                netdev_receive(&v->dev, nb);
            }
            else
            {
                v->dev.stats.rx_dropped++;
                netbuf_free(nb);
            }
        }

        if (slot < SLOTS)
        {
            offer(q, (uint16_t)(2 * slot));
            gave = 1;
        }
    }

    if (gave)
        outw(v->io + VIRTIO_QUEUE_NOTIFY, RX_QUEUE);
}

/* Takes back the transmit slots the device is done with. Interrupts off. */
static void reclaim_tx(vnet_t *v)
{
    vqueue_t *q = &v->tx;

    while (q->last_used != used_idx(q))
    {
        barrier();

        uint16_t slot = (uint16_t)(used_ring(q)[q->last_used % q->size].id / 2);

        q->last_used++;

        if (slot < SLOTS && q->busy[slot])
        {
            q->busy[slot] = 0;
            q->free_slots++;
        }
    }
}

static void vnet_irq(void *ctx)
{
    vnet_t *v = ctx;
    uint8_t isr = inb(v->io + VIRTIO_ISR);

    /* Shared line: nothing set means it was another device. */
    if (!isr)
        return;

    if (isr & ISR_CONFIG)
    {
        update_link(v);
        klog("[virtio-net] %s: link %s\n", v->dev.name,
             (v->dev.flags & NETDEV_RUNNING) ? "up" : "down");
    }

    if (isr & ISR_QUEUE)
    {
        receive(v);
        reclaim_tx(v);
    }
}

static int vnet_transmit(netdev_t *dev, netbuf_t *nb)
{
    vnet_t *v = dev->priv;
    vqueue_t *q = &v->tx;

    if (nb->len > FRAME_MAX)
    {
        netbuf_free(nb);
        return -1;
    }

    uint32_t flags = irq_save();

    reclaim_tx(v);

    int slot = -1;

    for (int i = 0; i < SLOTS && q->free_slots; i++)
    {
        if (!q->busy[i])
        {
            slot = i;
            break;
        }
    }

    /* Every slot is still with the device: the ring is full. */
    if (slot < 0)
    {
        irq_restore(flags);
        netbuf_free(nb);
        return -1;
    }

    uint8_t *p = q->buf + slot * SLOT_SIZE;

    memset(p, 0, HDR_LEN);
    memcpy(p + HDR_LEN, nb->data, nb->len);
    q->desc[2 * slot + 1].len = nb->len;
    q->busy[slot] = 1;
    q->free_slots--;

    offer(q, (uint16_t)(2 * slot));
    outw(v->io + VIRTIO_QUEUE_NOTIFY, TX_QUEUE);

    irq_restore(flags);

    netbuf_free(nb);
    return 0;
}

static int vnet_probe(vnet_t *v, const pci_device_t *pci)
{
    pci_bar_t bar;

    if (pci_bar(pci, 0, &bar) != 0 || !bar.is_io)
    {
        klog("[virtio-net] BAR0 is not an I/O BAR (modern-only device?)\n");
        return -1;
    }

    if (pci->irq_line == 0 || pci->irq_line >= 16)
    {
        klog("[virtio-net] no usable IRQ line (%u)\n", pci->irq_line);
        return -1;
    }

    v->pci = pci;
    v->io = (uint16_t)bar.base;

    pci_enable(pci, PCI_CMD_IO | PCI_CMD_BUS_MASTER);

    /* Reset, then: we see you, we can drive you. */
    outb(v->io + VIRTIO_STATUS, 0);
    outb(v->io + VIRTIO_STATUS, STATUS_ACKNOWLEDGE);
    outb(v->io + VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);

    uint32_t offered = inl(v->io + VIRTIO_HOST_FEATURES);

    v->features = offered & (NET_F_MAC | NET_F_STATUS);
    outl(v->io + VIRTIO_GUEST_FEATURES, v->features);

    netdev_t *dev = &v->dev;

    if (v->features & NET_F_MAC)
    {
        for (int i = 0; i < 6; i++)
            dev->mac[i] = inb(v->io + VIRTIO_NET_MAC + i);
    }
    else
    {
        /* No address from the device: a locally administered one. */
        static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x60 };

        memcpy(dev->mac, mac, 6);
        dev->mac[5] = (uint8_t)(dev->mac[5] + vnet_count);
    }

    if (setup_queue(v, RX_QUEUE, &v->rx) != 0 || setup_queue(v, TX_QUEUE, &v->tx) != 0)
    {
        outb(v->io + VIRTIO_STATUS, STATUS_FAILED);
        klog("[virtio-net] cannot set up the queues\n");
        return -1;
    }

    v->tx.free_slots = SLOTS;

    netdev_ethernet_name(dev->name);
    strcpy(dev->driver, "virtio-net");
    dev->type = NETDEV_ETHERNET;
    dev->flags = NETDEV_UP;
    dev->mtu = 1500;
    dev->hard_header_len = 14;
    dev->transmit = vnet_transmit;
    dev->priv = v;

    if (netdev_register(dev) < 0)
        return -1;

    irq_register(pci->irq_line, vnet_irq, v);

    /* Every receive buffer to the device, then go. */
    for (uint16_t i = 0; i < SLOTS; i++)
        offer(&v->rx, (uint16_t)(2 * i));

    outb(v->io + VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_DRIVER_OK);
    outw(v->io + VIRTIO_QUEUE_NOTIFY, RX_QUEUE);

    update_link(v);

    klog("[virtio-net] %s: %02x:%02x.%u I/O %x IRQ %u, queues %u/%u, link %s\n", dev->name,
         pci->bus, pci->slot, pci->func, v->io, pci->irq_line, v->rx.size, v->tx.size,
         (dev->flags & NETDEV_RUNNING) ? "up" : "down");

    return 0;
}

int virtio_net_attach(const pci_device_t *pci)
{
    if (pci->vendor_id != 0x1AF4 || pci->device_id != 0x1000)
        return 0;

    if (vnet_count == VNET_MAX)
    {
        klog("[virtio-net] more than %d cards, %02x:%02x.%u ignored\n", VNET_MAX,
             pci->bus, pci->slot, pci->func);
        return 0;
    }

    if (vnet_probe(&vnets[vnet_count], pci) != 0)
        return 0;

    vnet_count++;
    return 1;
}
