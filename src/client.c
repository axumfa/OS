#include "proto.h"        

#include <netdb.h>        // getaddrinfo: turns "127.0.0.1" + "5000" into an address
#include <signal.h>       // signal, SIGPIPE
#include <stdio.h>        // printf, fprintf, fwrite
#include <stdlib.h>       // exit, strtol
#include <string.h>       // strcmp, strchr, memset
#include <sys/socket.h>   // socket, connect
#include <sys/types.h>
#include <unistd.h>       // close

static void usage(void)
{
    fprintf(stderr,
        "usage: client <host> <port> submit \"<command>\" <timeout> [priority]\n"
        "       client <host> <port> status|cancel|fetch <id>\n");
    exit(4);
}


static int to_int(const char *s, long *out)
{
    char *end;
    long v = strtol(s, &end, 10);     // read a number;

    if (*s == '\0' || *end != '\0')   
        return -1;
    *out = v;                         // hand the number back through the pointer
    return 0;
}


static int connect_to(const char *host, const char *port)
{
    struct addrinfo hints, *res, *a;
    int fd = -1;

    memset(&hints, 0, sizeof hints);     
    hints.ai_family = AF_UNSPEC;         // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;     // TCP
    if (getaddrinfo(host, port, &hints, &res) != 0)
        return -1;                       // bad host name
    for (a = res; a != NULL; a = a->ai_next) {   // try every address found
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0)
            break;                       // connected → stop
        close(fd);                       // failed → close
        fd = -1;
    }
    freeaddrinfo(res);                  
    return fd;
}


static void lost(const char *why)
{
    fprintf(stderr, "client: %s\n", why);
    exit(3);
}


int main(int argc, char *argv[])
{
    char req[PROTO_LINE];      // the line we send
    char ans[PROTO_LINE];      // the line we receive
    const char *host, *port, *verb;
    char *text;
    long code;
    int fd, n;

    if (argc < 5)              // client host port verb + at least one more
        usage();
    host = argv[1];
    port = argv[2];
    verb = argv[3];
        if (strcmp(verb, "submit") == 0) {       // strcmp == 0 means "equal"
        long timeout, prio = 0;              // priority defaults to 0

        if (argc != 6 && argc != 7)          // submit "cmd" timeout [priority]
            usage();
        if (to_int(argv[5], &timeout) != 0 || timeout < 1) {
            fprintf(stderr, "client: timeout must be a whole number of seconds, at least 1\n");
            exit(4);
        }
        if (argc == 7 && (to_int(argv[6], &prio) != 0 || prio < 0 || prio > 9)) {
            fprintf(stderr, "client: priority must be 0 to 9\n");
            exit(4);
        }
        if (argv[4][0] == '\0' || strchr(argv[4], '\n') != NULL) {
            fprintf(stderr, "client: the command must be one non-empty line\n");
            exit(4);
        }
        n = snprintf(req, sizeof req, "SUBMIT %ld %ld %s", timeout, prio, argv[4]);
            } else if (strcmp(verb, "status") == 0 || strcmp(verb, "cancel") == 0 ||
               strcmp(verb, "fetch") == 0) {
        if (argc != 5 || argv[4][0] == '\0' || strchr(argv[4], ' ') != NULL ||
            strchr(argv[4], '\n') != NULL)
            usage();                         // exactly one id, no spaces or newlines
        n = snprintf(req, sizeof req, "%s %s",
                     verb[0] == 's' ? "STATUS" : verb[0] == 'c' ? "CANCEL" : "FETCH",
                     argv[4]);
    } else {
        usage();                             // unknown verb
    }
     if (n < 0 || (size_t)n >= sizeof req) {
        fprintf(stderr, "client: the request is too long\n");
        exit(4);
    }

    /* If the server dies while we write, write() would kill us with SIGPIPE.
       Ignore it: write() then returns -1 and we report the problem */
    signal(SIGPIPE, SIG_IGN);

    /* 2. Connect. */
    fd = connect_to(host, port);
    if (fd < 0) {
        fprintf(stderr, "client: cannot connect to %s:%s\n", host, port);
        exit(3);
    }

    /* 3. Send the one request, read the one answer line. */
    if (send_line(fd, req) != 0)
        lost("lost the connection while sending");
    if (recv_line(fd, ans, sizeof ans) != 1)
        lost("the server closed the connection without an answer");

    /* 4. Split the answer "<code> <text>" */
    code = strtol(ans, &text, 10);
    if (text == ans || *text != ' ' || code < 0 || code > 4)
        lost("the server's answer is not understood");
    text++;                              /* skip the space */

    /* 5. fetch, successful  the text is the length N then N raw bytes follow. */
    if (strcmp(verb, "fetch") == 0 && code == 0) {
        long left;
        char buf[4096];

        if (to_int(text, &left) != 0 || left < 0)
            lost("the server's answer is not understood");
        while (left > 0) {                       
            size_t chunk = left < (long)sizeof buf ? (size_t)left : sizeof buf;
            if (recv_exact(fd, buf, chunk) != 0)
                lost("the server closed the connection in the middle of the output");
            fwrite(buf, 1, chunk, stdout);      
            left -= (long)chunk;
        }
        close(fd);
        return 0;
    }

    /* 6. Every other answer is one line to print.
       "NOT FINISHED" of fetch and the server's ERR go to standard error,
       everything else to standard output, as the contract says. */
    if ((strcmp(verb, "fetch") == 0 && code == 1) || code == 4)
        fprintf(stderr, "%s\n", text);
    else
        printf("%s\n", text);
    close(fd);
    return (int)code;
}