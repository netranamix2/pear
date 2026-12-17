/* client.c - sends one request to the server, prints the answer, exits.
 * Owner: Sirojiddin (Protocol and client). Wire format: docs/protocol.md.
 *
 *   ./client <host> <port> submit "<command>" <timeout> [priority]
 *   ./client <host> <port> status|cancel|fetch <id>
 *
 * The grading script compares the first line of stdout and the exit code
 * (protocol.md section 4), so stdout carries only the answer itself and
 * every error message goes to stderr.
 */
#include "protocol.h"       /* proto_connect(), proto_send(), the reader */

#include <stdlib.h>

#define EXIT_OK         0
#define EXIT_NOT_NOW    1    /* ALREADY FINISHED, NOT FINISHED             */
#define EXIT_UNKNOWN    2    /* the server never issued this id            */
#define EXIT_NO_SERVER  3    /* cannot connect                             */
#define EXIT_ERROR      4    /* bad arguments, ERR, or connection lost     */

/* wrong arguments: show how to call it */
static int usage(void)
{
    fprintf(stderr,
            "usage: ./client <host> <port> submit \"<command>\" <timeout> [priority]\n"
            "       ./client <host> <port> status|cancel|fetch <id>\n"
            "       timeout 1 to %d seconds, priority 0 to %d, command up to %d bytes\n",
            PROTO_TIMEOUT_MAX, PROTO_PRIO_MAX, PROTO_CMD_MAX);
    return EXIT_ERROR;
}

/* the server closed or sent half an answer */
static int lost(void)
{
    fprintf(stderr, "client: connection lost\n");
    return EXIT_ERROR;
}

/* ------------------------------------------------------------------ */
/* building the request                                                */
/* ------------------------------------------------------------------ */

/* Build the SUBMIT line. Returns 0, or -1 if an argument is wrong. */
static int build_submit(int argc, char *argv[], char *req, size_t size)
{
    const char *cmd;
    long timeout, priority = 0;             /* priority is optional, 0 by default */

    if (argc < 6 || argc > 7)
        return -1;
    cmd = argv[4];                          /* one argument: the shell keeps the quotes' spaces */
    if (*cmd == '\0' || strlen(cmd) > PROTO_CMD_MAX || strchr(cmd, '\n'))
        return -1;                          /* a '\n' would end the line early */
    if (proto_parse_int(argv[5], 1, PROTO_TIMEOUT_MAX, &timeout) != 0)
        return -1;
    if (argc == 7 && proto_parse_int(argv[6], 0, PROTO_PRIO_MAX, &priority) != 0)
        return -1;
    snprintf(req, size, "SUBMIT %ld %ld %s", timeout, priority, cmd);   /* cmd goes last */
    return 0;
}

/* ------------------------------------------------------------------ */
/* printing the answer                                                 */
/* ------------------------------------------------------------------ */

/* The bytes after "OUTPUT <len>". Nothing is printed until all of them have
 * arrived, so a lost connection never looks like a short output. */
static int print_output(proto_reader_t *r, const char *len_text)
{
    static char out[OUTPUT_LIMIT];          /* static: 64 KiB is too big for the stack */
    long len;

    if (proto_parse_int(len_text, 0, OUTPUT_LIMIT, &len) != 0)
        return lost();
    if (proto_read_n(r, out, (size_t)len) != 0)
        return lost();                      /* closed before all len bytes came */
    if (fwrite(out, 1, (size_t)len, stdout) != (size_t)len || fflush(stdout) != 0) {
        perror("client: stdout");
        return EXIT_ERROR;
    }
    return EXIT_OK;
}

/* Turn the server's answer into the text and exit code of Details 1 (5.3). */
static int print_answer(proto_reader_t *r, char *line)
{
    char *rest = line;
    char *word = proto_field(&rest);        /* first word; rest = the id or more */

    if (word == NULL || *rest == '\0')
        return lost();
    if (strcmp(word, "OK") == 0 || strcmp(word, "STATE") == 0) {
        printf("%s\n", rest);               /* "T5-7" or "T5-7 DONE 0" */
        return EXIT_OK;
    }
    if (strcmp(word, "OUTPUT") == 0)
        return print_output(r, rest);
    if (strcmp(word, "CANCELLED") == 0) {
        printf("%s CANCELLED\n", rest);
        return EXIT_OK;
    }
    if (strcmp(word, "FINISHED") == 0) {
        printf("%s ALREADY FINISHED\n", rest);
        return EXIT_NOT_NOW;
    }
    if (strcmp(word, "NOTFINISHED") == 0) {
        fprintf(stderr, "%s NOT FINISHED\n", rest);   /* stdout stays empty */
        return EXIT_NOT_NOW;
    }
    if (strcmp(word, "UNKNOWN") == 0) {
        printf("%s UNKNOWN\n", rest);
        return EXIT_UNKNOWN;
    }
    if (strcmp(word, "ERR") == 0) {
        fprintf(stderr, "client: %s\n", rest);   /* the reason, e.g. "bad request" */
        return EXIT_ERROR;
    }
    fprintf(stderr, "client: bad answer from the server\n");
    return EXIT_ERROR;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    char req[PROTO_LINE_MAX], line[PROTO_LINE_MAX];
    proto_reader_t r;
    const char *verb;
    int fd, rc;

    if (argc < 5)
        return usage();
    verb = argv[3];

    /* 1. check the arguments and build the request, before connecting */
    if (strcmp(verb, "submit") == 0) {
        if (build_submit(argc, argv, req, sizeof req) != 0)
            return usage();
    } else {
        const char *name = strcmp(verb, "status") == 0 ? "STATUS" :
                           strcmp(verb, "cancel") == 0 ? "CANCEL" :
                           strcmp(verb, "fetch") == 0  ? "FETCH"  : NULL;

        if (name == NULL || argc != 5)
            return usage();
        if (!proto_id_ok(argv[4])) {        /* the server never issues such an id */
            printf("%s UNKNOWN\n", argv[4]);
            return EXIT_UNKNOWN;
        }
        snprintf(req, sizeof req, "%s %s", name, argv[4]);
    }

    /* 2. one connection, one request, one answer */
    proto_ignore_sigpipe();                 /* a dead server gives -1, not death */
    fd = proto_connect(argv[1], argv[2]);
    if (fd == -1) {
        fprintf(stderr, "client: cannot connect to %s:%s\n", argv[1], argv[2]);
        return EXIT_NO_SERVER;
    }
    proto_reader_init(&r, fd);
    if (proto_send(fd, "%s", req) != 0 ||
        proto_read_line(&r, line, sizeof line) != PROTO_LINE)
        rc = lost();                        /* the server died before answering */
    else
        rc = print_answer(&r, line);
    close(fd);                              /* the server sees EOF and drops us */
    return rc;
}
