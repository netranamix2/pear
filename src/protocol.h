/* protocol.h - reading and writing the messages of docs/protocol.md.
 * Owner: Sirojiddin (Protocol and client).
 *
 * One write is not one read: a message can arrive in pieces, or two in one
 * read(). So each connection has one proto_reader_t, used by one thread.
 *
 * The course net.h is not used: its read_line() returns half a line when
 * the peer closes, and its connect exits with 1 (protocol.md section 7).
 */
#ifndef PROTOCOL_H      /* protection against including it twice */
#define PROTOCOL_H

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* limits from protocol.md section 1                                   */
/* ------------------------------------------------------------------ */

#define TEAM_NUMBER        5        /* job ids are T5-1, T5-2, ...           */
#define PROTO_LINE_MAX     4096     /* longest line, with its '\n'           */
#define PROTO_CMD_MAX      4000     /* longest command                       */
#define PROTO_ID_MAX       31       /* longest id; a buffer needs 32 bytes   */
#define PROTO_TIMEOUT_MAX  86400    /* seconds, one day                      */
#define PROTO_PRIO_MAX     9        /* priority is 0 to 9                    */
#define PROTO_K_MAX        64       /* a worker runs 1 to 64 jobs at once    */
#define OUTPUT_LIMIT       65536    /* bytes of output kept per job (64 KiB) */

/* results of proto_read_line() */
#define PROTO_LINE      1    /* a whole line is in line[]                       */
#define PROTO_EOF       0    /* the other side closed between two messages      */
#define PROTO_ERROR   (-1)   /* closed in the middle of a line, or a read error */
#define PROTO_TOOLONG (-2)   /* PROTO_LINE_MAX bytes and still no '\n'          */

/* ------------------------------------------------------------------ */
/* reading                                                             */
/* ------------------------------------------------------------------ */

/* One per connection. buf[start .. end) is read but not handed out yet. */
typedef struct {
    int    fd;                      /* the connection */
    char   buf[PROTO_LINE_MAX];     /* bytes from read(), at most one line */
    size_t start;                   /* first byte not handed out yet */
    size_t end;                     /* one past the last byte read */
} proto_reader_t;

/* start with an empty buffer */
static inline void proto_reader_init(proto_reader_t *r, int fd)
{
    r->fd = fd;
    r->start = 0;
    r->end = 0;
}

/* Read one line into line[], without its '\n'. Returns PROTO_LINE, PROTO_EOF,
 * PROTO_ERROR or PROTO_TOOLONG. A client that dies in the middle of a request
 * ends up in PROTO_ERROR: its partial line is dropped, so no job is created. */
static inline int proto_read_line(proto_reader_t *r, char *line, size_t size)
{
    for (;;) {
        /* 1. is there a whole line in the buffer already? */
        char *nl = memchr(r->buf + r->start, '\n', r->end - r->start);
        if (nl != NULL) {
            size_t len = (size_t)(nl - (r->buf + r->start));
            if (len >= size)
                return PROTO_TOOLONG;     /* no room for it in line[] */
            memcpy(line, r->buf + r->start, len);
            line[len] = '\0';             /* the '\n' becomes the end */
            r->start += len + 1;          /* keep what follows the '\n' */
            return PROTO_LINE;
        }

        /* 2. a full buffer with no '\n' is a line that is too long */
        if (r->end - r->start == sizeof r->buf)
            return PROTO_TOOLONG;

        /* 3. move the unread bytes to the front, to make room */
        if (r->start > 0) {
            memmove(r->buf, r->buf + r->start, r->end - r->start);
            r->end -= r->start;
            r->start = 0;
        }

        /* 4. read more: as much as there is room for */
        ssize_t n = read(r->fd, r->buf + r->end, sizeof r->buf - r->end);
        if (n > 0) {
            r->end += (size_t)n;
            continue;                     /* look for the '\n' again */
        }
        if (n == -1 && errno == EINTR)
            continue;                     /* a signal, not an error: retry */
        if (n == 0 && r->end == r->start)
            return PROTO_EOF;             /* closed between two messages */
        r->start = r->end = 0;            /* drop the partial line */
        return PROTO_ERROR;
    }
}

/* Read exactly n raw bytes (job output): first what the line reader already
 * has in its buffer, then from the socket. Returns 0, or -1 if cut short. */
