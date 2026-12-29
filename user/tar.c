#include <ctype.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include "gz.h"
#include "options.h"
#include "walk.h"

/*
 * tar c|x|t [-f archive] [options] [file...]: many files in one.
 *   c  makes an archive of the files and what is in the directories
 *   x  takes the files out (all, or the named ones and what is below them)
 *   t  lists them
 *   -f  the archive; without it, or with -, standard input or output
 *   -z  compressed with gzip (noticed by itself when reading); -a if the name ends in .gz or .tgz
 *   -v  names the files, -vv (t: -v) with their details
 *   -C dir  what follows is relative to dir
 *   -O  the contents to standard output; -k keeps files that are there; -m leaves the time at now
 *   --exclude=pattern, --strip-components=n (leaves out the first n directories of the names)
 * The dash is optional in the first word (tar xzf a.tgz).
 *
 * Writes the POSIX ustar format, with GNU's extra entries for names that do
 * not fit; reads both and pax. RoxyOS has no links: a hard link is
 * extracted as a copy, a symbolic one is skipped with a message.
 */

#define BLOCK  512
#define RECORD (20 * BLOCK)     /* archives are a multiple of this long */

typedef struct
{
    char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], checksum[8];
    char type, link[100];
    char magic[8];              /* "ustar\0" "00", or GNU's "ustar  " */
    char user[32], group[32], major[8], minor[8];
    char prefix[155], pad[12];
} header_t;

/* An entry as it was read */
typedef struct
{
    char *name, *link;
    int type;
    unsigned int mode;
    unsigned long long size;
    long long mtime;
    char user[33], group[33];
} entry_t;

typedef struct
{
    char *text;
    int is_dir;                 /* the argument of a -C */
    int used;
} operand_t;

static int action, verbose, compress, to_stdout, keep_old, no_time;
static long strip;
static const char *archive = "-";
static operand_t *operands;
static int operand_count;
static const char **excludes;
static int exclude_count;
static int status;

static int fd;                  /* the archive */
static struct stat archive_stat;

static void problem(const char *name, const char *why)
{
    fflush(stdout);
    fprintf(stderr, "tar: %s: %s\n", name, why);
    status = 2;
}

static void die(const char *name, const char *why)
{
    problem(name, why);
    exit(2);
}

/*
 * Whether a pattern of --exclude matches name, or a directory it is in: any
 * run of its parts that starts at the beginning or after a '/'.
 */
static int excluded(const char *name)
{
    char *copy = exclude_count ? xstrdup(name) : NULL;
    int found = 0;

    for (int i = 0; i < exclude_count && !found; i++)
    {
        for (char *start = copy; start && !found; start = strchr(start, '/'))
        {
            start += *start == '/';

            for (char *end = start; !found; end++)
            {
                end += strcspn(end, "/");

                char c = *end;

                *end = '\0';
                found = *start && fnmatch(excludes[i], start, 0) == 0;
                *end = c;

                if (!c)
                    break;
            }
        }
    }

    free(copy);
    return found;
}

/* "drwxr-xr-x root/root  123 2026-12-29 10:00 name" */
static void show(FILE *out, const entry_t *e, int details)
{
    static int width = 19;      /* of owner and size; grows with the longest so far */

    if (details)
    {
        static const char letters[] = "hlcbdp";
        long long secs = e->mtime < 0 ? 0 : e->mtime;
        time_t when = (time_t)secs;
        char bits[] = "-rwxrwxrwx", date[32], size[24];
        int len;

        if (e->type >= '1' && e->type <= '6')
            bits[0] = letters[e->type - '1'];

        for (int i = 0; i < 9; i++)
        {
            if (!(e->mode >> (8 - i) & 1))
                bits[i + 1] = '-';
        }

        strftime(date, sizeof(date), "%Y-%m-%d %H:%M", localtime(&when));
        sprintf(size, "%llu", e->size);
        len = (int)(strlen(e->user) + strlen(e->group) + strlen(size)) + 2;

        if (len > width)
            width = len;

        fprintf(out, "%s %s/%s %*s %s ", bits, e->user, e->group, width - len + (int)strlen(size), size, date);
    }

    fputs(e->name, out);

    if (details && e->type == '2')
        fprintf(out, " -> %s", e->link);
    else if (details && e->type == '1')
        fprintf(out, " link to %s", e->link);

    fputc('\n', out);
}

