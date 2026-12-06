#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/*
 * httpd [-p port] [dir]: a static file server (HTTP/1.0, GET and HEAD)
 * for the files under dir (default: the current directory). A directory
 * is served as its index.html, or else as a listing. One child process
 * per connection; finished ones are collected every second.
 * `make run` forwards the host's port 8080 to port 80 here, so
 * `httpd` in RoxyOS is http://localhost:8080 on the host. Ctrl+C stops it.
 */

#define REQUEST_MAX  4096
#define REQUEST_TIMEOUT_S 10

static char root[PATH_MAX];
static char client[24];

static int usage(void)
{
    fprintf(stderr, "usage: httpd [-p port] [dir]\n");
    return 2;
}

static int send_all(int fd, const char *buf, size_t len)
{
    while (len > 0)
    {
        ssize_t n = send(fd, buf, len, 0);

        if (n <= 0)
            return -1;

        buf += n;
        len -= (size_t)n;
    }

    return 0;
}

static void log_request(const char *request_line, int status, unsigned long bytes)
{
    printf("%s \"%s\" %d %lu\n", client, request_line, status, bytes);
    fflush(stdout);
}

static const char *status_text(int status)
{
    switch (status)
    {
        case 200: return "OK";
        case 301: return "Moved Permanently";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 414: return "URI Too Long";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        default:  return "";
    }
}

static int send_header(int fd, int status, const char *type, unsigned long length, const char *extra)
{
    char h[512];
    int n = snprintf(h, sizeof(h),
                     "HTTP/1.0 %d %s\r\n"
                     "Server: RoxyOS-httpd/1.0\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %lu\r\n"
                     "%s"
                     "Connection: close\r\n"
                     "\r\n",
                     status, status_text(status), type, length, extra ? extra : "");

    return n < (int)sizeof(h) ? send_all(fd, h, (size_t)n) : -1;
}

/* A small HTML page for an error status. */
static unsigned long send_error(int fd, int status, int head)
{
    char body[256];
    int n = snprintf(body, sizeof(body),
                     "<!DOCTYPE html>\n<html><head><title>%d %s</title></head>\n"
                     "<body><h1>%d %s</h1><hr><address>RoxyOS httpd</address></body></html>\n",
                     status, status_text(status), status, status_text(status));

    send_header(fd, status, "text/html; charset=utf-8", (unsigned long)n, 0);

    if (!head)
        send_all(fd, body, (size_t)n);

    return head ? 0 : (unsigned long)n;
}

static const char *content_type(const char *path)
{
    static const struct { const char *ext, *type; } types[] =
    {
        { "html", "text/html; charset=utf-8" },  { "htm", "text/html; charset=utf-8" },
        { "txt", "text/plain; charset=utf-8" },  { "md", "text/plain; charset=utf-8" },
        { "c", "text/plain; charset=utf-8" },    { "h", "text/plain; charset=utf-8" },
        { "S", "text/plain; charset=utf-8" },    { "mk", "text/plain; charset=utf-8" },
        { "conf", "text/plain; charset=utf-8" }, { "css", "text/css" },
        { "js", "text/javascript" },             { "json", "application/json" },
        { "png", "image/png" },                  { "jpg", "image/jpeg" },
        { "jpeg", "image/jpeg" },                { "gif", "image/gif" },
        { "svg", "image/svg+xml" },              { "ico", "image/x-icon" },
        { "pdf", "application/pdf" },
    };

    const char *base = strrchr(path, '/');
    const char *dot = strrchr(base ? base : path, '.');

    if (dot)
    {
        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        {
            if (strcmp(dot + 1, types[i].ext) == 0)
                return types[i].type;
        }
    }

    /* Files without an extension here are mostly config files (hosts, Makefile) or programs. */
    if (base && (strcmp(base + 1, "hosts") == 0 || strcmp(base + 1, "resolv.conf") == 0 ||
                 strcmp(base + 1, "Makefile") == 0))
        return "text/plain; charset=utf-8";

    return "application/octet-stream";
}

