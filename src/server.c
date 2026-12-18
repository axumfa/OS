/* src/server.c - the job server: accepts clients and workers, glues together
 * jobs.c (table + journal), sched.c (workers + policy) and proto.c (wire format).
 *
 * Usage: ./server <port>
 *
 * Threads:
 *   - main thread: recover the journal, listen, accept forever.
 *   - one detached thread per connection. Its first line decides what it is:
 *       "HELLO <K>"  -> a worker: long-lived, reads REPORT / BYE until it leaves.
 *       anything else -> a client: one request, one answer, then close.
 *
 * Locking: table_lock (from jobs.c) protects the job table AND the scheduler's
 * worker table, and also serialises every write to a worker socket (JOB and
 * CANCEL lines are only sent while holding it). Slow work - reading output
 * bytes from a worker, writing out/<id>, sending FETCH output to a client -
 * is done without the lock.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "jobs.h"
#include "proto.h"
#include "sched.h"

#define REPORT_MAX (64L * 1024 * 1024)   /* refuse absurd output sizes from a worker */

/* ---------- small helpers ---------- */

/* Strict decimal int: whole string must be digits (optional leading '-'). */
static int parse_int(const char *s, int *out)
{
    char *end;
    if (s == NULL || *s == '\0')
        return -1;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (*end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX)
        return -1;
    *out = (int)v;
    return 0;
}

/* Cut the next space-separated word off *p. Returns it, or NULL if none.
   *p then points after the single separating space (rest of the line). */
static char *next_word(char **p)
{
    char *s = *p;
    if (s == NULL || *s == '\0' || *s == ' ')
        return NULL;
    char *sp = strchr(s, ' ');
    if (sp) {
        *sp = '\0';
        *p = sp + 1;
    } else {
        *p = s + strlen(s);
    }
    return s;
}

static void answer(int fd, const char *fmt, const char *a, const char *b)
{
    char line[PROTO_LINE];
    snprintf(line, sizeof line, fmt, a, b);
    send_line(fd, line);
}

/* ---------- client requests ---------- */

static void do_submit(int fd, char *rest)
{
    char *t = next_word(&rest);
    char *p = next_word(&rest);
    int timeout, prio;

    if (t == NULL || p == NULL || parse_int(t, &timeout) != 0 || parse_int(p, &prio) != 0) {
        send_line(fd, "4 ERR usage: SUBMIT <timeout> <priority> <command>");
        return;
    }
    if (timeout < 1) {
        send_line(fd, "4 ERR timeout must be >= 1");
        return;
    }
    if (prio < 0 || prio > 9) {
        send_line(fd, "4 ERR priority must be 0-9");
        return;
    }
    if (rest == NULL || *rest == '\0') {
        send_line(fd, "4 ERR empty command");
        return;
    }
    if (strlen(rest) > CMD_MAX) {
        send_line(fd, "4 ERR command too long");
        return;
    }

    char id[16];
    pthread_mutex_lock(&table_lock);
    const char *jid = job_submit(rest, timeout, prio);   /* journalled before it returns */
    if (jid != NULL) {
        snprintf(id, sizeof id, "%s", jid);
        sched_dispatch();                                /* maybe a worker is free now */
    }
    pthread_mutex_unlock(&table_lock);

    if (jid == NULL) {
        send_line(fd, "4 ERR could not save the job");
        return;
    }
    printf("server: SUBMIT %s timeout=%d prio=%d cmd=%s\n", id, timeout, prio, rest);
    answer(fd, "0 %s%s", id, "");
}

static void do_status(int fd, const char *id)
{
    char text[128];
    pthread_mutex_lock(&table_lock);
    int r = job_status(id, text, sizeof text);
    pthread_mutex_unlock(&table_lock);

    if (r != 0)
        answer(fd, "2 %s UNKNOWN%s", id, "");
    else
        answer(fd, "0 %s%s", text, "");
}