/* The sum of the header's bytes, with the checksum itself taken as spaces. */
static unsigned int checksum(const header_t *h)
{
    const unsigned char *p = (const unsigned char *)h;
    unsigned int sum = 8 * ' ';

    for (size_t i = 0; i < sizeof(*h); i++)
    {
        if (i < offsetof(header_t, checksum) || i >= offsetof(header_t, type))
            sum += p[i];
    }

    return sum;
}

/* ------------------------------------------------------------------ */
/* Writing                                                             */
/* ------------------------------------------------------------------ */

static unsigned char record[RECORD];
static size_t record_len;
static gz_writer_t writer;

static int write_archive(void *arg, const void *buf, size_t size)
{
    const char *p = buf;

    (void)arg;

    while (size > 0)
    {
        ssize_t n = write(fd, p, size);

        if (n <= 0)
            die(archive, strerror(errno));

        p += n;
        size -= (size_t)n;
    }

    return 0;
}

static void flush_record(void)
{
    if (compress)
        gz_write(&writer, record, RECORD);
    else
        write_archive(NULL, record, RECORD);

    record_len = 0;
}

/* Adds size bytes, then zeros up to the end of a block. */
static void add(const void *data, size_t size)
{
    const char *p = data;

    while (size > 0)
    {
        size_t n = RECORD - record_len < size ? RECORD - record_len : size;

        memcpy(record + record_len, p, n);
        record_len += n;
        p += n;
        size -= n;

        if (size == 0 && record_len % BLOCK)
        {
            n = BLOCK - record_len % BLOCK;
            memset(record + record_len, 0, n);
            record_len += n;
        }

        if (record_len == RECORD)
            flush_record();
    }
}

static void add_header(header_t *h)
{
    snprintf(h->checksum, sizeof(h->checksum), "%06o", checksum(h));
    h->checksum[7] = ' ';
    add(h, sizeof(*h));
}

static void octal(char *field, int size, unsigned long long value)
{
    snprintf(field, (size_t)size, "%0*llo", size - 1, value);
}

static void add_entry(const char *name, const struct stat *st)
{
    header_t h;
    size_t len = strlen(name);

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, "ustar\0" "00", 8);

    if (len <= sizeof(h.name))
        memcpy(h.name, name, len);
    else
    {
        /* The first part of a longer name goes into prefix, if there is a '/' in the right place. */
        const char *slash = name + len - sizeof(h.name) - 1;

        while (*slash && *slash != '/')
            slash++;

        if (*slash && slash[1] && slash > name && (size_t)(slash - name) <= sizeof(h.prefix))
        {
            memcpy(h.prefix, name, (size_t)(slash - name));
            memcpy(h.name, slash + 1, strlen(slash + 1));
        }
        else
        {
            header_t l;

            memset(&l, 0, sizeof(l));
            strcpy(l.name, "././@LongLink");
            octal(l.mode, 8, 0);
            octal(l.uid, 8, 0);
            octal(l.gid, 8, 0);
            octal(l.size, 12, len + 1);
            octal(l.mtime, 12, 0);
            l.type = 'L';
            memcpy(l.magic, "ustar  ", 8);
            add_header(&l);
            add(name, len + 1);
            memcpy(h.name, name, sizeof(h.name));
        }
    }

    octal(h.mode, 8, st->st_mode & 07777);
    octal(h.uid, 8, st->st_uid & 07777777);
    octal(h.gid, 8, st->st_gid & 07777777);
    octal(h.size, 12, S_ISDIR(st->st_mode) ? 0 : st->st_size);
    octal(h.mtime, 12, (unsigned long long)st->st_mtime);
    h.type = S_ISDIR(st->st_mode) ? '5' : '0';

    if (st->st_uid == 0)
        strcpy(h.user, "root");
    if (st->st_gid == 0)
        strcpy(h.group, "root");

    octal(h.major, 8, 0);
    octal(h.minor, 8, 0);
    add_header(&h);

    if (verbose)
    {
        entry_t e = { .name = (char *)name, .type = h.type, .mode = st->st_mode & 0777, .mtime = st->st_mtime };

        e.size = S_ISDIR(st->st_mode) ? 0 : st->st_size;
        strcpy(e.user, h.user);
        strcpy(e.group, h.group);

        if (!*e.user)
            sprintf(e.user, "%u", (unsigned int)st->st_uid);
        if (!*e.group)
            sprintf(e.group, "%u", (unsigned int)st->st_gid);

        show(strcmp(archive, "-") == 0 ? stderr : stdout, &e, verbose > 1);
    }
}