static inline int proto_read_n(proto_reader_t *r, char *dst, size_t n)
{
    size_t have = r->end - r->start;      /* already in the buffer */
    size_t take = have < n ? have : n;

    memcpy(dst, r->buf + r->start, take);
    r->start += take;
    dst += take;
    n -= take;

    while (n > 0) {                       /* the rest comes from the socket */
        ssize_t got = read(r->fd, dst, n);
        if (got > 0) {
            dst += got;
            n -= (size_t)got;
        } else if (got == -1 && errno == EINTR) {
            continue;                     /* a signal: retry */
        } else {
            return -1;                    /* 0 = closed early, -1 = error */
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* writing                                                             */
/* ------------------------------------------------------------------ */

/* Write all n bytes: one write() may send only a part.
 * Returns 0, or -1 if the connection is broken or the send timed out. */
static inline int proto_write_all(int fd, const void *data, size_t n)
{
    const char *p = data;

    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w > 0) {
            p += w;                       /* skip what was sent */
            n -= (size_t)w;
        } else if (w == -1 && errno == EINTR) {
            continue;                     /* a signal: retry */
        } else {
            return -1;                    /* EPIPE: peer gone, EAGAIN: timed out */
        }
    }
    return 0;
}

/* Send one message, printf-style; the '\n' is added here:
 *     proto_send(fd, "OK %s", id);
 * Returns 0, or -1 if it is too long, contains a '\n', or the write failed. */
static inline int proto_send(int fd, const char *fmt, ...)
{
    char line[PROTO_LINE_MAX];
    va_list ap;
    int len;

    va_start(ap, fmt);
    len = vsnprintf(line, sizeof line, fmt, ap);   /* the length it wanted */
    va_end(ap);

    /* the '\n' takes the place of the '\0' */
    if (len < 0 || (size_t)len >= sizeof line)
        return -1;                        /* too long: it would be cut */
    if (memchr(line, '\n', (size_t)len) != NULL)
        return -1;                        /* it would become two messages */
    line[len] = '\n';
    return proto_write_all(fd, line, (size_t)len + 1);
}

/* ------------------------------------------------------------------ */
/* splitting a line into fields                                        */
/* ------------------------------------------------------------------ */

/* Cut the next field off *rest and return it, or NULL if none is left.
 * After the fixed fields, *rest is the command, spaces untouched. */
static inline char *proto_field(char **rest)
{
    char *s = *rest;
    char *sp;

    if (s == NULL || *s == '\0')
        return NULL;                      /* nothing left */
    sp = strchr(s, ' ');
    if (sp != NULL) {
        *sp = '\0';                       /* end the field at the space */
        *rest = sp + 1;
    } else {
        *rest = s + strlen(s);            /* last field: rest is "" */
    }
    return s;
}

/* Parse a decimal number in [min, max], digits only. Returns 0 or -1. */
static inline int proto_parse_int(const char *s, long min, long max, long *out)
{
    long v = 0;

    if (s == NULL || *s == '\0')
        return -1;
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9')
            return -1;                    /* no signs, spaces or "1e3" */
        v = v * 10 + (*s - '0');
        if (v > max)
            return -1;                    /* also stops any overflow */
    }
    if (v < min)
        return -1;
    *out = v;
    return 0;
}

/* Can this text be sent as an <id>? Checks the format only: an id that was
 * never issued is UNKNOWN, not an error (row 9). */
static inline int proto_id_ok(const char *id)
{
    size_t len = strlen(id);

    if (len == 0 || len > PROTO_ID_MAX)
        return 0;
    for (; *id != '\0'; id++)
        if ((unsigned char)*id <= ' ' || *id == 0x7f)
            return 0;                     /* a space or control byte breaks the line */
    return 1;
}

/* ------------------------------------------------------------------ */
/* connections                                                         */
/* ------------------------------------------------------------------ */

/* Connect to host:port. Returns the socket, or -1; prints nothing. */
static inline int proto_connect(const char *host, const char *port)
{
    struct addrinfo hints, *res, *ai;
    int fd = -1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;          /* IPv4 or IPv6 */
    hints.ai_socktype = SOCK_STREAM;      /* TCP */
    if (getaddrinfo(host, port, &hints, &res) != 0)   /* name -> addresses */
        return -1;
    for (ai = res; ai != NULL; ai = ai->ai_next) {    /* try each address */
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == -1)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)   /* dial the server */
            break;                        /* connected */
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);                    /* the list is not needed any more */
    return fd;
}

/* Listen on all interfaces. SO_REUSEADDR lets a new server take the port at
 * once (row 12). Returns the socket, or -1 with errno set. */
static inline int proto_listen(int port)
{
    struct sockaddr_in addr;
    int yes = 1;
    int fd, saved;

    fd = socket(AF_INET, SOCK_STREAM, 0);       /* IPv4, TCP */
    if (fd == -1)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) == -1)
        goto fail;

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);   /* every address of this machine */
    addr.sin_port = htons((unsigned short)port);    /* network byte order */
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) == -1)   /* take the port */
        goto fail;
    if (listen(fd, 64) == -1)                   /* up to 64 may wait for accept() */
        goto fail;
    return fd;

fail:
    saved = errno;                        /* close() must not hide the reason */
    close(fd);
    errno = saved;
    return -1;
}

/* Make a blocked send fail after some seconds, so a worker that stops
 * reading cannot freeze the server. */
static inline int proto_set_send_timeout(int fd, int seconds)
{
    struct timeval tv;

    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);   /* then EAGAIN */
}

/* Writing to a closed socket then returns -1 instead of killing us. */
static inline void proto_ignore_sigpipe(void)
{
    signal(SIGPIPE, SIG_IGN);             /* write() gives EPIPE instead */
}

#endif
