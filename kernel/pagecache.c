#include "include/pagecache.h"
#include "include/vm.h"
#include "include/memory.h"
#include "include/string.h"
#include "include/printk.h"
#include "include/panic.h"
#include "include/cpu.h"
#include "include/process.h"
#include "include/scheduler.h"
#include "include/pit.h"

/* A miss reads this many pages at once (fewer at the end of the file). */
#define READAHEAD 16

/* How long a page changed through a mapping may stay unwritten. */
#define FLUSH_SECONDS 2

#define HASH_SIZE 4096
#define NO_PAGE 0xFFFFFFFFu

static uint32_t hash[HASH_SIZE];        /* frame numbers, chained by page_t.next */
static vm_object_t *objects;
static uint32_t file_pages;
static uint32_t clock_hand = 1;
static wait_queue_t flush_wait;
static int flush_now;

/* ---- Pages of an object (interrupts off) ---- */

static uint32_t *chain(const vm_object_t *obj, uint32_t index)
{
    uintptr_t h = ((uintptr_t)obj >> 4) * 31 + index;

    return &hash[(h ^ (h >> 12)) % HASH_SIZE];
}

page_t *object_lookup(vm_object_t *obj, uint32_t index)
{
    for (uint32_t f = *chain(obj, index); f; f = pmm_pages[f].next)
    {
        page_t *page = &pmm_pages[f];

        if (page->owner == obj && page->index == index)
        {
            page->flags |= PG_USED;
            return page;
        }
    }

    return 0;
}

/* The cache takes over the caller's reference. */
static void insert(vm_object_t *obj, uint32_t index, page_t *page)
{
    uint32_t *head = chain(obj, index);

    page->owner = obj;
    page->index = index;
    page->flags |= PG_CACHED | PG_USED;
    page->next = *head;
    *head = page_frame(page);

    obj->pages++;

    if (index >= obj->end)
        obj->end = index + 1;

    if (obj->fs)
        file_pages++;
}

/* Takes page out of its object and drops the cache's reference. */
static void remove_page(page_t *page)
{
    vm_object_t *obj = page->owner;
    uint32_t *link = chain(obj, page->index);

    while (*link != page_frame(page))
        link = &pmm_pages[*link].next;

    *link = page->next;

    if (page->flags & PG_DIRTY)
        obj->dirty--;

    obj->pages--;

    if (obj->fs)
        file_pages--;

    page->flags &= ~(uint32_t)(PG_CACHED | PG_DIRTY | PG_USED);
    page->owner = 0;
    page->next = page->index = 0;
    pmm_free_frame((void *)page_phys(page));
}

static void drop_pages(vm_object_t *obj, uint32_t from)
{
    for (uint32_t i = from; i < obj->end && obj->pages; i++)
    {
        page_t *page = object_lookup(obj, i);

        if (page)
            remove_page(page);
    }

    if (obj->end > from)
        obj->end = from;
}

/* ---- Objects ---- */

static vm_object_t *new_object(void)
{
    vm_object_t *obj = kmalloc(sizeof(*obj));

    if (obj)
        memset(obj, 0, sizeof(*obj));

    return obj;
}

/* Frees obj if nothing keeps it: no users, no pages, and no live inode. Interrupts off. */
static void maybe_free(vm_object_t *obj)
{
    if (obj->users || obj->pages || obj->slot || obj->inode || obj->lock.locked)
        return;

    vm_object_t **link = &objects;

    while (*link && *link != obj)
        link = &(*link)->next;

    if (*link)
        *link = obj->next;

    kfree(obj);
}

/* Lets go of the inode once there is neither a mapping nor anything to write. Interrupts off. */
static void maybe_release_inode(vm_object_t *obj)
{
    if (!obj->inode || obj->users || obj->dirty)
        return;

    inode_t *inode = obj->inode;

    obj->inode = 0;
    inode_put(inode);
}

int pagecache_handles(const inode_t *inode)
{
    return inode->type == INODE_FILE && inode->fs->ops->resize != 0;
}

/*
 * What lies past the end of the file in its last page is not part of it: a
 * mapping may have left something there, which must not show if the file
 * grows. Interrupts off.
 */
static void clear_tail(vm_object_t *obj, uint32_t size)
{
    page_t *last = size % PAGE_SIZE ? object_lookup(obj, size / PAGE_SIZE) : 0;

    if (last)
        memset((uint8_t *)page_data(last) + size % PAGE_SIZE, 0, PAGE_SIZE - size % PAGE_SIZE);
}