/* The contents of a file: exactly size bytes, whatever happens to it meanwhile. */
static void add_contents(int in, const char *path, unsigned long long size)
{
    static char buf[16 * BLOCK];

    while (size > 0)
    {
        size_t want = size < sizeof(buf) ? (size_t)size : sizeof(buf), have = 0;
        ssize_t n = 1;

        while (have < want && (n = read(in, buf + have, want - have)) > 0)
            have += (size_t)n;

        if (have < want)
        {
            if (n < 0)
                problem(path, strerror(errno));
            else
            {
                fprintf(stderr, "tar: %s: file became shorter, filled with zeros\n", path);
                status = status ? status : 1;
            }

            memset(buf + have, 0, want - have);
        }

        add(buf, want);
        size -= want;

        while (n <= 0 && size > 0)
        {
            want = size < sizeof(buf) ? (size_t)size : sizeof(buf);
            memset(buf, 0, want);
            add(buf, want);
            size -= want;
        }
    }
}

/* name without what would take it out of the directory it is extracted in */
static const char *safe_name(const char *name)
{
    static int told;
    const char *p = name;

    for (const char *s = name; *s; s += strcspn(s, "/"), s += strspn(s, "/"))
    {
        if (strncmp(s, "..", 2) == 0 && (s[2] == '/' || !s[2]))
            p = s + 2;
    }

    p += strspn(p, "/");

    if (p != name && !told++)
        fprintf(stderr, "tar: removing leading '%.*s' from names\n", (int)(p - name), name);

    return *p ? p : ".";
}

static void add_tree(const char *path)
{
    struct stat st;

    if (excluded(path))
        return;

    if (lstat(path, &st) != 0)
    {
        problem(path, strerror(errno));
        return;
    }

    if (S_ISDIR(st.st_mode))
    {
        char *dir = join_path(safe_name(path), "");
        char **names = is_real_dir(path, &st) ? read_names(path) : NULL;

        add_entry(dir, &st);
        free(dir);

        if (!names)
            status = 2;

        for (int i = 0; names && names[i]; i++)
        {
            char *name = join_path(path, names[i]);

            add_tree(name);
            free(name);
            free(names[i]);
        }

        free(names);
        return;
    }

    if (!S_ISREG(st.st_mode))
    {
        problem(path, "not a file or directory, left out");
        return;
    }

    if (st.st_dev == archive_stat.st_dev && st.st_ino == archive_stat.st_ino)
    {
        fprintf(stderr, "tar: %s: is the archive, left out\n", path);
        return;
    }

    int in = open(path, O_RDONLY);

    if (in < 0)
    {
        problem(path, strerror(errno));
        return;
    }

    add_entry(safe_name(path), &st);
    add_contents(in, path, st.st_size);
    close(in);
}