static int hex_value(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/*
 * Turns the request target into a path below the root: drops the query,
 * decodes %XX, refuses NUL and "..". Returns 0, or an HTTP status.
 */
static int target_to_path(const char *target, char *path, size_t size)
{
    char decoded[PATH_MAX];
    size_t n = 0;

    if (target[0] != '/')
        return 400;

    for (const char *p = target; *p && *p != '?' && *p != '#'; p++)
    {
        int c = (unsigned char)*p;

        if (c == '%')
        {
            int hi = hex_value(p[1]), lo = hi < 0 ? -1 : hex_value(p[2]);

            if (lo < 0)
                return 400;

            c = hi * 16 + lo;
            p += 2;
        }

        if (c == 0)
            return 400;

        if (n + 1 >= sizeof(decoded))
            return 414;

        decoded[n++] = (char)c;
    }

    decoded[n] = 0;

    /* ".." as a whole path component would leave the root. */
    for (const char *p = decoded; (p = strstr(p, "..")); p += 2)
    {
        if (p[-1] == '/' && (p[2] == '/' || p[2] == 0))
            return 403;
    }

    int len = snprintf(path, size, "%s%s", strcmp(root, "/") == 0 ? "" : root, decoded);

    return len < (int)size ? 0 : 414;
}

/* Appends to a growing buffer; on failure the buffer is freed and left 0. */
typedef struct
{
    char *data;
    size_t len, cap;
} buf_t;

static void buf_add(buf_t *b, const char *s, size_t n)
{
    if (!b->data && b->cap)
        return;                         /* already failed */

    if (b->len + n + 1 > b->cap)
    {
        size_t cap = b->cap ? b->cap * 2 : 4096;

        while (cap < b->len + n + 1)
            cap *= 2;

        char *p = realloc(b->data, cap);

        if (!p)
        {
            free(b->data);
            b->data = 0;
            b->cap = 1;
            return;
        }

        b->data = p;
        b->cap = cap;
    }

    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void buf_str(buf_t *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

/* Text with HTML's special characters escaped; for href, also ' ', '%', '"' etc. percent-encoded. */
static void buf_escaped(buf_t *b, const char *s, int url)
{
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        char tmp[8];

        if (url && (c <= ' ' || c >= 0x7F || c == '%' || c == '"' || c == '#' || c == '?' ||
                    c == '<' || c == '>' || c == '&' || c == '\''))
        {
            snprintf(tmp, sizeof(tmp), "%%%02X", c);
            buf_str(b, tmp);
        }
        else if (c == '<') buf_str(b, "&lt;");
        else if (c == '>') buf_str(b, "&gt;");
        else if (c == '&') buf_str(b, "&amp;");
        else if (c == '"') buf_str(b, "&quot;");
        else buf_add(b, (const char *)&c, 1);
    }
}

typedef struct
{
    char name[NAME_MAX + 1];
    int dir;
    unsigned size;
    long mtime;
} entry_t;

static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;

    if (x->dir != y->dir)
        return y->dir - x->dir;         /* directories first */

    return strcmp(x->name, y->name);
}

/* An HTML listing of directory path (shown as url). 0 if it cannot be read. */
static char *list_directory(const char *path, const char *url, size_t *len)
{
    DIR *d = opendir(path);

    if (!d)
        return 0;

    entry_t *entries = 0;
    int count = 0, cap = 0;
    struct dirent *e;

    while ((e = readdir(d)))
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;

        if (count == cap)
        {
            cap = cap ? cap * 2 : 32;
            entry_t *p = realloc(entries, (size_t)cap * sizeof(entry_t));

            if (!p)
                break;

            entries = p;
        }

        entry_t *en = &entries[count++];
        char full[PATH_MAX];
        struct stat st;

        memset(en, 0, sizeof(*en));
        strncpy(en->name, e->d_name, NAME_MAX);
        en->dir = e->d_type == S_IFDIR;

        snprintf(full, sizeof(full), "%s/%s", strcmp(path, "/") == 0 ? "" : path, e->d_name);

        if (stat(full, &st) == 0)
        {
            en->size = st.st_size;
            en->mtime = st.st_mtime;
            en->dir = S_ISDIR(st.st_mode);
        }
    }

    closedir(d);
    qsort(entries, (size_t)count, sizeof(entry_t), entry_cmp);

    buf_t b = { 0, 0, 0 };

    buf_str(&b, "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><title>Index of ");
    buf_escaped(&b, url, 0);
    buf_str(&b, "</title>\n<style>body{font-family:monospace;margin:2em}td{padding:0 1.5em 0 0}"
                "td.n{text-align:right}</style></head>\n<body><h1>Index of ");
    buf_escaped(&b, url, 0);
    buf_str(&b, "</h1><hr>\n<table>\n");

    if (strcmp(url, "/") != 0)
        buf_str(&b, "<tr><td><a href=\"../\">../</a></td><td></td><td></td></tr>\n");

    for (int i = 0; i < count; i++)
    {
        char tmp[64];
        struct tm tm;
        time_t t = entries[i].mtime;

        buf_str(&b, "<tr><td><a href=\"");
        buf_escaped(&b, entries[i].name, 1);
        buf_str(&b, entries[i].dir ? "/\">" : "\">");
        buf_escaped(&b, entries[i].name, 0);
        buf_str(&b, entries[i].dir ? "/</a></td><td class=\"n\">-</td>" : "</a></td>");

        if (!entries[i].dir)
        {
            snprintf(tmp, sizeof(tmp), "<td class=\"n\">%u</td>", entries[i].size);
            buf_str(&b, tmp);
        }

        if (t > 0 && gmtime_r(&t, &tm))
            strftime(tmp, sizeof(tmp), "<td>%Y-%m-%d %H:%M</td>", &tm);
        else
            strcpy(tmp, "<td></td>");

        buf_str(&b, tmp);
        buf_str(&b, "</tr>\n");
    }

    buf_str(&b, "</table><hr><address>RoxyOS httpd</address></body></html>\n");
    free(entries);

    *len = b.len;
    return b.data;
}