static void do_cancel(int fd, const char *id)
{
    int running_on = -1;

    pthread_mutex_lock(&table_lock);
    int r = job_cancel(id, &running_on);
    if (r == CANCEL_OK && running_on >= 0) {
        /* Tell the worker to kill it. Its slot is freed only when its REPORT arrives. */
        int wfd = sched_worker_fd(running_on);
        if (wfd >= 0) {
            char line[PROTO_LINE];
            snprintf(line, sizeof line, "CANCEL %s", id);
            if (send_line(wfd, line) != 0)
                shutdown(wfd, SHUT_RDWR);        /* its thread will clean up */
        }
    }
    pthread_mutex_unlock(&table_lock);

    switch (r) {
    case CANCEL_OK:
        printf("server: CANCEL %s%s\n", id, running_on >= 0 ? " (was running)" : "");
        answer(fd, "0 %s CANCELLED%s", id, "");
        break;
    case CANCEL_FINISHED:
        answer(fd, "1 %s ALREADY FINISHED%s", id, "");
        break;
    case CANCEL_UNKNOWN:
        answer(fd, "2 %s UNKNOWN%s", id, "");
        break;
    default:
        send_line(fd, "4 ERR could not save the cancel");
        break;
    }
}

static void do_fetch(int fd, const char *id)
{
    char path[128];

    pthread_mutex_lock(&table_lock);
    int r = job_output_path(id, path, sizeof path);
    pthread_mutex_unlock(&table_lock);

    if (r < 0) {
        answer(fd, "2 %s UNKNOWN%s", id, "");
        return;
    }
    if (r > 0) {
        answer(fd, "1 %s NOT FINISHED%s", id, "");
        return;
    }

    /* Finished. No file = no output (e.g. cancelled before it ever ran). */
    int ofd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (ofd < 0 || fstat(ofd, &st) != 0) {
        if (ofd >= 0)
            close(ofd);
        send_line(fd, "0 0");
        return;
    }

    char head[64];
    snprintf(head, sizeof head, "0 %lld", (long long)st.st_size);
    if (send_line(fd, head) == 0) {
        char buf[8192];
        off_t left = st.st_size;
        while (left > 0) {
            ssize_t n = read(ofd, buf, left < (off_t)sizeof buf ? (size_t)left : sizeof buf);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;                           /* file shrank?  client sees a short read */
            if (send_all(fd, buf, (size_t)n) != 0)
                break;
            left -= n;
        }
    }
    close(ofd);
}

static void handle_client(int fd, char *line)
{
    char *rest = line;
    char *verb = next_word(&rest);

    if (verb == NULL) {
        send_line(fd, "4 ERR empty request");
        return;
    }
    if (strcmp(verb, "SUBMIT") == 0) {
        do_submit(fd, rest);
        return;
    }

    /* The other verbs take exactly one id. */
    char *id = next_word(&rest);
    if (id == NULL || *rest != '\0' || strlen(id) >= 16) {
        send_line(fd, "4 ERR usage: STATUS|CANCEL|FETCH <id>");
        return;
    }
    if (strcmp(verb, "STATUS") == 0)
        do_status(fd, id);
    else if (strcmp(verb, "CANCEL") == 0)
        do_cancel(fd, id);
    else if (strcmp(verb, "FETCH") == 0)
        do_fetch(fd, id);
    else
        send_line(fd, "4 ERR unknown command");
}

/* ---------- workers ---------- */

/* "REPORT <id> <result words...> <N>" then N raw bytes.
   Returns 0 to keep going, -1 if the connection is broken. */
static int handle_report(int wid, int fd, char *line)
{
    char *rest = line + strlen("REPORT ");
    char *id = next_word(&rest);
    char *last = rest ? strrchr(rest, ' ') : NULL;
    int n;

    if (id == NULL || last == NULL || parse_int(last + 1, &n) != 0 || n < 0 || n > REPORT_MAX) {
        /* Cannot know how many bytes follow, so the stream is no longer in sync. */
        fprintf(stderr, "server: worker %d: bad REPORT header, dropping worker\n", wid);
        return -1;
    }
    *last = '\0';
    const char *result = rest;                   /* "DONE 0", "KILLED TIMEOUT", ... */

    char *out = malloc(n > 0 ? (size_t)n : 1);
    if (out == NULL)
        return -1;
    if (n > 0 && recv_exact(fd, out, (size_t)n) != 0) {
        free(out);
        return -1;                               /* half a report is never used */
    }

    /* Is this job really running on this worker?  Only then may it write out/<id>. */
    pthread_mutex_lock(&table_lock);
    job_t *j = job_find(id);
    int mine = (j != NULL && j->worker == wid);
    pthread_mutex_unlock(&table_lock);

    if (!mine) {
        fprintf(stderr, "server: worker %d: stale REPORT for %s ignored\n", wid, id);
        free(out);
        return 0;
    }

    /* Output on disk BEFORE the final state is journalled, so a FETCH that
       sees the job finished always finds its file. */
    if (job_save_output(id, out, (size_t)n) != 0)
        fprintf(stderr, "server: could not save output of %s\n", id);
    free(out);

    pthread_mutex_lock(&table_lock);
    if (job_report(wid, id, result)) {
        sched_slot_free(wid);
        sched_dispatch();
    }
    pthread_mutex_unlock(&table_lock);

    printf("server: REPORT %s %s (%d bytes) from worker %d\n", id, result, n, wid);
    return 0;
}