static void create(void)
{
    int files = 0;

    for (int i = 0; i < operand_count; i++)
        files += !operands[i].is_dir;

    if (!files)
        die("no files given", "an empty archive is not made");

    if (strcmp(archive, "-") == 0)
    {
        fd = STDOUT_FILENO;

        if (isatty(fd))
            die("standard output", "is the terminal (use -f archive)");
    }
    else if ((fd = open(archive, O_WRONLY | O_CREAT | O_TRUNC, 0666)) < 0)
        die(archive, strerror(errno));

    /* A device or a pipe is not something that could be in the archive. */
    if (fstat(fd, &archive_stat) != 0 || !S_ISREG(archive_stat.st_mode))
        archive_stat.st_ino = archive_stat.st_dev = (__typeof__(archive_stat.st_dev))-1;

    if (compress)
        gz_begin(&writer, 6, NULL, 0, write_archive, NULL);

    for (int i = 0; i < operand_count; i++)
    {
        char *path = operands[i].text;

        if (operands[i].is_dir)
        {
            if (chdir(path) != 0)
                die(path, strerror(errno));

            continue;
        }

        /* "dir/" is dir */
        for (size_t len = strlen(path); len > 1 && path[len - 1] == '/'; )
            path[--len] = '\0';

        add_tree(path);
    }

    /* Two blocks of zeros, and more to the end of the record */
    static const char zeros[2 * BLOCK];

    add(zeros, sizeof(zeros));

    if (record_len > 0)
    {
        memset(record + record_len, 0, RECORD - record_len);
        flush_record();
    }

    if (compress)
        gz_end(&writer);

    if (close(fd) != 0)
        die(archive, strerror(errno));
}

/* ------------------------------------------------------------------ */
/* Reading                                                             */
/* ------------------------------------------------------------------ */

static gz_reader_t reader;
static unsigned char first[2];  /* read to see whether the archive is compressed */
static size_t first_len, first_used;

static long read_archive(void *arg, void *buf, size_t size)
{
    (void)arg;

    if (first_used < first_len)
    {
        *(unsigned char *)buf = first[first_used++];
        return 1;
    }

    ssize_t n = read(fd, buf, size);

    if (n < 0)
        die(archive, strerror(errno));

    return n;
}

/* The next block, or NULL at the end of the archive. */
static const char *next_block(void)
{
    static char buf[RECORD];
    static size_t len, pos;

    if (pos == len)
    {
        long n;

        pos = len = 0;

        if (compress)
        {
            n = gz_read(&reader, buf, sizeof(buf));

            if (n < 0)
                die(archive, reader.error);

            len = (size_t)n;
        }
        else
        {
            while (len < sizeof(buf) && (n = read_archive(NULL, buf + len, sizeof(buf) - len)) > 0)
                len += (size_t)n;
        }

        if (len == 0)
            return NULL;

        /* Cut off in the middle of a block: the rest of it is missing. */
        if (len % BLOCK)
        {
            if (len < BLOCK)
                die(archive, "this does not look like a tar archive");

            len -= len % BLOCK;
        }
    }

    pos += BLOCK;
    return buf + pos - BLOCK;
}

static const char *need_block(void)
{
    const char *b = next_block();

    if (!b)
        die(archive, "unexpected end of the archive");

    return b;
}

/* An octal number, or a binary one (GNU, for what does not fit) */
static long long number(const char *field, int size)
{
    long long value = 0;

    if (*field & 0x80)
    {
        value = *field & 0x40 ? -1 : 0;
        value = value * 64 + (*field & 0x3f);

        for (int i = 1; i < size; i++)
            value = (long long)((unsigned long long)value << 8 | (unsigned char)field[i]);

        return value;
    }

    while (size > 0 && *field == ' ')
        field++, size--;

    for (; size > 0 && *field >= '0' && *field <= '7'; field++, size--)
        value = value * 8 + (*field - '0');

    return value;
}

