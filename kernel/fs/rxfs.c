#include "../include/rxfs.h"
#include "../include/bcache.h"
#include "../include/wait.h"
#include "../include/string.h"
#include "../include/printk.h"
#include "../include/rtc.h"
#include "../include/pagecache.h"

typedef struct
{
    fs_t fs;
    uint32_t start;         /* first sector */
    uint32_t sectors;
    rxfs_super_t sb;
    uint32_t alloc_hint;    /* where the next block search starts */
    uint32_t ialloc_hint;   /* inode table block before which none is free */
    kmutex_t lock;          /* every operation runs under it */
} rxfs_t;

/* There is one disk, so one instance. */
static rxfs_t rxfs;

static const fs_ops_t rxfs_ops;

#define RX(fs) ((rxfs_t *)(fs)->priv)

_Static_assert(sizeof(rxfs_dinode_t) == 128, "rxfs inode must be 128 bytes");
_Static_assert(sizeof(rxfs_dirent_t) == 32, "rxfs dirent must be 32 bytes");

/* ------------------------------------------------------------------ */
/* Blocks                                                              */
/* ------------------------------------------------------------------ */

static int blk_read(rxfs_t *rx, uint32_t block, void *buf)
{
    return bcache_read(rx->start + block, buf);
}

static int blk_write(rxfs_t *rx, uint32_t block, const void *buf)
{
    return bcache_write(rx->start + block, buf);
}

static int blk_zero(rxfs_t *rx, uint32_t block)
{
    uint8_t zero[RXFS_BLOCK_SIZE];

    memset(zero, 0, sizeof(zero));

    return blk_write(rx, block, zero);
}

/* Sets (used != 0) or clears block's bit. Returns its previous value, or -1. */
static int bitmap_set(rxfs_t *rx, uint32_t block, int used)
{
    uint8_t map[RXFS_BLOCK_SIZE];
    uint32_t bb = rx->sb.bitmap_start + block / RXFS_BITS_PER_BLOCK;
    uint32_t bit = block % RXFS_BITS_PER_BLOCK;

    if (blk_read(rx, bb, map) != 0)
        return -1;

    int old = (map[bit / 8] >> (bit % 8)) & 1;

    if (used)
        map[bit / 8] |= (uint8_t)(1 << (bit % 8));
    else
        map[bit / 8] &= (uint8_t)~(1 << (bit % 8));

    if (old != !!used && blk_write(rx, bb, map) != 0)
        return -1;

    return old;
}

/* A zeroed free data block, or 0 if the disk is full. */
static uint32_t balloc(rxfs_t *rx)
{
    uint8_t map[RXFS_BLOCK_SIZE];
    uint32_t count = rx->sb.block_count;
    uint32_t loaded = (uint32_t)-1;

    for (uint32_t n = 0; n < count; n++)
    {
        uint32_t block = (rx->alloc_hint + n) % count;

        if (block < rx->sb.data_start)
            continue;

        uint32_t bb = block / RXFS_BITS_PER_BLOCK;
        uint32_t bit = block % RXFS_BITS_PER_BLOCK;

        if (bb != loaded)
        {
            if (blk_read(rx, rx->sb.bitmap_start + bb, map) != 0)
                return 0;

            loaded = bb;
        }

        if (map[bit / 8] & (1 << (bit % 8)))
            continue;

        if (bitmap_set(rx, block, 1) != 0 || blk_zero(rx, block) != 0)
            return 0;

        rx->alloc_hint = block + 1;

        return block;
    }

    return 0;
}

static void bfree(rxfs_t *rx, uint32_t block)
{
    if (block >= rx->sb.data_start && block < rx->sb.block_count)
        bitmap_set(rx, block, 0);
}

/* ------------------------------------------------------------------ */
/* Inodes                                                              */
/* ------------------------------------------------------------------ */

static int dinode_io(rxfs_t *rx, uint32_t ino, rxfs_dinode_t *d, int write)
{
    uint8_t buf[RXFS_BLOCK_SIZE];
    uint32_t block = rx->sb.inode_start + ino / RXFS_INODES_PER_BLOCK;
    rxfs_dinode_t *slot = (rxfs_dinode_t *)buf + ino % RXFS_INODES_PER_BLOCK;

    if (ino == 0 || ino >= rx->sb.inode_count || blk_read(rx, block, buf) != 0)
        return -1;

    if (!write)
    {
        *d = *slot;
        return 0;
    }

    *slot = *d;

    return blk_write(rx, block, buf);
}

static int inode_store(inode_t *inode)
{
    rxfs_dinode_t d;

    memset(&d, 0, sizeof(d));
    d.type = (uint16_t)inode->type;
    d.nlink = inode->nlink;
    d.size = inode->size;
    d.mtime = inode->mtime;
    d.ctime = inode->ctime;
    memcpy(d.blocks, inode->data, sizeof(d.blocks));

    return dinode_io(RX(inode->fs), inode->ino, &d, 1);
}