/* The object of a file, made if there is none. The caller holds a reference to inode. */
static vm_object_t *file_object(inode_t *inode)
{
    uint32_t irq = irq_save();
    vm_object_t *obj = inode->object;

    for (vm_object_t *o = objects; !obj && o; o = o->next)
        if (o->fs == inode->fs && o->ino == inode->ino)
            obj = o;

    if (!obj && (obj = new_object()) != 0)
    {
        obj->fs = inode->fs;
        obj->ino = inode->ino;
        obj->next = objects;
        objects = obj;
    }

    if (obj)
    {
        inode->object = obj;
        obj->slot = inode;
    }

    irq_restore(irq);

    return obj;
}

vm_object_t *object_for_inode(inode_t *inode, const char *path)
{
    vm_object_t *obj = file_object(inode);

    if (!obj)
        return 0;

    uint32_t irq = irq_save();

    obj->users++;

    if (!obj->inode)
        obj->inode = inode_dup(inode);

    if (path && strlen(path) < PATH_MAX)
        strcpy(obj->path, path);

    irq_restore(irq);

    return obj;
}

vm_object_t *object_anonymous(void)
{
    vm_object_t *obj = new_object();

    if (obj)
        obj->users = 1;

    return obj;
}

void object_get(vm_object_t *obj)
{
    obj->users++;
}

void object_put(vm_object_t *obj)
{
    uint32_t irq = irq_save();

    if (--obj->users == 0)
    {
        if (!obj->fs)
        {
            drop_pages(obj, 0);
            kfree(obj);
        }
        else
        {
            /* Nobody will ever read what was written to a deleted file. */
            if (obj->inode && obj->inode->unlinked)
                drop_pages(obj, 0);

            maybe_release_inode(obj);
            maybe_free(obj);
        }
    }

    irq_restore(irq);
}

void pagecache_detach(inode_t *inode)
{
    vm_object_t *obj = inode->object;

    inode->object = 0;

    if (obj)
    {
        obj->slot = 0;
        maybe_free(obj);
    }
}

void pagecache_forget(fs_t *fs, uint32_t ino)
{
    uint32_t irq = irq_save();
    vm_object_t *next;

    for (vm_object_t *obj = objects; obj; obj = next)
    {
        next = obj->next;

        if (obj->fs != fs || (ino && obj->ino != ino))
            continue;

        drop_pages(obj, 0);

        if (obj->slot)
            pagecache_detach(obj->slot);
        else
            maybe_free(obj);
    }

    irq_restore(irq);
}

/* ---- Reading ---- */

static uint32_t pages_in(uint32_t size)
{
    return size / PAGE_SIZE + (size % PAGE_SIZE != 0);
}

/*
 * Reads page index of the file, and the ones after it that are not cached
 * yet. Returns 0 if the page is there now, or -errno. Sleeps.
 */
static int fill(vm_object_t *obj, inode_t *inode, uint32_t index)
{
    int result = -ENOMEM;

    kmutex_lock(&obj->lock);

    uint32_t irq = irq_save();
    uint32_t end = pages_in(inode->size);
    uint32_t count = 0;

    while (count < READAHEAD && index + count < end && !object_lookup(obj, index + count))
        count++;

    irq_restore(irq);

    if (count == 0)
    {
        /* Someone else read it while we waited, or the file became shorter. */
        kmutex_unlock(&obj->lock);
        return index < end ? 0 : -ENXIO;
    }

    uint8_t *buf = kmalloc(count * PAGE_SIZE);

    if (!buf)
        buf = kmalloc((count = 1) * PAGE_SIZE);

    if (!buf)
        goto out;

    int n = inode->fs->ops->read(inode, index * PAGE_SIZE, buf, count * PAGE_SIZE);

    if (n < 0)
    {
        result = n;
        goto out;
    }

    memset(buf + n, 0, count * PAGE_SIZE - (uint32_t)n);

    for (uint32_t i = 0; i < count; i++)
    {
        phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

        if (!frame)
            break;

        memcpy((void *)P2V(frame), buf + i * PAGE_SIZE, PAGE_SIZE);

        irq = irq_save();
        insert(obj, index + i, page_of(frame));
        irq_restore(irq);

        result = 0;
    }

out:
    kfree(buf);
    kmutex_unlock(&obj->lock);

    return result;
}