/* The contents of an entry that says something about the next one (malloc'ed, NUL-terminated) */
static char *read_text(unsigned long long size)
{
    if (size > 1024 * 1024)
        die(archive, "damaged archive");

    char *text = xrealloc(NULL, (size_t)size + 1);

    for (size_t done = 0; done < size; done += BLOCK)
        memcpy(text + done, need_block(), size - done < BLOCK ? (size_t)size - done : BLOCK);

    text[size] = '\0';
    return text;
}

static void skip(unsigned long long size)
{
    for (unsigned long long done = 0; done < size; done += BLOCK)
        need_block();
}

static void replace(char **p, char *text)
{
    free(*p);
    *p = text;
}

/* The records "<length> <key>=<value>\n" of a pax header that matter here */
static void read_pax(char *text, size_t size, entry_t *e, int *has_size, int *has_mtime)
{
    char *end = text + size;

    while (text < end)
    {
        char *key, *value;
        long len = strtol(text, &key, 10);

        if (len <= 0 || len > end - text || *key != ' ' || text[len - 1] != '\n')
            die(archive, "damaged archive");

        text[len - 1] = '\0';
        key++;
        value = strchr(key, '=');

        if (!value)
            die(archive, "damaged archive");

        *value++ = '\0';

        if (strcmp(key, "path") == 0)
            replace(&e->name, xstrdup(value));
        else if (strcmp(key, "linkpath") == 0)
            replace(&e->link, xstrdup(value));
        else if (strcmp(key, "size") == 0)
            e->size = strtoull(value, NULL, 10), *has_size = 1;
        else if (strcmp(key, "mtime") == 0)
            e->mtime = strtoll(value, NULL, 10), *has_mtime = 1;

        text += len;
    }
}

/* A field that ends with a NUL or where it is full (malloc'ed) */
static char *field_text(const char *field, size_t size)
{
    char *text = xrealloc(NULL, size + 1);

    snprintf(text, size + 1, "%.*s", (int)strnlen(field, size), field);
    return text;
}

/* Reads the next header into e. Returns 0 at the end. */
static int next_entry(entry_t *e)
{
    static int entries;
    int has_size = 0, has_mtime = 0;

    free(e->name);
    free(e->link);
    memset(e, 0, sizeof(*e));

    for (;;)
    {
        const char *block = next_block();
        header_t h;

        if (!block)
        {
            if (!entries)
                die(archive, "this does not look like a tar archive");

            return 0;
        }

        memcpy(&h, block, sizeof(h));

        /* The end, unless it is an archive that never began */
        if (checksum(&h) == 8 * ' ')
            return 0;

        if (number(h.checksum, 8) != checksum(&h))
            die(archive, entries ? "damaged archive" : "this does not look like a tar archive");

        entries = 1;

        unsigned long long size = (unsigned long long)number(h.size, 12);

        if (h.type == 'L' || h.type == 'K')
        {
            replace(h.type == 'L' ? &e->name : &e->link, read_text(size));
            continue;
        }

        if (h.type == 'x')
        {
            char *text = read_text(size);

            read_pax(text, (size_t)size, e, &has_size, &has_mtime);
            free(text);
            continue;
        }

        if (h.type == 'g')
        {
            skip(size);
            continue;
        }

        if (!e->name)
        {
            e->name = field_text(h.name, sizeof(h.name));

            /* GNU's older format has other things where ustar has the prefix. */
            if (memcmp(h.magic, "ustar", 6) == 0 && h.prefix[0])
            {
                char *prefix = field_text(h.prefix, sizeof(h.prefix));

                replace(&e->name, join_path(prefix, e->name));
                free(prefix);
            }
        }

        if (!e->link)
            e->link = field_text(h.link, sizeof(h.link));

        if (!has_size)
            e->size = size;
        if (!has_mtime)
            e->mtime = number(h.mtime, 12);

        e->mode = (unsigned int)number(h.mode, 8);
        e->type = h.type ? h.type : '0';

        if (memcmp(h.magic, "ustar", 5) == 0)
        {
            snprintf(e->user, sizeof(e->user), "%.32s", h.user);
            snprintf(e->group, sizeof(e->group), "%.32s", h.group);
        }

        if (!*e->user)
            sprintf(e->user, "%llu", (unsigned long long)number(h.uid, 8) & 0xffffffff);
        if (!*e->group)
            sprintf(e->group, "%llu", (unsigned long long)number(h.gid, 8) & 0xffffffff);

        /* The oldest archives have no type for directories. */
        size_t len = strlen(e->name);

        if (e->type == '0' && len > 0 && e->name[len - 1] == '/')
            e->type = '5';

        /* These have no contents, whatever size says (of a link, that of the other file). */
        if (e->type >= '1' && e->type <= '6')
            e->size = 0;

        return 1;
    }
}