/* Referenced in-memory inode for ino (loaded from disk on a cache miss). */
static int iget(rxfs_t *rx, uint32_t ino, inode_t **out)
{
    int is_new;
    inode_t *inode = inode_get(&rx->fs, ino, &is_new);

    if (!inode)
        return -1;

    if (is_new)
    {
        rxfs_dinode_t d;

        if (dinode_io(rx, ino, &d, 0) != 0 || d.type == 0)
        {
            inode_put(inode);
            return -1;
        }

        inode->type = d.type;
        inode->nlink = d.nlink;
        inode->size = d.size;
        inode->mtime = d.mtime;
        inode->ctime = d.ctime;
        memcpy(inode->data, d.blocks, sizeof(d.blocks));
    }

    *out = inode;

    return 0;
}

/* A free inode number, initialised on disk as an empty file of type. */
static uint32_t ialloc(rxfs_t *rx, int type)
{
    uint8_t buf[RXFS_BLOCK_SIZE];

    for (uint32_t b = rx->ialloc_hint; b < rx->sb.inode_blocks; b++)
    {
        if (blk_read(rx, rx->sb.inode_start + b, buf) != 0)
            return 0;

        rx->ialloc_hint = b;

        rxfs_dinode_t *table = (rxfs_dinode_t *)buf;

        for (uint32_t i = 0; i < RXFS_INODES_PER_BLOCK; i++)
        {
            uint32_t ino = b * RXFS_INODES_PER_BLOCK + i;

            if (ino == 0 || table[i].type != 0)
                continue;

            memset(&table[i], 0, sizeof(rxfs_dinode_t));
            table[i].type = (uint16_t)type;
            table[i].nlink = 1;
            table[i].mtime = table[i].ctime = rtc_now();

            return blk_write(rx, rx->sb.inode_start + b, buf) == 0 ? ino : 0;
        }
    }

    return 0;
}

static void ifree(rxfs_t *rx, uint32_t ino)
{
    rxfs_dinode_t d;

    memset(&d, 0, sizeof(d));

    if (dinode_io(rx, ino, &d, 1) == 0 && ino / RXFS_INODES_PER_BLOCK < rx->ialloc_hint)
        rx->ialloc_hint = ino / RXFS_INODES_PER_BLOCK;
}

/* ------------------------------------------------------------------ */
/* Block map                                                           */
/* ------------------------------------------------------------------ */

/*
 * Entry index of *slot (a pointer stored in the index block at block),
 * allocating a zeroed block for it when alloc is set and it is empty.
 */
static uint32_t index_entry(rxfs_t *rx, uint32_t block, uint32_t index, int alloc)
{
    uint32_t ptrs[RXFS_PTRS];

    if (blk_read(rx, block, ptrs) != 0)
        return 0;

    if (!ptrs[index] && alloc)
    {
        ptrs[index] = balloc(rx);

        if (!ptrs[index] || blk_write(rx, block, ptrs) != 0)
            return 0;
    }

    return ptrs[index];
}

/*
 * Disk block holding file block fb of inode, or 0 for a hole. With alloc,
 * missing data and index blocks are allocated (the inode is stored if its
 * own pointers change). Returns 0 when the disk is full.
 */
static uint32_t bmap(rxfs_t *rx, inode_t *inode, uint32_t fb, int alloc)
{
    uint32_t *slot;

    if (fb < RXFS_DIRECT)
    {
        slot = &inode->data[fb];
    }
    else if (fb < RXFS_DIRECT + RXFS_PTRS)
    {
        slot = &inode->data[RXFS_INDIRECT];
    }
    else if (fb < RXFS_MAX_BLOCKS)
    {
        slot = &inode->data[RXFS_DINDIRECT];
    }
    else
    {
        return 0;
    }

    /* The pointer held by the inode itself (data block or top index block). */
    if (!*slot && alloc)
    {
        if (!(*slot = balloc(rx)) || inode_store(inode) != 0)
            return 0;
    }

    if (!*slot || fb < RXFS_DIRECT)
        return *slot;

    if (fb < RXFS_DIRECT + RXFS_PTRS)
        return index_entry(rx, *slot, fb - RXFS_DIRECT, alloc);

    fb -= RXFS_DIRECT + RXFS_PTRS;

    uint32_t middle = index_entry(rx, *slot, fb / RXFS_PTRS, alloc);

    if (!middle)
        return 0;

    return index_entry(rx, middle, fb % RXFS_PTRS, alloc);
}

/* Frees the blocks listed in index block (depth 1: data, 2: index blocks). */
static void free_index(rxfs_t *rx, uint32_t block, int depth)
{
    uint32_t ptrs[RXFS_PTRS];

    if (blk_read(rx, block, ptrs) == 0)
    {
        for (uint32_t i = 0; i < RXFS_PTRS; i++)
        {
            if (!ptrs[i])
                continue;

            if (depth > 1)
                free_index(rx, ptrs[i], depth - 1);
            else
                bfree(rx, ptrs[i]);
        }
    }

    bfree(rx, block);
}

