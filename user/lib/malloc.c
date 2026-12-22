#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

/* The brk system call (lib/syscall.S): the break after the call, which is addr if it moved. */
unsigned long __brk(unsigned long addr);

int brk(void *addr)
{
    if (__brk((unsigned long)addr) != (unsigned long)addr)
    {
        errno = ENOMEM;
        return -1;
    }

    return 0;
}

void *sbrk(__PTRDIFF_TYPE__ increment)
{
    unsigned long old = __brk(0);
    unsigned long want = old + (unsigned long)increment;

    if (increment == 0)
        return (void *)old;

    /* Past the top or below zero of the address space. */
    if ((increment > 0 && want < old) || (increment < 0 && want > old) ||
        __brk(want) != want)
    {
        errno = ENOMEM;
        return (void *)-1;
    }

    return (void *)old;
}

/*
 * First-fit allocator on the sbrk() heap. Blocks are kept in address order
 * (the heap only grows at the end), so neighbours in the list are
 * neighbours in memory and free blocks can be merged.
 */

typedef struct block
{
    size_t size;            /* payload bytes */
    int free;
    struct block *next;
} block_t;

#define ALIGN        (2 * sizeof(size_t))    /* 8 on i386, 16 on x86-64 (long double, SSE) */
#define HEADER       ((sizeof(block_t) + ALIGN - 1) & ~(ALIGN - 1))
#define MIN_SPLIT    16
#define GROW_MIN     4096

static block_t *head;
static block_t *tail;

static size_t align_up(size_t n)
{
    return (n + ALIGN - 1) & ~(size_t)(ALIGN - 1);
}

static void *payload(block_t *b)
{
    return (char *)b + HEADER;
}

static block_t *header_of(void *p)
{
    return (block_t *)((char *)p - HEADER);
}

/* Cuts b down to size bytes, turning the rest into a free block. */
static void split(block_t *b, size_t size)
{
    if (b->size < size + HEADER + MIN_SPLIT)
        return;

    block_t *rest = (block_t *)((char *)payload(b) + size);

    rest->size = b->size - size - HEADER;
    rest->free = 1;
    rest->next = b->next;

    b->size = size;
    b->next = rest;

    if (tail == b)
        tail = rest;
}

static block_t *grow(size_t size)
{
    size_t bytes = HEADER + size;

    if (bytes < GROW_MIN)
        bytes = GROW_MIN;

    bytes = (bytes + 4095) & ~(size_t)4095;

    void *mem = sbrk((__PTRDIFF_TYPE__)bytes);

    if (mem == (void *)-1)
        return NULL;

    block_t *b = mem;

    b->size = bytes - HEADER;
    b->free = 1;
    b->next = NULL;

    if (tail)
        tail->next = b;
    else
        head = b;

    tail = b;

    return b;
}

void *malloc(size_t size)
{
    if (size == 0)
        return NULL;

    size = align_up(size);

    block_t *b = head;

    while (b && !(b->free && b->size >= size))
        b = b->next;

    if (!b)
    {
        /* A free last block only needs to grow by the difference. */
        block_t *last = tail;
        int extend = last && last->free;
        block_t *fresh = grow(extend ? size - last->size : size);

        if (!fresh)
            return NULL;

        if (extend && (char *)payload(last) + last->size == (char *)fresh)
        {
            last->size += HEADER + fresh->size;
            last->next = NULL;
            tail = last;
            b = last;
        }
        else if (fresh->size >= size)
        {
            b = fresh;
        }
        /* Someone else moved the break in between: start a fresh block. */
        else if (!(b = grow(size)))
        {
            return NULL;
        }
    }

    split(b, size);
    b->free = 0;

    return payload(b);
}

void free(void *ptr)
{
    if (!ptr)
        return;

    header_of(ptr)->free = 1;

    /* Merge every run of adjacent free blocks. */
    for (block_t *b = head; b && b->next; )
    {
        if (b->free && b->next->free)
        {
            if (tail == b->next)
                tail = b;

            b->size += HEADER + b->next->size;
            b->next = b->next->next;
        }
        else
        {
            b = b->next;
        }
    }
}

void *calloc(size_t count, size_t size)
{
    if (size && count > (size_t)-1 / size)
        return NULL;

    void *p = malloc(count * size);

    if (p)
        memset(p, 0, count * size);

    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);

    if (size == 0)
    {
        free(ptr);
        return NULL;
    }

    block_t *b = header_of(ptr);

    if (b->size >= size)
        return ptr;

    void *p = malloc(size);

    if (p)
    {
        memcpy(p, ptr, b->size);
        free(ptr);
    }

    return p;
}