/* Whether the command line asks for name: all, or it is named, or in a directory that is. */
static int wanted(const char *name)
{
    int files = 0, found = 0;

    for (int i = 0; i < operand_count; i++)
    {
        const char *want = operands[i].text;
        size_t len = strlen(want);

        if (operands[i].is_dir)
            continue;

        while (len > 1 && want[len - 1] == '/')
            len--;

        files++;

        if (strncmp(name, want, len) == 0 && (!name[len] || name[len] == '/'))
            found = operands[i].used = 1;
    }

    return !files || found;
}

/* name without its first directories (--strip-components), NULL if nothing is left */
static const char *stripped(const char *name)
{
    name += strspn(name, "/");

    for (long n = strip; n > 0; n--)
    {
        name += strcspn(name, "/");
        name += strspn(name, "/");
    }

    return *name ? name : NULL;
}

/* Whether a part of name is "..": then it could be anywhere. */
static int leads_out(const char *name)
{
    for (; *name; name += strcspn(name, "/"), name += strspn(name, "/"))
    {
        if (strncmp(name, "..", 2) == 0 && (name[2] == '/' || !name[2]))
            return 1;
    }

    return 0;
}

/* Makes the directories path is in. */
static void make_parents(char *path)
{
    for (char *p = path + 1; *p && (p = strchr(p, '/')); p++)
    {
        *p = '\0';
        mkdir(path, 0777);
        *p = '/';
    }
}

/* Creates path for writing, in place of the file that is there. -1 + errno */
static int create_file(char *path, unsigned int mode)
{
    const int flags = O_WRONLY | O_CREAT | O_EXCL;
    int out = open(path, flags, mode & 0777);

    if (out < 0 && errno == ENOENT)
    {
        make_parents(path);
        out = open(path, flags, mode & 0777);
    }

    /* A directory stays, and unlink says so. */
    if (out < 0 && errno == EEXIST && !keep_old && unlink(path) == 0)
        out = open(path, flags, mode & 0777);

    return out;
}

static void set_time(const char *path, long long mtime)
{
    struct timeval times[2] = { { (time_t)mtime, 0 }, { (time_t)mtime, 0 } };

    if (!no_time)
        utimes(path, times);
}

/* Writes size bytes of the archive to out (-1: nowhere). Returns 0, or -1 + errno if that failed. */
static int extract_contents(int out, unsigned long long size)
{
    int error = 0;

    for (; size > 0; size -= size < BLOCK ? size : BLOCK)
    {
        const char *p = need_block();
        size_t len = size < BLOCK ? (size_t)size : BLOCK;

        while (len > 0 && out >= 0 && !error)
        {
            ssize_t n = write(out, p, len);

            if (n <= 0)
                error = errno ? errno : ENOSPC;
            else
                p += n, len -= (size_t)n;
        }
    }

    errno = error;
    return error ? -1 : 0;
}