static int free_blocks(rxfs_t *rx, inode_t *inode)
{
    for (int i = 0; i < RXFS_DIRECT; i++)
    {
        if (inode->data[i])
            bfree(rx, inode->data[i]);
    }

    if (inode->data[RXFS_INDIRECT])
        free_index(rx, inode->data[RXFS_INDIRECT], 1);

    if (inode->data[RXFS_DINDIRECT])
        free_index(rx, inode->data[RXFS_DINDIRECT], 2);

    memset(inode->data, 0, sizeof(inode->data));
    inode->size = 0;
    inode->mtime = inode->ctime = rtc_now();

    return inode_store(inode);
}

/*
 * Frees the file blocks from keep on that hang below index block (depth
 * as for free_index), which covers the file from block first. Returns 1 if
 * the index block itself went too.
 */
static int trim_index(rxfs_t *rx, uint32_t block, int depth, uint32_t first, uint32_t keep)
{
    uint32_t ptrs[RXFS_PTRS];
    uint32_t span = depth > 1 ? RXFS_PTRS : 1;
    int changed = 0;

    if (first >= keep)
    {
        free_index(rx, block, depth);
        return 1;
    }

    if (blk_read(rx, block, ptrs) != 0)
        return 0;

    for (uint32_t i = 0; i < RXFS_PTRS; i++)
    {
        uint32_t at = first + i * span;

        if (!ptrs[i] || at + span <= keep)
            continue;

        if (depth > 1 && !trim_index(rx, ptrs[i], depth - 1, at, keep))
            continue;

        if (depth == 1)
            bfree(rx, ptrs[i]);

        ptrs[i] = 0;
        changed = 1;
    }

    if (changed)
        blk_write(rx, block, ptrs);

    return 0;
}

/* Frees what a file shortened to size bytes (> 0) no longer needs. */
static int trim_blocks(rxfs_t *rx, inode_t *inode, uint32_t size)
{
    uint32_t keep = (size + RXFS_BLOCK_SIZE - 1) / RXFS_BLOCK_SIZE;
    uint32_t tail = size % RXFS_BLOCK_SIZE;
    uint32_t last = tail ? bmap(rx, inode, keep - 1, 0) : 0;

    /* The rest of the last block must read as zeros if the file grows again. */
    if (last)
    {
        uint8_t block[RXFS_BLOCK_SIZE];

        if (blk_read(rx, last, block) != 0)
            return -1;

        memset(block + tail, 0, RXFS_BLOCK_SIZE - tail);

        if (blk_write(rx, last, block) != 0)
            return -1;
    }

    for (uint32_t i = keep; i < RXFS_DIRECT; i++)
    {
        if (inode->data[i])
            bfree(rx, inode->data[i]);

        inode->data[i] = 0;
    }

    if (inode->data[RXFS_INDIRECT] &&
        trim_index(rx, inode->data[RXFS_INDIRECT], 1, RXFS_DIRECT, keep))
        inode->data[RXFS_INDIRECT] = 0;

    if (inode->data[RXFS_DINDIRECT] &&
        trim_index(rx, inode->data[RXFS_DINDIRECT], 2, RXFS_DIRECT + RXFS_PTRS, keep))
        inode->data[RXFS_DINDIRECT] = 0;

    return 0;
}

/* ------------------------------------------------------------------ */
/* File data                                                           */
/* ------------------------------------------------------------------ */

/* Longest run moved by one bulk transfer (64 KB). */
#define RXFS_MAX_RUN 128

/*
 * How many of the file blocks fb, fb+1, ... (at most max) are stored in
 * disk blocks first, first+1, ... (first is fb's block). With alloc, the
 * missing ones are allocated as it goes; allocation follows alloc_hint,
 * so a file written in order usually gets consecutive blocks. The run
 * ends at the first block that is somewhere else.
 */
static uint32_t contiguous_run(rxfs_t *rx, inode_t *inode, uint32_t fb,
                               uint32_t first, uint32_t max, int alloc)
{
    uint32_t n = 1;

    if (max > RXFS_MAX_RUN)
        max = RXFS_MAX_RUN;

    while (n < max)
    {
        /* Peek first: never allocate a block the run would not use. */
        uint32_t b = bmap(rx, inode, fb + n, 0);

        if (!b && alloc)
        {
            if (rx->alloc_hint != first + n)
                break;

            b = bmap(rx, inode, fb + n, 1);
        }

        if (b != first + n)
            break;

        n++;
    }

    return n;
}

static int blk_read_run(rxfs_t *rx, uint32_t block, uint32_t n, void *buf)
{
    return bcache_read_blocks(rx->start + block, n, buf);
}

static int blk_write_run(rxfs_t *rx, uint32_t block, uint32_t n, const void *buf)
{
    return bcache_write_blocks(rx->start + block, n, buf);
}