static void handle_worker(int fd, int k)
{
    pthread_mutex_lock(&table_lock);
    int wid = sched_worker_add(fd, k);
    if (wid > 0)
        sched_dispatch();
    pthread_mutex_unlock(&table_lock);

    if (wid <= 0) {
        fprintf(stderr, "server: no room for another worker\n");
        return;
    }
    printf("server: worker %d connected, K=%d\n", wid, k);

    char line[PROTO_LINE];
    const char *why = "disconnected";
    for (;;) {
        int r = recv_line(fd, line, sizeof line);
        if (r != 1)
            break;                               /* EOF or broken mid-line */
        if (strncmp(line, "REPORT ", 7) == 0) {
            if (handle_report(wid, fd, line) != 0)
                break;
        } else if (strcmp(line, "BYE") == 0) {
            why = "said BYE";
            break;
        } else {
            fprintf(stderr, "server: worker %d: ignored line: %s\n", wid, line);
        }
    }

    /* Whatever it was still running goes back to the queue. */
    pthread_mutex_lock(&table_lock);
    sched_worker_remove(wid);
    jobs_worker_gone(wid);
    sched_dispatch();
    pthread_mutex_unlock(&table_lock);

    printf("server: worker %d %s\n", wid, why);
}

/* ---------- one thread per connection ---------- */

static void *conn_thread(void *arg)
{
    int fd = (int)(long)arg;
    char line[PROTO_LINE];

    int r = recv_line(fd, line, sizeof line);
    if (r == 1) {
        int k;
        if (strncmp(line, "HELLO ", 6) == 0) {
            if (parse_int(line + 6, &k) == 0 && k >= 1)
                handle_worker(fd, k);
            else
                fprintf(stderr, "server: bad HELLO: %s\n", line);
        } else {
            printf("server: client connected\n");
            handle_client(fd, line);
        }
    }
    /* r == 0: closed without a word. r == -1: half a line, thrown away. */
    close(fd);
    return NULL;
}

/* ---------- main ---------- */

static int listen_fd = -1;                       /* closed by the SIGTERM handler */

/* SIGTERM: print a line, close the listening socket, exit at once.
   Only async-signal-safe calls. Exiting now loses nothing: every change
   is already fsynced in jobs.log before it is applied or answered. */
static void on_sigterm(int sig)
{
    static const char msg[] = "server: SIGTERM, shutting down\n";
    (void)sig;
    write(1, msg, sizeof msg - 1);
    close(listen_fd);
    _exit(0);
}

static int listen_on(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("server: socket");
        return -1;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        perror("server: bind");
        close(fd);
        return -1;
    }
    if (listen(fd, 64) != 0) {
        perror("server: listen");
        close(fd);
        return -1;
    }
    return fd;
}

int main(int argc, char **argv)
{
    int port;

    setvbuf(stdout, NULL, _IOLBF, 0);            /* tests read our log from a file */
    if (argc != 2 || parse_int(argv[1], &port) != 0 || port < 1 || port > 65535) {
        fprintf(stderr, "usage: %s <port>\n", argv[0]);
        return 4;
    }
    signal(SIGPIPE, SIG_IGN);                    /* a vanished peer gives EPIPE, not death */

    struct sigaction sa;                         /* before any thread is created */
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigterm;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        perror("server: sigaction");
        return 1;
    }

    if (jobs_recover(JOURNAL_PATH) != 0)
        return 1;
    sched_init();

    int lfd = listen_on(port);
    if (lfd < 0)
        return 1;
    listen_fd = lfd;
    printf("server: listening on port %d\n", port);

    /* Recovered QUEUED jobs wait here until a worker says HELLO. */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    for (;;) {
        int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EMFILE || errno == ENFILE) {
                if (errno == EMFILE || errno == ENFILE)
                    usleep(10000);               /* out of fds: let threads close some */
                continue;
            }
            perror("server: accept");
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, &attr, conn_thread, (void *)(long)c) != 0) {
            fprintf(stderr, "server: cannot start a thread\n");
            close(c);
        }
    }
}