int object_page(vm_object_t *obj, uint32_t index, page_t **out)
{
    page_t *page;

    if (obj->fs && index >= pages_in(obj->inode->size))
        return -ENXIO;

    if ((page = object_lookup(obj, index)) != 0)
    {
        *out = page;
        return 1;
    }

    if (!obj->fs)
    {
        phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

        if (!frame)
            return -ENOMEM;

        memset((void *)P2V(frame), 0, PAGE_SIZE);
        page = page_of(frame);
        insert(obj, index, page);
        *out = page;
        return 1;
    }

    /* The mapping may go away meanwhile (another thread's munmap). */
    object_get(obj);
    asm volatile("sti" : : : "memory");

    int err = fill(obj, obj->inode, index);

    asm volatile("cli" : : : "memory");
    object_put(obj);

    return err;
}

int pagecache_read(inode_t *inode, uint32_t offset, void *buf, uint32_t len)
{
    vm_object_t *obj = pagecache_handles(inode) ? file_object(inode) : 0;

    if (!obj)
        return inode->fs->ops->read(inode, offset, buf, len);

    uint32_t done = 0;

    while (done < len)
    {
        uint32_t pos = offset + done;
        uint32_t irq = irq_save();

        if (pos >= inode->size || pos < offset)
        {
            irq_restore(irq);
            break;
        }

        uint32_t in = pos % PAGE_SIZE;
        uint32_t chunk = PAGE_SIZE - in;

        if (chunk > len - done)
            chunk = len - done;

        if (chunk > inode->size - pos)
            chunk = inode->size - pos;

        page_t *page = object_lookup(obj, pos / PAGE_SIZE);

        if (page)
        {
            memcpy((uint8_t *)buf + done, (uint8_t *)page_data(page) + in, chunk);
            irq_restore(irq);
            done += chunk;
            continue;
        }

        irq_restore(irq);

        int err = fill(obj, inode, pos / PAGE_SIZE);

        if (err == -ENXIO)
            break;

        /* Not enough memory to cache it: straight from the disk. */
        if (err == -ENOMEM)
        {
            int n = inode->fs->ops->read(inode, pos, (uint8_t *)buf + done, chunk);

            if (n > 0)
            {
                done += (uint32_t)n;
                continue;
            }

            err = n;
        }

        if (err < 0)
            return done ? (int)done : err;
    }

    return (int)done;
}

/* ---- Writing ---- */

int pagecache_write(inode_t *inode, uint32_t offset, const void *buf, uint32_t len)
{
    vm_object_t *obj = pagecache_handles(inode) ? file_object(inode) : 0;

    if (!obj)
        return inode->type == INODE_FILE && inode->fs->ops->resize
               ? -ENOMEM : inode->fs->ops->write(inode, offset, buf, len);

    kmutex_lock(&obj->lock);

    if (offset > inode->size)
    {
        uint32_t irq = irq_save();

        clear_tail(obj, inode->size);
        irq_restore(irq);
    }

    int n = inode->fs->ops->write(inode, offset, buf, len);

    for (uint32_t done = 0; n > 0 && done < (uint32_t)n; )
    {
        uint32_t pos = offset + done;
        uint32_t in = pos % PAGE_SIZE;
        uint32_t chunk = PAGE_SIZE - in;

        if (chunk > (uint32_t)n - done)
            chunk = (uint32_t)n - done;

        uint32_t irq = irq_save();
        page_t *page = object_lookup(obj, pos / PAGE_SIZE);

        if (page)
            memcpy((uint8_t *)page_data(page) + in, (const uint8_t *)buf + done, chunk);

        irq_restore(irq);
        done += chunk;
    }

    kmutex_unlock(&obj->lock);

    return n;
}

int pagecache_resize(inode_t *inode, uint32_t size)
{
    vm_object_t *obj = file_object(inode);

    if (!obj)
        return -ENOMEM;

    kmutex_lock(&obj->lock);

    uint32_t old = inode->size;
    int r = inode->fs->ops->resize(inode, size);

    uint32_t irq = irq_save();

    if (r == 0)
        clear_tail(obj, size < old ? size : old);

    irq_restore(irq);

    if (r == 0 && size < old)
    {
        irq = irq_save();
        vm_unmap_object(obj, pages_in(size));
        drop_pages(obj, pages_in(size));
        maybe_release_inode(obj);
        irq_restore(irq);
    }

    kmutex_unlock(&obj->lock);

    return r;
}

