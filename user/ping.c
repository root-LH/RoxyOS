#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/*
 * ping [-c count] [-s size] [-t ttl] [-W seconds] host (address or name)
 * ICMP echo through a raw socket: we send echo requests and read every
 * ICMP datagram that arrives (with its IP header), keeping our replies.
 */

#define ICMP_ECHO_REPLY   0
#define ICMP_UNREACH      3
#define ICMP_ECHO         8
#define ICMP_TIME_EXCEEDED 11

static uint16_t checksum(const void *data, int len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;

    for (; len > 1; len -= 2, p += 2)
        sum += (uint32_t)((p[0] << 8) | p[1]);

    if (len)
        sum += (uint32_t)p[0] << 8;

    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);

    return (uint16_t)~sum;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static const char *unreach_text(int type, int code)
{
    static const char *const codes[] =
    {
        "Destination Net Unreachable", "Destination Host Unreachable",
        "Destination Protocol Unreachable", "Destination Port Unreachable",
        "Frag needed and DF set",
    };

    if (type == ICMP_TIME_EXCEEDED)
        return "Time to live exceeded";

    return code >= 0 && code < 5 ? codes[code] : "Destination Unreachable";
}

static int usage(void)
{
    fprintf(stderr, "usage: ping [-c count] [-s size] [-t ttl] [-W seconds] host\n");
    return 2;
}

int main(int argc, char **argv)
{
    int count = 4, size = 56, ttl = 0, wait_s = 2;
    const char *host = 0;

    for (int i = 1; i < argc; i++)
    {
        if (argv[i][0] == '-' && argv[i][1] && !argv[i][2] && i + 1 < argc)
        {
            int v = atoi(argv[++i]);

            switch (argv[i - 1][1])
            {
                case 'c': count = v; break;
                case 's': size = v; break;
                case 't': ttl = v; break;
                case 'W': wait_s = v; break;
                default:  return usage();
            }
        }
        else if (!host)
            host = argv[i];
        else
            return usage();
    }

    struct sockaddr_in dst;

    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;

    /* Up to the largest ICMP message; above 1472 bytes it goes out in IP fragments. */
    if (!host || count < 1 || size < 4 || size > 65507 || wait_s < 1)
        return usage();

    /* A name: /etc/hosts or DNS. */
    if (!inet_aton(host, &dst.sin_addr))
    {
        struct hostent *he = gethostbyname(host);

        if (!he)
        {
            fprintf(stderr, "ping: %s: %s\n", host, hstrerror(h_errno));
            return 2;
        }

        memcpy(&dst.sin_addr, he->h_addr, sizeof(dst.sin_addr));
    }

    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);

    if (fd < 0)
    {
        perror("ping: socket");
        return 2;
    }

    if (ttl && setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) != 0)
    {
        perror("ping: ttl");
        return 2;
    }

    uint16_t id = (uint16_t)getpid();
    uint8_t *packet = malloc(8 + size);
    int reply_size = size + 8 + 60;
    uint8_t *reply = malloc((size_t)reply_size);
    int received = 0, errors = 0;
    unsigned int rtt_min = ~0u, rtt_max = 0, rtt_sum = 0;

    printf("PING %s (%s): %d data bytes\n", host, inet_ntoa(dst.sin_addr), size);

    for (int seq = 1; seq <= count; seq++)
    {
        unsigned int sent_at = uptime_ms();

        packet[0] = ICMP_ECHO;
        packet[1] = 0;
        packet[2] = packet[3] = 0;
        packet[4] = (uint8_t)(id >> 8);
        packet[5] = (uint8_t)id;
        packet[6] = (uint8_t)(seq >> 8);
        packet[7] = (uint8_t)seq;

        for (int i = 0; i < size; i++)
            packet[8 + i] = (uint8_t)(0x10 + i);

        uint16_t sum = checksum(packet, 8 + size);
        packet[2] = (uint8_t)(sum >> 8);
        packet[3] = (uint8_t)sum;

        if (sendto(fd, packet, 8 + size, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0)
        {
            fprintf(stderr, "ping: %s\n", strerror(errno));
            return 2;
        }

        int answered = 0;

        /* Read ICMP datagrams until ours comes back or the wait is over. */
        while (!answered)
        {
            unsigned int elapsed = uptime_ms() - sent_at;

            if (elapsed >= (unsigned int)wait_s * 1000)
                break;

            unsigned int left = wait_s * 1000 - elapsed;
            struct timeval tv = { (time_t)(left / 1000), (long)(left % 1000) * 1000 };

            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            struct sockaddr_in from;
            socklen_t fromlen = sizeof(from);
            int n = recvfrom(fd, reply, (size_t)reply_size, 0, (struct sockaddr *)&from, &fromlen);

            if (n < 0)
                break;

            int hlen = (reply[0] & 0x0F) * 4;

            if (n < hlen + 8)
                continue;

            const uint8_t *icmp = reply + hlen;

            if (icmp[0] == ICMP_ECHO_REPLY && be16(icmp + 4) == id && be16(icmp + 6) == seq)
            {
                unsigned int rtt = uptime_ms() - sent_at;

                printf("%d bytes from %s: icmp_seq=%d ttl=%d time=%u ms\n", n - hlen,
                       inet_ntoa(from.sin_addr), seq, reply[8], rtt);

                received++;
                rtt_sum += rtt;
                rtt_min = rtt < rtt_min ? rtt : rtt_min;
                rtt_max = rtt > rtt_max ? rtt : rtt_max;
                answered = 1;
            }
            else if ((icmp[0] == ICMP_UNREACH || icmp[0] == ICMP_TIME_EXCEEDED) &&
                     n >= hlen + 8 + 20 + 8)
            {
                /* The error quotes our request: its IP header, then the ICMP header. */
                const uint8_t *inner = icmp + 8;
                const uint8_t *orig = inner + (inner[0] & 0x0F) * 4;

                if (orig + 8 <= reply + n && orig[0] == ICMP_ECHO &&
                    be16(orig + 4) == id && be16(orig + 6) == seq)
                {
                    printf("From %s icmp_seq=%d %s\n", inet_ntoa(from.sin_addr), seq,
                           unreach_text(icmp[0], icmp[1]));
                    errors++;
                    answered = 1;
                }
            }
        }

        if (!answered)
            printf("Request timeout for icmp_seq %d\n", seq);

        if (seq < count)
        {
            unsigned int spent = uptime_ms() - sent_at;

            if (spent < 1000)
                msleep(1000 - spent);
        }
    }

    printf("--- %s ping statistics ---\n", host);
    printf("%d packets transmitted, %d received, ", count, received);

    if (errors)
        printf("+%d errors, ", errors);

    printf("%d%% packet loss\n", (count - received) * 100 / count);

    if (received)
        printf("rtt min/avg/max = %u/%u/%u ms\n", rtt_min, rtt_sum / received, rtt_max);

    close(fd);
    return received ? 0 : 1;
}