static int data_read(rxfs_t *rx, inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    if (offset >= inode->size)
        return 0;

    if (len > inode->size - offset)
        len = inode->size - offset;

    uint8_t block[RXFS_BLOCK_SIZE];
    uint32_t done = 0;

    while (done < len)
    {
        uint32_t pos = offset + done;
        uint32_t in = pos % RXFS_BLOCK_SIZE;
        uint32_t chunk = RXFS_BLOCK_SIZE - in;

        if (chunk > len - done)
            chunk = len - done;

        uint32_t b = bmap(rx, inode, pos / RXFS_BLOCK_SIZE, 0);

        /* Whole blocks that sit next to each other on disk: one transfer. */
        if (b && in == 0 && len - done >= RXFS_BLOCK_SIZE)
        {
            uint32_t n = contiguous_run(rx, inode, pos / RXFS_BLOCK_SIZE, b,
                                        (len - done) / RXFS_BLOCK_SIZE, 0);

            if (n > 1)
            {
                if (blk_read_run(rx, b, n, (uint8_t *)buf + done) != 0)
                    return -1;

                done += n * RXFS_BLOCK_SIZE;
                continue;
            }
        }

        if (!b)
            memset(block, 0, sizeof(block));        /* hole */
        else if (blk_read(rx, b, block) != 0)
            return -1;

        memcpy((uint8_t *)buf + done, block + in, chunk);
        done += chunk;
    }

    return (int)done;
}

static int data_write(rxfs_t *rx, inode_t *inode, uint32_t offset,
                      const void *buf, uint32_t len)
{
    if (offset + len < offset || offset + len > RXFS_MAX_FILE_SIZE)
        return -EFBIG;

    uint8_t block[RXFS_BLOCK_SIZE];
    uint32_t done = 0;

    while (done < len)
    {
        uint32_t pos = offset + done;
        uint32_t in = pos % RXFS_BLOCK_SIZE;
        uint32_t chunk = RXFS_BLOCK_SIZE - in;

        if (chunk > len - done)
            chunk = len - done;

        uint32_t b = bmap(rx, inode, pos / RXFS_BLOCK_SIZE, 1);

        if (!b)
            break;      /* disk full: report what was written */

        if (in == 0 && len - done >= RXFS_BLOCK_SIZE)
        {
            uint32_t n = contiguous_run(rx, inode, pos / RXFS_BLOCK_SIZE, b,
                                        (len - done) / RXFS_BLOCK_SIZE, 1);

            if (n > 1)
            {
                if (blk_write_run(rx, b, n, (const uint8_t *)buf + done) != 0)
                    break;

                done += n * RXFS_BLOCK_SIZE;
                continue;
            }
        }

        /* Partial block: keep the bytes around the new ones. */
        if (chunk < RXFS_BLOCK_SIZE && blk_read(rx, b, block) != 0)
            break;

        memcpy(block + in, (const uint8_t *)buf + done, chunk);

        if (blk_write(rx, b, block) != 0)
            break;

        done += chunk;
    }

    /*
     * New size and modification time. The inode is written only when one
     * of them changed (the time has whole seconds), not on every write.
     */
    uint32_t now = rtc_now();
    int grown = offset + done > inode->size;

    if (grown)
        inode->size = offset + done;

    if (done > 0 && (grown || inode->mtime != now))
    {
        inode->mtime = inode->ctime = now;

        if (inode_store(inode) != 0)
            return -EIO;
    }

    /* Nothing written: almost always because no block was free. */
    return done > 0 ? (int)done : (len > 0 ? -ENOSPC : 0);
}

/* ------------------------------------------------------------------ */
/* Directories                                                         */
/* ------------------------------------------------------------------ */

#define DIRENT_SIZE sizeof(rxfs_dirent_t)

/* Finds name in dir: *ino and the entry's byte offset. Returns 0 or -1. */
static int dir_find(rxfs_t *rx, inode_t *dir, const char *name,
                    uint32_t *ino, uint32_t *offset)
{
    rxfs_dirent_t entries[RXFS_BLOCK_SIZE / DIRENT_SIZE];

    for (uint32_t off = 0; off < dir->size; off += sizeof(entries))
    {
        int n = data_read(rx, dir, off, entries, sizeof(entries));

        if (n <= 0)
            return -1;

        for (uint32_t i = 0; i < (uint32_t)n / DIRENT_SIZE; i++)
        {
            if (entries[i].ino && strcmp(entries[i].name, name) == 0)
            {
                *ino = entries[i].ino;

                if (offset)
                    *offset = off + i * DIRENT_SIZE;

                return 0;
            }
        }
    }

    return -1;
}

/* Adds { ino, name } in the first free slot, or at the end. */
static int dir_add(rxfs_t *rx, inode_t *dir, const char *name, uint32_t ino)
{
    rxfs_dirent_t entry;
    uint32_t off;

    for (off = 0; off < dir->size; off += DIRENT_SIZE)
    {
        if (data_read(rx, dir, off, &entry, DIRENT_SIZE) != DIRENT_SIZE)
            return -1;

        if (entry.ino == 0)
            break;
    }

    memset(&entry, 0, sizeof(entry));
    entry.ino = ino;
    strcpy(entry.name, name);

    return data_write(rx, dir, off, &entry, DIRENT_SIZE) == DIRENT_SIZE ? 0 : -1;
}

