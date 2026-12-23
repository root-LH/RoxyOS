#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/*
 * wget [-q] [-O file] [-T secs] http[s]://host[:port]/path
 * HTTP/1.0 GET, saved under the last part of the path (index.html for a
 * directory), or to file; -O - writes to standard output. Follows up to
 * five redirects (301/302/303/307/308). Anything but 2xx is an error and
 * nothing is saved. -T: give up when nothing arrives for that long
 * (default 30 s). An https:// address, given or redirected to, is handed
 * to busybox's wget: encrypted, but the server's certificate is not checked.
 * busybox is only in images made with make compat.
 */

#define MAX_REDIRECTS 5
#define HEADER_MAX    8192
#define URL_MAX       512

static int quiet;
static int timeout_s = 30;

static int usage(void)
{
    fprintf(stderr, "usage: wget [-q] [-O file] [-T secs] http[s]://host[:port]/path\n");
    return 2;
}

typedef struct
{
    char host[256];
    char port[8];
    char path[URL_MAX];
} url_t;

static int parse_url(const char *s, url_t *u)
{
    if (strncasecmp(s, "http://", 7) == 0)
        s += 7;
    else if (strstr(s, "://"))
        return -1;                      /* https and the rest */

    size_t hlen = strcspn(s, ":/?#");

    if (hlen == 0 || hlen >= sizeof(u->host))
        return -1;

    memcpy(u->host, s, hlen);
    u->host[hlen] = 0;
    s += hlen;

    strcpy(u->port, "80");

    if (*s == ':')
    {
        size_t plen = strspn(++s, "0123456789");

        if (plen == 0 || plen >= sizeof(u->port))
            return -1;

        memcpy(u->port, s, plen);
        u->port[plen] = 0;
        s += plen;
    }

    if (*s && *s != '/' && *s != '?')
        return -1;

    /* The fragment stays with the client. */
    size_t len = strcspn(s, "#");

    if (len + 2 > sizeof(u->path))
        return -1;

    /* "" and "?query" get the leading slash. */
    size_t at = *s == '/' ? 0 : 1;

    u->path[0] = '/';
    memcpy(u->path + at, s, len);
    u->path[at + len] = 0;
    return 0;
}

/* A Location header: absolute, or a path on the same server. */
static int follow(url_t *u, const char *location)
{
    if (location[0] == '/' && location[1] != '/')
    {
        if (strlen(location) >= sizeof(u->path))
            return -1;

        strcpy(u->path, location);
        return 0;
    }

    return parse_url(location, u);
}

/* Last part of the path without the query: what to save as. */
static void default_name(const url_t *u, char *out, size_t size)
{
    size_t len = strcspn(u->path, "?");
    const char *end = u->path + len;
    const char *start = end;

    while (start > u->path && start[-1] != '/')
        start--;

    len = (size_t)(end - start);

    if (len == 0 || len >= size)
    {
        snprintf(out, size, "index.html");
        return;
    }

    memcpy(out, start, len);
    out[len] = 0;
}

static int is_https(const char *s)
{
    return strncasecmp(s, "https://", 8) == 0;
}

