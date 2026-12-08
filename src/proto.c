#include "proto.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>


int send_all(int fd, const void *buf, size_t n){
    const char *p = buf;
    while (n > 0){
        ssize_t w= write(fd, p, n);
        if (w < 0){
            if (errno == EINTR)
                continue;
            return -1;
        }
        p+= w;
        n -= (size_t)w;

    }
    return 0;
}

int send_line(int fd, const char *line)
{
    char buf[PROTO_LINE];
    size_t n = strlen(line);

    if (n + 1 > sizeof buf || memchr(line, '\n', n) != NULL)
        return -1;                       
    memcpy(buf, line, n);
    buf[n] = '\n';
    return send_all(fd, buf, n + 1);     /* the whole line in one go */
}


int recv_line(int fd, char *line, size_t size)
{
    size_t n = 0;
    char c;

    for (;;) {
        ssize_t r = read(fd, &c, 1);     
        if (r == 0)                      
            return n == 0 ? 0 : -1;      

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (c == '\n') {
            line[n] = '\0';
            return 1;                   
        }
        if (n + 1 >= size)
            return -1;                   /* line too long: refuse it */
        line[n++] = c;
    }
}


int recv_exact(int fd, void *buf, size_t n)
{
    char *p = buf;

    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r == 0)
            return -1;                   /* closed before all n bytes came */
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}