/* A hard link becomes a copy of the file extracted before. Returns 0, or -1 after a message. */
static int extract_link(char *path, const entry_t *e)
{
    static char buf[4096];
    const char *target = stripped(e->link);
    struct stat st, there;
    ssize_t n = 0;

    if (!target || leads_out(target))
    {
        problem(e->link, "link to a file outside, left out");
        return -1;
    }

    int in = open(target, O_RDONLY);

    if (in < 0 || fstat(in, &st) != 0)
    {
        problem(target, strerror(errno));
        return -1;
    }

    /* Extracted over a real link: it is the same file already. */
    if (stat(path, &there) == 0 && there.st_ino == st.st_ino && there.st_dev == st.st_dev)
    {
        close(in);
        return 0;
    }

    int out = create_file(path, e->mode);

    if (out < 0)
    {
        problem(path, strerror(errno));
        close(in);
        return -1;
    }

    while ((n = read(in, buf, sizeof(buf))) > 0)
    {
        if (write(out, buf, (size_t)n) != n)
        {
            n = -1;
            break;
        }
    }

    if (n < 0)
        problem(path, strerror(errno));

    close(in);
    close(out);
    return n < 0 ? -1 : 0;
}

/* Directories get their times last: putting files into them changes them. */
static struct { char *path; long long mtime; } *dirs;
static size_t dir_count, dir_room;

static void extract_dir(char *path, const entry_t *e)
{
    struct stat st;
    size_t len = strlen(path);

    while (len > 1 && path[len - 1] == '/')
        path[--len] = '\0';

    make_parents(path);

    if (mkdir(path, (e->mode & 0777) | 0700) != 0 && (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)))
    {
        problem(path, strerror(errno == EEXIST ? ENOTDIR : errno));
        return;
    }

    if (dir_count == dir_room)
    {
        dir_room = dir_room ? 2 * dir_room : 16;
        dirs = xrealloc(dirs, dir_room * sizeof(*dirs));
    }

    dirs[dir_count].path = xstrdup(path);
    dirs[dir_count++].mtime = e->mtime;
}

static void extract(const entry_t *e)
{
    const char *name = stripped(e->name);

    if (!name)
    {
        skip(e->size);
        return;
    }

    if (verbose)
        show(to_stdout ? stderr : stdout, e, verbose > 1);

    if (to_stdout)
    {
        fflush(stdout);

        if (extract_contents(STDOUT_FILENO, e->size) != 0)
            die("standard output", strerror(errno));

        return;
    }

    if (leads_out(name))
    {
        problem(e->name, "leads out of the directory, left out");
        skip(e->size);
        return;
    }

    char *path = xstrdup(name);

    if (e->type == '5')
        extract_dir(path, e);
    else if (e->type == '1')
    {
        if (extract_link(path, e) == 0)
            set_time(path, e->mtime);
    }
    else if (e->type >= '2' && e->type <= '6')
        problem(path, e->type == '2' ? "symbolic link, left out" : "special file, left out");
    else
    {
        int out = create_file(path, e->mode);

        if (out < 0)
            problem(path, strerror(errno));

        if (extract_contents(out, e->size) != 0)
            problem(path, strerror(errno));

        if (out >= 0)
        {
            if (close(out) != 0)
                problem(path, strerror(errno));

            set_time(path, e->mtime);
        }
    }

    free(path);
}

static void read_all(void)
{
    static entry_t e;
    long n = 1;

    if (strcmp(archive, "-") == 0)
        fd = STDIN_FILENO;
    else if ((fd = open(archive, O_RDONLY)) < 0)
        die(archive, strerror(errno));

    while (first_len < 2 && (n = read(fd, first + first_len, 2 - first_len)) > 0)
        first_len += (size_t)n;

    if (n < 0)
        die(archive, strerror(errno));

    if (first_len == 2 && first[0] == 0x1f && first[1] == 0x8b)
        compress = 1;

    if (compress)
        gz_open(&reader, read_archive, NULL);

    for (int i = 0; i < operand_count; i++)
    {
        if (operands[i].is_dir && chdir(operands[i].text) != 0)
            die(operands[i].text, strerror(errno));
    }

    while (next_entry(&e))
    {
        if (!wanted(e.name) || excluded(e.name))
            skip(e.size);
        else if (action == 'x')
            extract(&e);
        else
        {
            show(stdout, &e, verbose);
            skip(e.size);
        }
    }

    /* The checksum of gzip data comes after the zeros, and what writes into a pipe should not die of them. */
    if (compress || strcmp(archive, "-") == 0)
    {
        while (next_block())
            ;
    }

    while (dir_count-- > 0)
        set_time(dirs[dir_count].path, dirs[dir_count].mtime);

    for (int i = 0; i < operand_count; i++)
    {
        if (!operands[i].is_dir && !operands[i].used)
            problem(operands[i].text, "not found in the archive");
    }
}