/* Runs busybox's wget, which has TLS, in our place. Returns (1) only if it cannot be started. */
static int https_get(const char *address, const char *output)
{
    static url_t u;
    static char plain[URL_MAX + 256];
    char name[64], timeout[16];
    char *args[9];
    int n = 0;

    /* Without -O the file is named by the address as usual. */
    if (!output)
    {
        snprintf(plain, sizeof(plain), "http%s", address + 5);

        if (parse_url(plain, &u) < 0)
        {
            fprintf(stderr, "wget: %s: bad address\n", address);
            return 1;
        }

        default_name(&u, name, sizeof(name));
        output = name;
    }

    snprintf(timeout, sizeof(timeout), "%d", timeout_s);

    args[n++] = "wget";

    if (quiet)
        args[n++] = "-q";

    args[n++] = "-T";
    args[n++] = timeout;
    args[n++] = "-O";
    args[n++] = (char *)output;
    args[n++] = (char *)address;
    args[n] = 0;

#ifdef __x86_64__
    execv("/bin/busybox64", args);
#endif
    execv("/bin/busybox", args);

    if (errno == ENOENT)
        fprintf(stderr, "wget: https needs /bin/busybox, which this image lacks (make compat adds it)\n");
    else
        fprintf(stderr, "wget: /bin/busybox: %s\n", strerror(errno));

    return 1;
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

static int write_all(int fd, const char *buf, int len)
{
    while (len > 0)
    {
        int n = (int)write(fd, buf, (size_t)len);

        if (n <= 0)
            return -1;

        buf += n;
        len -= n;
    }

    return 0;
}

static int connect_to(const url_t *u)
{
    struct addrinfo hints, *res;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int err = getaddrinfo(u->host, u->port, &hints, &res);

    if (err)
    {
        fprintf(stderr, "wget: %s: %s\n", u->host, gai_strerror(err));
        return -1;
    }

    struct sockaddr_in addr;

    memcpy(&addr, res->ai_addr, sizeof(addr));
    freeaddrinfo(res);

    if (!quiet)
        fprintf(stderr, "Connecting to %s (%s):%s... ", u->host, inet_ntoa(addr.sin_addr), u->port);

    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        fprintf(stderr, "%sfailed: %s\n", quiet ? "wget: connect: " : "", strerror(errno));

        if (fd >= 0)
            close(fd);

        return -1;
    }

    if (!quiet)
        fprintf(stderr, "connected.\n");

    struct timeval tv = { timeout_s, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    return fd;
}

/*
 * Reads the status line and headers into buf (NUL-terminated). Returns
 * the header length (body bytes already read follow it, *got in all), or
 * -1.
 */
static int read_header(int fd, char *buf, int size, int *got)
{
    int n = 0;

    for (;;)
    {
        int r = (int)recv(fd, buf + n, (size_t)(size - 1 - n), 0);

        if (r <= 0)
        {
            fprintf(stderr, "wget: %s\n", r == 0 ? "connection closed before the response"
                                          : errno == EAGAIN ? "timed out" : strerror(errno));
            return -1;
        }

        n += r;
        buf[n] = 0;

        char *end = strstr(buf, "\r\n\r\n");
        int skip = 4;

        if (!end)
        {
            end = strstr(buf, "\n\n");
            skip = 2;
        }

        if (end)
        {
            *got = n;
            return (int)(end - buf) + skip;
        }

        if (n == size - 1)
        {
            fprintf(stderr, "wget: response header too long\n");
            return -1;
        }
    }
}

/* Value of header name (case ignored) in the block, copied to out; 0 if absent. */
static int header_value(const char *headers, const char *name, char *out, size_t size)
{
    size_t nlen = strlen(name);
    const char *line = strchr(headers, '\n');   /* skip the status line */

    while (line && *++line && *line != '\r' && *line != '\n')
    {
        if (strncasecmp(line, name, nlen) == 0 && line[nlen] == ':')
        {
            const char *v = line + nlen + 1;

            while (*v == ' ' || *v == '\t')
                v++;

            size_t len = strcspn(v, "\r\n");

            if (len >= size)
                len = size - 1;

            memcpy(out, v, len);
            out[len] = 0;
            return 1;
        }

        line = strchr(line, '\n');
    }

    return 0;
}

static void show_size(unsigned long n)
{
    if (n >= 10 * 1024 * 1024)
        fprintf(stderr, "%luM", n / (1024 * 1024));
    else if (n >= 10 * 1024)
        fprintf(stderr, "%luK", n / 1024);
    else
        fprintf(stderr, "%lu", n);
}

static unsigned now_ms(void)
{
    return uptime_ms();
}

static void progress(unsigned long done, long total, unsigned start_ms, int final)
{
    unsigned ms = now_ms() - start_ms;
    unsigned long rate = ms ? (unsigned long)((unsigned long long)done * 1000 / ms) : 0;

    fprintf(stderr, "\r");
    show_size(done);

    if (total >= 0)
    {
        fprintf(stderr, "/");
        show_size((unsigned long)total);
        fprintf(stderr, " (%lu%%)", total ? (unsigned long)((unsigned long long)done * 100 / (unsigned long)total) : 100);
    }

    fprintf(stderr, "  ");
    show_size(rate);
    fprintf(stderr, "B/s   %s", final ? "\n" : "");
}

int main(int argc, char **argv)
{
    const char *output = 0;
    const char *url_arg = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-q") == 0)
            quiet = 1;
        else if (strcmp(argv[i], "-O") == 0 && i + 1 < argc)
            output = argv[++i];
        else if (strcmp(argv[i], "-T") == 0 && i + 1 < argc && atoi(argv[i + 1]) > 0)
            timeout_s = atoi(argv[++i]);
        else if (argv[i][0] == '-' || url_arg)
            return usage();
        else
            url_arg = argv[i];
    }

    url_t url;

    if (!url_arg)
        return usage();

    if (is_https(url_arg))
        return https_get(url_arg, output);

    if (parse_url(url_arg, &url) < 0)
    {
        fprintf(stderr, "wget: %s: not an http:// or https:// URL\n", url_arg);
        return 1;
    }

    static char buf[HEADER_MAX];
    int fd = -1, hlen = 0, got = 0;
    long total = -1;

    for (int redirects = 0;; redirects++)
    {
        fd = connect_to(&url);

        if (fd < 0)
            return 1;

        int n = snprintf(buf, sizeof(buf),
                         "GET %s HTTP/1.0\r\n"
                         "Host: %s%s%s\r\n"
                         "User-Agent: RoxyOS-wget/1.0\r\n"
                         "Accept: */*\r\n"
                         "Connection: close\r\n"
                         "\r\n",
                         url.path, url.host,
                         strcmp(url.port, "80") ? ":" : "", strcmp(url.port, "80") ? url.port : "");

        if (n >= (int)sizeof(buf) || send_all(fd, buf, (size_t)n) < 0)
        {
            fprintf(stderr, "wget: sending the request: %s\n", strerror(errno));
            return 1;
        }

        if (!quiet)
            fprintf(stderr, "HTTP request sent, awaiting response... ");

        hlen = read_header(fd, buf, sizeof(buf), &got);

        if (hlen < 0)
            return 1;

        int status = 0;
        char reason[64] = "";

        if (sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1)
        {
            fprintf(stderr, "wget: not an HTTP response\n");
            return 1;
        }

        const char *r = strchr(buf, ' ');
        r = r ? strchr(r + 1, ' ') : 0;

        if (r)
        {
            size_t len = strcspn(r + 1, "\r\n");

            if (len >= sizeof(reason))
                len = sizeof(reason) - 1;

            memcpy(reason, r + 1, len);
            reason[len] = 0;
        }

        if (!quiet)
            fprintf(stderr, "%d %s\n", status, reason);

        char value[URL_MAX];

        if (status >= 300 && status < 400 && status != 304 &&
            header_value(buf, "Location", value, sizeof(value)))
        {
            close(fd);

            if (redirects == MAX_REDIRECTS)
            {
                fprintf(stderr, "wget: too many redirects\n");
                return 1;
            }

            if (is_https(value))
            {
                if (!quiet)
                    fprintf(stderr, "Location: %s [following]\n", value);

                return https_get(value, output);
            }

            if (follow(&url, value) < 0)
            {
                fprintf(stderr, "wget: cannot follow redirect to %s\n", value);
                return 1;
            }

            if (!quiet)
                fprintf(stderr, "Location: %s [following]\n", value);

            continue;
        }

        if (status < 200 || status >= 300)
        {
            fprintf(stderr, "wget: server returned %d %s\n", status, reason);
            return 1;
        }

        if (header_value(buf, "Content-Length", value, sizeof(value)))
            total = strtol(value, 0, 10);

        if (!quiet)
        {
            fprintf(stderr, "Length: ");

            if (total >= 0)
                fprintf(stderr, "%ld", total);
            else
                fprintf(stderr, "unspecified");

            if (header_value(buf, "Content-Type", value, sizeof(value)))
                fprintf(stderr, " [%s]", value);

            fprintf(stderr, "\n");
        }

        break;
    }

    char name[64];
    int out;

    if (!output)
    {
        default_name(&url, name, sizeof(name));
        output = name;
    }

    if (strcmp(output, "-") == 0)
    {
        out = STDOUT_FILENO;
    }
    else
    {
        out = open(output, O_WRONLY | O_CREAT | O_TRUNC);

        if (out < 0)
        {
            fprintf(stderr, "wget: %s: %s\n", output, strerror(errno));
            return 1;
        }

        if (!quiet)
            fprintf(stderr, "Saving to: '%s'\n", output);
    }

    int show = !quiet && out != STDOUT_FILENO;
    unsigned start = now_ms(), last = start;
    unsigned long done = 0;
    int status = 0;

    /* Body bytes that came with the header. */
    if (got > hlen)
    {
        if (write_all(out, buf + hlen, got - hlen) < 0)
            goto write_error;

        done = (unsigned long)(got - hlen);
    }

    static char data[8192];

    while (total < 0 || done < (unsigned long)total)
    {
        int n = (int)recv(fd, data, sizeof(data), 0);

        if (n == 0)
            break;

        if (n < 0)
        {
            fprintf(stderr, "\nwget: %s\n", errno == EAGAIN ? "timed out" : strerror(errno));
            status = 1;
            break;
        }

        if (write_all(out, data, n) < 0)
            goto write_error;

        done += (unsigned long)n;

        if (show && now_ms() - last >= 500)
        {
            last = now_ms();
            progress(done, total, start, 0);
        }
    }

    if (!status && total >= 0 && done < (unsigned long)total)
    {
        fprintf(stderr, "\nwget: connection closed at %lu of %ld bytes\n", done, total);
        status = 1;
    }

    if (show)
    {
        progress(done, total, start, 1);

        if (!status)
        {
            unsigned ms = now_ms() - start;
            fprintf(stderr, "'%s' saved [%lu bytes in %u.%03u s]\n", output, done, ms / 1000, ms % 1000);
        }
    }

    close(fd);

    if (out != STDOUT_FILENO)
        close(out);

    return status;

write_error:
    fprintf(stderr, "\nwget: %s: %s\n", output, strerror(errno));
    return 1;
}