static int dir_set(rxfs_t *rx, inode_t *dir, uint32_t offset, uint32_t ino, const char *name)
{
    rxfs_dirent_t entry;

    memset(&entry, 0, sizeof(entry));
    entry.ino = ino;

    if (name)
        strcpy(entry.name, name);

    return data_write(rx, dir, offset, &entry, DIRENT_SIZE) == DIRENT_SIZE ? 0 : -1;
}

/* 1 if dir holds nothing but "." and "..". */
static int dir_empty(rxfs_t *rx, inode_t *dir)
{
    rxfs_dirent_t entry;

    for (uint32_t off = 2 * DIRENT_SIZE; off < dir->size; off += DIRENT_SIZE)
    {
        if (data_read(rx, dir, off, &entry, DIRENT_SIZE) != DIRENT_SIZE)
            return 0;

        if (entry.ino)
            return 0;
    }

    return 1;
}

/* 0 if name can be a directory entry, else -errno. */
static int check_name(const char *name)
{
    uint32_t len = strlen(name);

    if (len > NAME_MAX)
        return -ENAMETOOLONG;

    if (len == 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;

    return 0;
}

/* ------------------------------------------------------------------ */
/* fs_ops                                                              */
/* ------------------------------------------------------------------ */

static int rx_lookup(inode_t *dir, const char *name, inode_t **out)
{
    rxfs_t *rx = RX(dir->fs);
    uint32_t ino;

    kmutex_lock(&rx->lock);

    int r = dir_find(rx, dir, name, &ino, 0) != 0 ? -ENOENT :
            iget(rx, ino, out) != 0 ? -ENFILE : 0;

    kmutex_unlock(&rx->lock);

    return r;
}

static int rx_create(inode_t *dir, const char *name, int type, inode_t **out)
{
    rxfs_t *rx = RX(dir->fs);
    uint32_t existing;
    inode_t *inode = 0;
    int r = check_name(name);

    if (r != 0)
        return r;

    if (type != INODE_FILE && type != INODE_DIR)
        return -EINVAL;

    kmutex_lock(&rx->lock);

    r = -EEXIST;

    if (dir_find(rx, dir, name, &existing, 0) == 0)
        goto out;

    r = -ENOSPC;    /* no free inode or block */

    uint32_t ino = ialloc(rx, type);

    if (!ino)
        goto out;

    if (iget(rx, ino, &inode) != 0)
    {
        ifree(rx, ino);
        r = -ENFILE;
        goto out;
    }

    if (type == INODE_DIR)
    {
        inode->nlink = 2;

        if (dir_add(rx, inode, ".", ino) != 0 || dir_add(rx, inode, "..", dir->ino) != 0)
            goto undo;
    }

    if (dir_add(rx, dir, name, ino) != 0)
        goto undo;

    if (type == INODE_DIR)
    {
        dir->nlink++;
        inode_store(dir);
    }

    *out = inode;
    r = 0;
    goto out;

undo:
    free_blocks(rx, inode);
    ifree(rx, ino);
    inode_put(inode);

out:
    kmutex_unlock(&rx->lock);

    return r;
}

/*
 * The last name of inode (which we hold a reference to) is gone. A file
 * that is open or mapped stays, without a name, until the last user lets go
 * (rx_evict); its link count of 0 has mount free it if we never get there.
 */
static void drop_inode(rxfs_t *rx, inode_t *inode)
{
    if (inode->refcount > 1)
    {
        inode->unlinked = 1;
        inode->nlink = 0;
        inode_store(inode);
        return;
    }

    pagecache_forget(&rx->fs, inode->ino);
    free_blocks(rx, inode);
    ifree(rx, inode->ino);
}

static void rx_evict(inode_t *inode)
{
    rxfs_t *rx = RX(inode->fs);

    kmutex_lock(&rx->lock);
    pagecache_forget(&rx->fs, inode->ino);
    free_blocks(rx, inode);
    ifree(rx, inode->ino);
    kmutex_unlock(&rx->lock);
}

static int rx_remove(inode_t *dir, const char *name, int dir_only)
{
    rxfs_t *rx = RX(dir->fs);
    uint32_t ino, offset;
    inode_t *inode;
    int r = check_name(name);

    if (r != 0)
        return r;

    kmutex_lock(&rx->lock);

    r = -ENOENT;

    if (dir_find(rx, dir, name, &ino, &offset) != 0 || iget(rx, ino, &inode) != 0)
        goto out;

    int is_dir = inode->type == INODE_DIR;

    if (is_dir && !dir_only)
        r = -EISDIR;
    else if (!is_dir && dir_only)
        r = -ENOTDIR;
    else if (is_dir && inode->refcount > 1)
        r = -EBUSY;     /* being listed */
    else if (is_dir && !dir_empty(rx, inode))
        r = -ENOTEMPTY;
    else if (dir_set(rx, dir, offset, 0, 0) != 0)
        r = -EIO;
    else
        r = 0;

    if (r != 0)
    {
        inode_put(inode);
        goto out;
    }

    drop_inode(rx, inode);
    inode_put(inode);

    if (is_dir)
    {
        dir->nlink--;
        inode_store(dir);
    }

    r = 0;

out:
    kmutex_unlock(&rx->lock);

    return r;
}

static int rx_rename(inode_t *old_dir, const char *old_name,
                     inode_t *new_dir, const char *new_name)
{
    rxfs_t *rx = RX(old_dir->fs);
    uint32_t ino, offset, target;
    uint32_t target_offset;
    inode_t *inode = 0;
    int r;

    if ((r = check_name(old_name)) != 0 || (r = check_name(new_name)) != 0)
        return r;

    kmutex_lock(&rx->lock);

    r = -ENOENT;

    if (dir_find(rx, old_dir, old_name, &ino, &offset) != 0 || iget(rx, ino, &inode) != 0)
        goto out;

    if (dir_find(rx, new_dir, new_name, &target, &target_offset) == 0)
    {
        if (target == ino)
        {
            r = 0;      /* renaming onto itself */
            goto out;
        }

        /* Replace an existing file; never a directory. */
        inode_t *victim;

        r = -ENFILE;

        if (iget(rx, target, &victim) != 0)
            goto out;

        if (victim->type == INODE_DIR)
            r = inode->type == INODE_DIR ? -ENOTEMPTY : -EISDIR;
        else if (inode->type == INODE_DIR)
            r = -ENOTDIR;
        else if (dir_set(rx, new_dir, target_offset, ino, new_name) != 0)
            r = -EIO;
        else
            r = 0;

        if (r == 0)
        {
            drop_inode(rx, victim);
            inode_put(victim);

            r = dir_set(rx, old_dir, offset, 0, 0) == 0 ? 0 : -EIO;
        }
        else
        {
            inode_put(victim);
        }

        goto out;
    }

    r = -ENOSPC;

    if (dir_add(rx, new_dir, new_name, ino) != 0)
        goto out;

    r = -EIO;

    if (dir_set(rx, old_dir, offset, 0, 0) != 0)
        goto out;

    /* A moved directory's ".." (its second entry) now names new_dir. */
    if (inode->type == INODE_DIR && old_dir != new_dir)
    {
        dir_set(rx, inode, DIRENT_SIZE, new_dir->ino, "..");

        old_dir->nlink--;
        new_dir->nlink++;
        inode_store(old_dir);
        inode_store(new_dir);
    }

    r = 0;

out:
    inode_put(inode);
    kmutex_unlock(&rx->lock);

    return r;
}

static int rx_readdir(inode_t *dir, uint32_t *pos, vfs_dirent_t *out)
{
    rxfs_t *rx = RX(dir->fs);
    rxfs_dirent_t entry;
    int r = 0;

    kmutex_lock(&rx->lock);

    /* *pos is a byte offset into the directory, kept on an entry boundary. */
    *pos -= *pos % DIRENT_SIZE;

    while (*pos < dir->size)
    {
        if (data_read(rx, dir, *pos, &entry, DIRENT_SIZE) != DIRENT_SIZE)
        {
            r = -EIO;
            break;
        }

        *pos += DIRENT_SIZE;

        if (!entry.ino)
            continue;

        rxfs_dinode_t d;

        out->ino = entry.ino;
        out->type = dinode_io(rx, entry.ino, &d, 0) == 0 ? d.type : 0;
        strcpy(out->name, entry.name);

        r = 1;
        break;
    }

    kmutex_unlock(&rx->lock);

    return r;
}

static int rx_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    rxfs_t *rx = RX(inode->fs);

    kmutex_lock(&rx->lock);
    int r = data_read(rx, inode, offset, buf, len);
    kmutex_unlock(&rx->lock);

    return r < 0 ? -EIO : r;
}

