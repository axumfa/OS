/*proto.h is shared helpers for the job runner's wire format*/
#ifndef PROTO_H
#define PROTO_H

#include <stddef.h>

#define PROTO_LINE 4096


int send_all(int fd, const void *buf,size_t n);
int send_line(int fd, const char *line);
int recv_line(int fd, char*line, size_t size);
int recv_exact(int fd, void *buf, size_t n);
#endif

