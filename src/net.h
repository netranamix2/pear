/* net.h — the course's networking(but bigger)
   Owner: Kiryl
   
   Server:  int L = server_listen(5000);     open a "reception phone" on port 5000
            int c = server_accept(L);        wait for a client; returns a NEW descriptor
   Client:  int c = client_connect("localhost", 5000);

   After that, c is an ordinary file descriptor: read(), write(), close().
   read_line() reads one whole line (one message) from it.                  */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* Server side: create a socket, give it a port number, start listening. */
static inline int server_listen(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); /* socket (IPv4 address, order byte stream i.e TCP, kernel pick default protocol) */
    if (fd == -1) { perror("socket"); exit(EXIT_FAILURE); }

    int yes = 1;       /* lets you restart the server right away on the same port, other ways could give "address already in use" error */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr; /* structure to describe IPv4 address */
    memset(&addr, 0, sizeof addr); /* fill struct with zeroes */
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);     /* listens on any connection; convert to network byte order */
    addr.sin_port = htons(port); /* store port in 16-bit network byte order */
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) == -1) { /* attaching the socket to the specified address and port */
        perror("bind"); exit(EXIT_FAILURE);
    }
    if (listen(fd, 16) == -1) { perror("listen"); exit(EXIT_FAILURE); } /* start listening; queue limit of 16 pending connections */
    return fd;
}

/* Server side: sleep until a client connects; return the connection. */
static inline int server_accept(int listen_fd) {
    int client_fd = accept(listen_fd, NULL, NULL); /* give each client its own file descriptor */
    if (client_fd == -1) { perror("accept"); exit(EXIT_FAILURE); }
    return client_fd;
}

/* Client side: connect to host ("localhost", "192.168.1.7", ...) and port. */
static inline int client_connect(const char *host, int port) {
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port); /* port to string */

    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) { /* feed host and port data to addrinfo structure */
        fprintf(stderr, "client_connect: unknown host %s\n", host);
        exit(EXIT_FAILURE);
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);/* give client its own phone */
    if (fd == -1) { perror("socket"); exit(EXIT_FAILURE); }
    if (connect(fd, res->ai_addr, res->ai_addrlen) == -1) { /* dial server */
        perror("connect"); exit(EXIT_FAILURE);
    }
    freeaddrinfo(res); /* prevent memory leak*/
    return fd; /* return the connected socket */
}

/* Read one line (one message) into buf. The '\n' is removed.
   Returns 0 when the other side has closed (end of file), otherwise a positive number. */
static inline int read_line(int fd, char *buf, int size) {
    int n = 0;
    char ch;
    while (n < size - 1 && read(fd, &ch, 1) == 1) { /* reading loop */
        if (ch == '\n') { buf[n] = '\0'; return n == 0 ? 1 : n; }
        buf[n++] = ch;
    }
    buf[n] = '\0';
    return n;
}