static int rx_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len)
{
    rxfs_t *rx = RX(inode->fs);

    if (inode->type != INODE_FILE)
        return -EISDIR;

    kmutex_lock(&rx->lock);
    int r = data_write(rx, inode, offset, buf, len);
    kmutex_unlock(&rx->lock);

    return r;
}

static int rx_resize(inode_t *inode, uint32_t size)
{
    rxfs_t *rx = RX(inode->fs);
    int r = 0;

    if (size > RXFS_MAX_FILE_SIZE)
        return -EFBIG;

    kmutex_lock(&rx->lock);

    if (size == 0)
    {
        r = free_blocks(rx, inode);
    }
    else
    {
        /* Grown: blocks that are not there read as zeros. */
        if (size < inode->size)
            r = trim_blocks(rx, inode, size);

        if (r == 0)
        {
            inode->size = size;
            inode->mtime = inode->ctime = rtc_now();
            r = inode_store(inode);
        }
    }

    kmutex_unlock(&rx->lock);

    return r < 0 ? -EIO : r;
}

static int rx_store(inode_t *inode)
{
    rxfs_t *rx = RX(inode->fs);

    kmutex_lock(&rx->lock);
    int r = inode_store(inode);
    kmutex_unlock(&rx->lock);

    return r < 0 ? -EIO : 0;
}