/* ------------------------------------------------------------------ */
/* Command line                                                        */
/* ------------------------------------------------------------------ */

#define LETTERS "cxtzavkmOphof:C:X:S:"

/* "tar xzfC a.tgz dir" is "tar -x -z -f a.tgz -C dir". */
static char **dash_options(int *argc, char **argv)
{
    char **out = xrealloc(NULL, ((size_t)*argc + strlen(argv[1]) + 1) * sizeof(char *));
    int n = 0, used = 2;

    out[n++] = argv[0];

    for (const char *p = argv[1]; *p; p++)
    {
        const char *known = strchr(LETTERS, *p);
        char *word = xrealloc(NULL, 3);

        sprintf(word, "-%c", *p);
        out[n++] = word;

        if (known && known[1] == ':' && used < *argc)
            out[n++] = argv[used++];
    }

    while (used < *argc)
        out[n++] = argv[used++];

    out[n] = NULL;
    *argc = n;
    return out;
}

static int usage(void)
{
    fprintf(stderr, "Usage: tar c|x|t [-zavkmO] [-f archive] [-C dir] [--exclude=pattern]\n"
                    "           [--strip-components=n] [file...]\n");
    return 2;
}

int main(int argc, char **argv)
{
    static const long_option_t long_options[] =
    {
        { "create", 'c', 0 }, { "extract", 'x', 0 }, { "get", 'x', 0 }, { "list", 't', 0 },
        { "file", 'f', 1 }, { "gzip", 'z', 0 }, { "auto-compress", 'a', 0 }, { "verbose", 'v', 0 },
        { "directory", 'C', 1 }, { "to-stdout", 'O', 0 }, { "keep-old-files", 'k', 0 }, { "touch", 'm', 0 },
        { "exclude", 'X', 1 }, { "strip-components", 'S', 1 }, { NULL, 0, 0 },
    };
    int c, by_name = 0;

    start("tar");

    if (argc < 2)
        return usage();

    shorten_options(argv, long_options);

    if (argv[1][0] != '-')
        argv = dash_options(&argc, argv);

    operands = xrealloc(NULL, (size_t)argc * sizeof(*operands));
    excludes = xrealloc(NULL, (size_t)argc * sizeof(*excludes));

    while ((c = next_word(argc, argv, LETTERS)) != -1)
    {
        switch (c)
        {
            case 1:
            case 'C': operands[operand_count++] = (operand_t){ optarg, c == 'C', 0 }; break;
            case 'c':
            case 'x':
            case 't':
                if (action && action != c)
                    return usage();
                action = c;
                break;
            case 'f': archive = optarg; break;
            case 'z': compress = 1; break;
            case 'a': by_name = 1; break;
            case 'v': verbose++; break;
            case 'k': keep_old = 1; break;
            case 'm': no_time = 1; break;
            case 'O': to_stdout = 1; break;
            case 'X': excludes[exclude_count++] = optarg; break;
            case 'S': strip = number_arg(optarg, 1000); break;
            case 'p':
            case 'h':
            case 'o': break;    /* permissions, links, owners: there are none */
            default:  return usage();
        }
    }

    if (!action)
        return usage();

    if (by_name)
    {
        size_t len = strlen(archive);

        compress |= (len > 3 && strcmp(archive + len - 3, ".gz") == 0) ||
                    (len > 4 && strcmp(archive + len - 4, ".tgz") == 0);
    }

    if (action == 'c')
        create();
    else
        read_all();

    return finish(status);
}