/* Sends file path (open as fd). Returns the body bytes sent. */
static unsigned long send_file(int sock, const char *path, int head)
{
    int fd = open(path, O_RDONLY);
    struct stat st;

    if (fd < 0 || fstat(fd, &st) < 0)
    {
        if (fd >= 0)
            close(fd);

        return send_error(sock, errno == ENOENT ? 404 : 403, head);
    }

    if (send_header(sock, 200, content_type(path), st.st_size, 0) < 0 || head)
    {
        close(fd);
        return 0;
    }

    static char data[8192];
    unsigned long sent = 0;

    for (;;)
    {
        int n = (int)read(fd, data, sizeof(data));

        if (n <= 0 || send_all(sock, data, (size_t)n) < 0)
            break;

        sent += (unsigned long)n;
    }

    close(fd);
    return sent;
}

/* Reads the request (up to the blank line) and answers it. */
static void serve(int sock)
{
    static char req[REQUEST_MAX];
    int n = 0;
    char *end = 0;

    struct timeval tv = { REQUEST_TIMEOUT_S, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (!end)
    {
        int r = (int)recv(sock, req + n, sizeof(req) - 1 - (size_t)n, 0);

        if (r <= 0)
            return;                     /* closed or idle (browsers open spare connections) */

        n += r;
        req[n] = 0;
        end = strstr(req, "\r\n\r\n");

        if (!end)
            end = strstr(req, "\n\n");

        if (!end && n == (int)sizeof(req) - 1)
        {
            log_request("(request too long)", 400, send_error(sock, 400, 0));
            return;
        }
    }

    /* Request line: METHOD target HTTP/x.y */
    char line[256];
    size_t llen = strcspn(req, "\r\n");

    if (llen >= sizeof(line))
        llen = sizeof(line) - 1;

    memcpy(line, req, llen);
    line[llen] = 0;

    char method[8], target[PATH_MAX * 3], version[16];

    if (sscanf(req, "%7s %383s %15s", method, target, version) != 3 ||
        strncmp(version, "HTTP/", 5) != 0)
    {
        log_request(line, 400, send_error(sock, 400, 0));
        return;
    }

    int head = strcmp(method, "HEAD") == 0;

    if (!head && strcmp(method, "GET") != 0)
    {
        log_request(line, 501, send_error(sock, 501, 0));
        return;
    }

    char path[PATH_MAX];
    int status = target_to_path(target, path, sizeof(path));

    if (status)
    {
        log_request(line, status, send_error(sock, status, head));
        return;
    }

    struct stat st;

    if (stat(path, &st) < 0)
    {
        log_request(line, 404, send_error(sock, 404, head));
        return;
    }

    if (S_ISDIR(st.st_mode))
    {
        size_t tlen = strcspn(target, "?#");

        /* /dir -> /dir/, so relative links in the page work. */
        if (target[tlen - 1] != '/')
        {
            char extra[PATH_MAX * 3 + 32];

            snprintf(extra, sizeof(extra), "Location: %.*s/%s\r\n", (int)tlen, target, target + tlen);
            send_header(sock, 301, "text/html; charset=utf-8", 0, extra);
            log_request(line, 301, 0);
            return;
        }

        /* The directory without the trailing slash ("/" stays), and the URL it is at. */
        char dir[PATH_MAX];
        const char *url = path + (strcmp(root, "/") == 0 ? 0 : strlen(root));

        snprintf(dir, sizeof(dir), "%s", path);

        if (strlen(dir) > 1)
            dir[strlen(dir) - 1] = 0;

        char index[PATH_MAX];
        struct stat ist;

        if (snprintf(index, sizeof(index), "%s/index.html", strcmp(dir, "/") ? dir : "") <
                (int)sizeof(index) &&
            stat(index, &ist) == 0 && S_ISREG(ist.st_mode))
        {
            log_request(line, 200, send_file(sock, index, head));
            return;
        }

        size_t len;
        char *page = list_directory(dir, url, &len);

        if (!page)
        {
            log_request(line, 500, send_error(sock, 500, head));
            return;
        }

        if (send_header(sock, 200, "text/html; charset=utf-8", (unsigned long)len, 0) == 0 && !head)
            send_all(sock, page, len);

        free(page);
        log_request(line, 200, head ? 0 : (unsigned long)len);
        return;
    }

    log_request(line, 200, send_file(sock, path, head));
}

/* Closes after the response: our side first, then waits a little for the peer's FIN. */
static void finish(int sock)
{
    static char drain[512];

    shutdown(sock, SHUT_WR);

    struct timeval tv = { 1, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Reading what is left avoids the RST that closing with unread data sends. */
    while (recv(sock, drain, sizeof(drain), 0) > 0)
        ;

    close(sock);
}

static void reap(void)
{
    int status;

    while (waitpid(-1, &status, WNOHANG) > 0)
        ;
}

int main(int argc, char **argv)
{
    int port = 80;
    const char *dir = ".";

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
        {
            port = atoi(argv[++i]);

            if (port <= 0 || port > 65535)
                return usage();
        }
        else if (argv[i][0] == '-' || i + 1 < argc)
        {
            return usage();
        }
        else
        {
            dir = argv[i];
        }
    }

    struct stat st;

    if (!realpath(dir, root) || stat(root, &st) < 0 || !S_ISDIR(st.st_mode))
    {
        fprintf(stderr, "httpd: %s: not a directory\n", dir);
        return 1;
    }

    /* No trailing slash, except for "/" itself. */
    size_t rl = strlen(root);

    if (rl > 1 && root[rl - 1] == '/')
        root[rl - 1] = 0;

    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
    {
        perror("httpd: socket");
        return 1;
    }

    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0)
    {
        fprintf(stderr, "httpd: port %d: %s\n", port, strerror(errno));
        return 1;
    }

    /* accept wakes up every second, so finished children do not stay zombies (process slots). */
    struct timeval tick = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick));

    printf("httpd: serving %s on port %d (Ctrl+C to stop)\n", root, port);
    fflush(stdout);

    for (;;)
    {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int conn = accept(fd, (struct sockaddr *)&peer, &len);
        int err = errno;

        reap();

        if (conn < 0)
        {
            if (err == EAGAIN)
                continue;

            if (err == EINTR)
                break;

            fprintf(stderr, "httpd: accept: %s\n", strerror(err));
            continue;
        }

        snprintf(client, sizeof(client), "%s:%u", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        pid_t pid = fork();

        if (pid == 0)
        {
            close(fd);
            serve(conn);
            finish(conn);
            exit(0);
        }

        /* No free process slot: answer this one ourselves. */
        if (pid < 0)
        {
            serve(conn);
            finish(conn);
            continue;
        }

        close(conn);
    }

    close(fd);
    return 0;
}