void object_mark_dirty(vm_object_t *obj, page_t *page)
{
    if (obj->fs && !(page->flags & PG_DIRTY))
    {
        page->flags |= PG_DIRTY;
        obj->dirty++;
    }
}

/*
 * Writes obj's dirty pages. Each is made read-only in every mapping first,
 * so the next change through one marks it dirty again. The caller keeps
 * obj alive. Sleeps.
 */
static int write_back(vm_object_t *obj)
{
    int result = 0;

    kmutex_lock(&obj->lock);

    for (uint32_t i = 0; i < obj->end && obj->dirty; i++)
    {
        uint32_t irq = irq_save();
        page_t *page = object_lookup(obj, i);

        if (!page || !(page->flags & PG_DIRTY))
        {
            irq_restore(irq);
            continue;
        }

        inode_t *inode = obj->inode;
        uint32_t offset = i * PAGE_SIZE;
        uint32_t len = offset < inode->size ? inode->size - offset : 0;

        page->flags &= ~(uint32_t)PG_DIRTY;
        obj->dirty--;
        vm_write_protect(obj, i);
        page_get(page);
        irq_restore(irq);

        if (len > PAGE_SIZE)
            len = PAGE_SIZE;

        if (len && inode->fs->ops->write(inode, offset, page_data(page), len) != (int)len)
        {
            klog("[cache] writing page %u of inode %u failed\n", i, obj->ino);
            result = -EIO;
        }

        pmm_free_frame((void *)page_phys(page));
    }

    kmutex_unlock(&obj->lock);

    return result;
}

int pagecache_sync(inode_t *inode)
{
    uint32_t irq = irq_save();
    vm_object_t *obj = pagecache_handles(inode) ? inode->object : 0;
    int result = 0;

    if (obj && obj->dirty)
    {
        object_get(obj);
        irq_restore(irq);
        result = write_back(obj);
        object_put(obj);
        return result;
    }

    irq_restore(irq);

    return result;
}

void pagecache_sync_all(void)
{
    for (;;)
    {
        uint32_t irq = irq_save();
        vm_object_t *obj = objects;

        while (obj && !obj->dirty)
            obj = obj->next;

        if (!obj)
        {
            irq_restore(irq);
            return;
        }

        object_get(obj);
        irq_restore(irq);

        write_back(obj);
        object_put(obj);
    }
}

/* ---- Giving memory back ---- */

uint32_t pagecache_page_count(void)
{
    return file_pages;
}

/* Second chance: a page looked up since the hand last passed is spared once. */
uint32_t pagecache_reclaim(uint32_t want)
{
    uint32_t frames = pmm_frame_limit();
    uint32_t freed = 0;

    for (uint64_t n = 0; n < (uint64_t)frames * 2 && freed < want && file_pages; n++)
    {
        page_t *page = &pmm_pages[clock_hand];

        if (++clock_hand >= frames)
            clock_hand = 1;

        if (!(page->flags & PG_CACHED) || (page->flags & PG_DIRTY) || page->refs != 1)
            continue;

        vm_object_t *obj = page->owner;

        if (!obj->fs)
            continue;

        if (page->flags & PG_USED)
        {
            page->flags &= ~(uint32_t)PG_USED;
            continue;
        }

        /* Its object, if now empty, goes later: this may run inside kmalloc. */
        remove_page(page);
        freed++;
    }

    return freed;
}

/* ---- The flusher ---- */

/* Frees the objects whose last page was reclaimed. */
static void sweep_objects(void)
{
    uint32_t irq = irq_save();
    vm_object_t *next;

    for (vm_object_t *obj = objects; obj; obj = next)
    {
        next = obj->next;
        maybe_free(obj);
    }

    irq_restore(irq);
}

void pagecache_kick(void)
{
    flush_now = 1;
    wait_queue_wake_all(&flush_wait);
}

static void flush_task(void)
{
    for (;;)
    {
        uint32_t irq = irq_save();

        if (!flush_now)
            wait_queue_sleep_timeout(&flush_wait, 0, FLUSH_SECONDS * PIT_HZ);

        flush_now = 0;
        irq_restore(irq);

        pagecache_sync_all();
        inode_evict_unlinked();
        sweep_objects();
    }
}

void pagecache_init(void)
{
    process_t *task = process_create_kernel(flush_task);

    if (!task)
        panic("pagecache: cannot start the flusher");

    process_set_name(task, "flushd");
    scheduler_add(task);
}