static int rx_statfs(fs_t *fs, statfs_t *out)
{
    rxfs_t *rx = RX(fs);
    uint8_t buf[RXFS_BLOCK_SIZE];

    kmutex_lock(&rx->lock);

    out->block_size = RXFS_BLOCK_SIZE;
    out->total_blocks = rx->sb.block_count;
    out->total_inodes = rx->sb.inode_count - 1;
    out->free_blocks = 0;
    out->free_inodes = 0;

    for (uint32_t block = 0; block < rx->sb.block_count; block++)
    {
        uint32_t bit = block % RXFS_BITS_PER_BLOCK;

        if (bit == 0 && blk_read(rx, rx->sb.bitmap_start + block / RXFS_BITS_PER_BLOCK, buf) != 0)
            break;

        if (!(buf[bit / 8] & (1 << (bit % 8))))
            out->free_blocks++;
    }

    for (uint32_t b = 0; b < rx->sb.inode_blocks; b++)
    {
        if (blk_read(rx, rx->sb.inode_start + b, buf) != 0)
            break;

        rxfs_dinode_t *table = (rxfs_dinode_t *)buf;

        for (uint32_t i = 0; i < RXFS_INODES_PER_BLOCK; i++)
        {
            if (b * RXFS_INODES_PER_BLOCK + i != 0 && table[i].type == 0)
                out->free_inodes++;
        }
    }

    kmutex_unlock(&rx->lock);

    return 0;
}

static const fs_ops_t rxfs_ops =
{
    .lookup   = rx_lookup,
    .create   = rx_create,
    .remove   = rx_remove,
    .rename   = rx_rename,
    .readdir  = rx_readdir,
    .read     = rx_read,
    .write    = rx_write,
    .resize   = rx_resize,
    .evict    = rx_evict,
    .statfs   = rx_statfs,
    .store    = rx_store,
};

/* ------------------------------------------------------------------ */
/* Format / mount                                                      */
/* ------------------------------------------------------------------ */

/* RXFS_BYTES_PER_INODE: one inode per so many blocks. */
#define BLOCKS_PER_INODE (RXFS_BYTES_PER_INODE / RXFS_BLOCK_SIZE)

static uint32_t inode_count_for(uint32_t block_count)
{
    uint32_t n = block_count / BLOCKS_PER_INODE;

    n = (n + RXFS_INODES_PER_BLOCK - 1) / RXFS_INODES_PER_BLOCK * RXFS_INODES_PER_BLOCK;

    if (n < RXFS_MIN_INODES)
        n = RXFS_MIN_INODES;

    if (n > RXFS_MAX_INODES)
        n = RXFS_MAX_INODES;

    return n;
}

/* The layout mkfs gives a file system of block_count blocks. */
static void layout(rxfs_super_t *sb, uint32_t block_count)
{
    memset(sb, 0, sizeof(*sb));

    sb->magic = RXFS_MAGIC;
    sb->version = RXFS_VERSION;
    sb->block_count = block_count;
    sb->inode_count = inode_count_for(block_count);
    sb->bitmap_start = 1;
    sb->bitmap_blocks = (block_count + RXFS_BITS_PER_BLOCK - 1) / RXFS_BITS_PER_BLOCK;
    sb->inode_start = sb->bitmap_start + sb->bitmap_blocks;
    sb->inode_blocks = sb->inode_count / RXFS_INODES_PER_BLOCK;
    sb->data_start = sb->inode_start + sb->inode_blocks;
    sb->root_ino = RXFS_ROOT_INO;
}

static int valid_super(const rxfs_super_t *sb, uint32_t sectors)
{
    rxfs_super_t expect;

    if (sb->magic != RXFS_MAGIC || sb->version != RXFS_VERSION)
        return 0;

    if (sb->block_count > sectors)
        return 0;

    /* Every field must match what mkfs would have written. */
    layout(&expect, sb->block_count);

    return memcmp(sb, &expect, sizeof(expect)) == 0 &&
           sb->data_start < sb->block_count;
}

int rxfs_format(uint32_t start_lba, uint32_t sectors)
{
    rxfs_t *rx = &rxfs;
    rxfs_super_t sb;
    uint8_t buf[RXFS_BLOCK_SIZE];

    layout(&sb, sectors);

    /* Room for the metadata, the root directory and some data. */
    if (sectors < sb.data_start + 16)
        return -1;

    rx->start = start_lba;
    rx->sb = sb;

    /* Bitmap: metadata and the root directory block are in use. */
    uint32_t used = sb.data_start + 1;

    for (uint32_t b = 0; b < sb.bitmap_blocks; b++)
    {
        memset(buf, 0, sizeof(buf));

        for (uint32_t bit = 0; bit < RXFS_BITS_PER_BLOCK; bit++)
        {
            uint32_t block = b * RXFS_BITS_PER_BLOCK + bit;

            /* Bits past the end of the disk are marked used too. */
            if (block < used || block >= sb.block_count)
                buf[bit / 8] |= (uint8_t)(1 << (bit % 8));
        }

        if (blk_write(rx, sb.bitmap_start + b, buf) != 0)
            return -1;
    }

    for (uint32_t b = 0; b < sb.inode_blocks; b++)
    {
        memset(buf, 0, sizeof(buf));

        rxfs_dinode_t *table = (rxfs_dinode_t *)buf;

        if (b == 0)
        {
            table[0].type = 0xFFFF;     /* inode 0: reserved */

            table[RXFS_ROOT_INO].type = INODE_DIR;
            table[RXFS_ROOT_INO].nlink = 2;
            table[RXFS_ROOT_INO].size = 2 * DIRENT_SIZE;
            table[RXFS_ROOT_INO].blocks[0] = sb.data_start;
            table[RXFS_ROOT_INO].mtime = table[RXFS_ROOT_INO].ctime = rtc_now();
        }

        if (blk_write(rx, sb.inode_start + b, buf) != 0)
            return -1;
    }

    /* Root directory: "." and ".." both name the root. */
    memset(buf, 0, sizeof(buf));

    rxfs_dirent_t *root = (rxfs_dirent_t *)buf;

    root[0].ino = RXFS_ROOT_INO;
    strcpy(root[0].name, ".");
    root[1].ino = RXFS_ROOT_INO;
    strcpy(root[1].name, "..");

    if (blk_write(rx, sb.data_start, buf) != 0)
        return -1;

    /* The superblock goes last: a half-written file system stays invalid. */
    memset(buf, 0, sizeof(buf));
    memcpy(buf, &sb, sizeof(sb));

    if (blk_write(rx, 0, buf) != 0)
        return -1;

    klog("[rxfs] formatted %u blocks, %u inodes, data from block %u\n",
         sb.block_count, sb.inode_count, sb.data_start);

    return 0;
}

/* Files deleted while in use when the machine went down: no names (link count 0), but not freed. */
static void free_orphans(rxfs_t *rx)
{
    uint8_t buf[RXFS_BLOCK_SIZE];

    for (uint32_t b = 0; b < rx->sb.inode_blocks; b++)
    {
        if (blk_read(rx, rx->sb.inode_start + b, buf) != 0)
            return;

        const rxfs_dinode_t *table = (const rxfs_dinode_t *)buf;

        for (uint32_t i = 0; i < RXFS_INODES_PER_BLOCK; i++)
        {
            uint32_t ino = b * RXFS_INODES_PER_BLOCK + i;
            inode_t *inode;

            if (ino <= RXFS_ROOT_INO || table[i].type != INODE_FILE || table[i].nlink != 0 ||
                iget(rx, ino, &inode) != 0)
                continue;

            free_blocks(rx, inode);
            ifree(rx, ino);
            inode_put(inode);
            klog("[rxfs] freed deleted file %u\n", ino);
        }
    }
}

fs_t *rxfs_mount(uint32_t start_lba, uint32_t sectors)
{
    rxfs_t *rx = &rxfs;
    uint8_t buf[RXFS_BLOCK_SIZE];

    rx->start = start_lba;
    rx->sectors = sectors;

    if (sectors == 0 || blk_read(rx, 0, buf) != 0)
        return 0;

    memcpy(&rx->sb, buf, sizeof(rx->sb));

    if (!valid_super(&rx->sb, sectors))
    {
        klog("[rxfs] bad superblock at LBA %u (magic %08x)\n", start_lba, rx->sb.magic);
        return 0;
    }

    rx->fs.type = "rxfs";
    rx->fs.ops = &rxfs_ops;
    rx->fs.priv = rx;
    rx->alloc_hint = rx->sb.data_start;
    rx->ialloc_hint = 0;
    rx->lock = (kmutex_t)KMUTEX_INIT;

    inode_t *root = 0;

    if (iget(rx, rx->sb.root_ino, &root) != 0 || root->type != INODE_DIR)
    {
        klog("[rxfs] root inode is not a directory\n");
        inode_put(root);
        return 0;
    }

    /* The file system keeps this reference for as long as it is mounted. */
    rx->fs.root = root;

    free_orphans(rx);

    klog("[rxfs] mounted: %u blocks (%u KB), %u inodes\n",
         rx->sb.block_count, rx->sb.block_count / 2, rx->sb.inode_count);

    if (rx->sb.block_count < sectors)
        klog("[rxfs] the disk has %u KB more than the file system "
             "(tools/fsadd.py grows it)\n", (sectors - rx->sb.block_count) / 2);

    return &rx->fs;
}

int rxfs_reformat(fs_t *fs)
{
    rxfs_t *rx = RX(fs);

    kmutex_lock(&rx->lock);

    int r = rxfs_format(rx->start, rx->sectors);

    if (r == 0)
    {
        /* Reload the root from the fresh table. */
        inode_t *root = fs->root;
        rxfs_dinode_t d;

        r = dinode_io(rx, RXFS_ROOT_INO, &d, 0);

        root->type = d.type;
        root->nlink = d.nlink;
        root->size = d.size;
        memcpy(root->data, d.blocks, sizeof(d.blocks));

        rx->alloc_hint = rx->sb.data_start;
        rx->ialloc_hint = 0;
    }

    kmutex_unlock(&rx->lock);

    return r;
}
