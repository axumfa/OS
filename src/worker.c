/* src/worker.c - the job execution worker: connects to the server, runs
 * up to K jobs concurrently in isolated process groups, enforces timeouts
 * and cancellations, and reports results over proto.c.
 *
 * Usage: ./worker <server_ip> <port> <K>
 *
 * Threads:
 *   - main thread: polls the server socket every 100 ms to check
 *     stop_requested before calling recv_line(); handles JOB and CANCEL.
 *   - one detached thread per running job (up to K active slots): runs
 *     the command via fork/setpgid/exec, drains stdout/stderr with poll()
 *     against a CLOCK_MONOTONIC deadline, reaps the group, and sends
 *     REPORT <id> <status> <bytes>.
 *
 * Locking:
 *   - slots_lock protects the K-slot table (job ID, pid, active flag,
 *     and kill reason).
 *   - send_lock serialises all writes to server_fd (HELLO, REPORT, BYE).
 *
 * Signals & shutdown:
 *   - SIGPIPE is ignored at startup.
 *   - SIGTERM sets stop_requested without SA_RESTART; main wakes up
 *     within 100 ms, sends kill(-pid, SIGKILL) to every active group,
 *     waits up to 1.5 s for job threads to reap and report KILLED SIGNAL 9,
 *     sends BYE, and exits within 2 s.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net.h"
#include "proto.h"

#define OUT_MAX (64 * 1024) /* Capture first 64 KiB; discard excess without blocking */
#define ID_MAX  64

typedef enum {
    REASON_NONE = 0,
    REASON_TIMEOUT,
    REASON_CANCEL
} kill_reason_t;

typedef struct {
    bool in_use;
    char id[ID_MAX];
    int timeout_sec;
    char *cmd;
    pid_t pid;
    kill_reason_t reason;
} job_slot_t;

static job_slot_t *slots = NULL;
static int max_slots = 1;
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t send_lock  = PTHREAD_MUTEX_INITIALIZER;

static int server_fd = -1;
static volatile sig_atomic_t stop_requested = 0;

/* --- Signal handling --- */

static void handle_sigterm(int sig) {
    (void)sig;
    stop_requested = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigterm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so blocking socket read wakes with EINTR */
    if (sigaction(SIGTERM, &sa, NULL) == -1) {
        perror("sigaction");
        exit(EXIT_FAILURE);
    }

    /* Ignore SIGPIPE so best-effort writes after server disconnect don't terminate worker */
    signal(SIGPIPE, SIG_IGN);
}

/* --- Monotonic clock helper --- */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --- Thread-safe server reporting --- */

static void send_report(const char *id, const char *result_words,
                        const char *out_buf, size_t out_len) {
    if (server_fd < 0) return;

    char header[PROTO_LINE];
    int n = snprintf(header, sizeof(header), "REPORT %s %s %zu",
                     id, result_words, out_len);
    if (n < 0 || (size_t)n >= sizeof(header)) return;

    pthread_mutex_lock(&send_lock);
    if (send_line(server_fd, header) == 0 && out_len > 0) {
        send_all(server_fd, out_buf, out_len);
    }
    pthread_mutex_unlock(&send_lock);
}

/* --- Drain available bytes from pipe without blocking --- */

static void drain_pipe_chunk(int fd, char *out_buf, size_t *out_len) {
    char tmp[4096];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof(tmp));
        if (r > 0) {
            if (*out_len < OUT_MAX) {
                size_t space = OUT_MAX - *out_len;
                size_t to_copy = (size_t)r < space ? (size_t)r : space;
                memcpy(out_buf + *out_len, tmp, to_copy);
                *out_len += to_copy;
            }
            /* Bytes past OUT_MAX are read and discarded so child never blocks */
        } else {
            break; /* 0 = EOF, or -1 with EAGAIN/EINTR */
        }
    }
}

/* --- Core job execution (ONLY function that calls fork) --- */

static void run_job(job_slot_t *slot, char *result_out, size_t result_sz,
                    char *out_buf, size_t *out_len_out) {
    *out_len_out = 0;
    snprintf(result_out, result_sz, "KILLED SIGNAL 9");

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) == -1) {
        perror("pipe2");
        snprintf(result_out, result_sz, "DONE 127");
        return;
    }

    pid_t pid = fork();
    if (pid == -1) {
        perror("fork");
        close(fds[0]);
        close(fds[1]);
        snprintf(result_out, result_sz, "DONE 127");
        return;
    }

    if (pid == 0) {
        /* Child: async-signal-safe calls only before exec */
        setpgid(0, 0);

        /* Restore default SIGTERM behavior for the job */
        signal(SIGTERM, SIG_DFL);
        sigset_t empty;
        sigemptyset(&empty);
        pthread_sigmask(SIG_SETMASK, &empty, NULL);

        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);


        execl("/bin/sh", "sh", "-c", slot->cmd, (char *)NULL);
        _exit(127);
    }

    /* Parent */
    setpgid(pid, pid); /* Prevent race before child executes setpgid(0, 0) */
    close(fds[1]);     /* Close write end immediately */

    /* Make read end non-blocking so we can drain cleanly on POLLIN */
    int flags = fcntl(fds[0], F_GETFL, 0);
    if (flags != -1) {
        fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    }

    pthread_mutex_lock(&slots_lock);
    slot->pid = pid;
    bool kill_immediately = (slot->reason != REASON_NONE || stop_requested);
    pthread_mutex_unlock(&slots_lock);

    if (kill_immediately) {
        kill(-pid, SIGKILL);
    }

    int64_t deadline_ms = now_ms() + (int64_t)slot->timeout_sec * 1000;
    bool timed_out = false;
    int status = 0;
    bool reaped = false;

    struct pollfd pfd;
    pfd.fd = fds[0];
    pfd.events = POLLIN;

    while (true) {
        int poll_ms = 50; /* Periodic check so exited shell with background children is caught */
        if (!timed_out) {
            int64_t rem = deadline_ms - now_ms();
            if (rem <= 0) {
                timed_out = true;
                pthread_mutex_lock(&slots_lock);
                if (slot->reason == REASON_NONE) {
                    slot->reason = REASON_TIMEOUT;
                }
                pthread_mutex_unlock(&slots_lock);
                kill(-pid, SIGKILL);
            } else if (rem < poll_ms) {
                poll_ms = (int)rem;
            }
        }

        int pr = poll(&pfd, 1, poll_ms);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            drain_pipe_chunk(fds[0], out_buf, out_len_out);
        }

        /* Check if the shell process has exited (non-blocking) */
        if (!reaped) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                reaped = true;
                /* If the shell exited but left background children open (e.g.,
                 * "sleep 100 & echo started"), kill the rest of the process group
                 * so fds[0] hits EOF promptly. */
                kill(-pid, SIGKILL);
            }
        }

        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            drain_pipe_chunk(fds[0], out_buf, out_len_out);
            break;
        }
    }

    /* Switch fds[0] back to blocking and drain until true EOF */
    if (flags != -1) {
        fcntl(fds[0], F_SETFL, flags);
    }
    char tmp[4096];
    ssize_t r;
    while ((r = read(fds[0], tmp, sizeof(tmp))) > 0) {
        if (*out_len_out < OUT_MAX) {
            size_t space = OUT_MAX - *out_len_out;
            size_t to_copy = (size_t)r < space ? (size_t)r : space;
            memcpy(out_buf + *out_len_out, tmp, to_copy);
            *out_len_out += to_copy;
        }
    }
    close(fds[0]);

    /* Ensure the shell itself is reaped if not already reaped in the loop */
    if (!reaped) {
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {
            /* retry on signal interrupt */
        }
    }

    /* Reap any remaining children in the process group just in case */
    while (waitpid(-pid, NULL, WNOHANG) > 0) {
        /* reap group members */
    }

    pthread_mutex_lock(&slots_lock);
    kill_reason_t reason = slot->reason;
    pthread_mutex_unlock(&slots_lock);

    if (reason == REASON_TIMEOUT) {
        snprintf(result_out, result_sz, "KILLED TIMEOUT");
    } else if (reason == REASON_CANCEL) {
        snprintf(result_out, result_sz, "CANCELLED");
    } else if (stop_requested) {
        snprintf(result_out, result_sz, "KILLED SIGNAL 9");
    } else if (WIFSIGNALED(status)) {
        snprintf(result_out, result_sz, "KILLED SIGNAL %d", WTERMSIG(status));
    } else if (WIFEXITED(status)) {
        snprintf(result_out, result_sz, "DONE %d", WEXITSTATUS(status));
    } else {
        snprintf(result_out, result_sz, "DONE 0");
    }
}

/* --- Worker thread per active job --- */

static void *job_thread_main(void *arg) {
    job_slot_t *slot = (job_slot_t *)arg;

    char *out_buf = malloc(OUT_MAX);
    size_t out_len = 0;
    char result_words[64];


    if (!out_buf) {
        snprintf(result_words, sizeof(result_words), "DONE 127");
    } else {
        run_job(slot, result_words, sizeof(result_words), out_buf, &out_len);
    }

    char id[ID_MAX];
    pthread_mutex_lock(&slots_lock);
    snprintf(id, sizeof(id), "%s", slot->id);
    free(slot->cmd);
    slot->cmd = NULL;
    slot->pid = 0;
    slot->reason = REASON_NONE;
    slot->in_use = false;
    pthread_mutex_unlock(&slots_lock);

    send_report(id, result_words, out_buf, out_len);
    free(out_buf);

    return NULL;
}

/* --- Slot table & message handlers --- */

static int find_free_slot_locked(void) {
    for (int i = 0; i < max_slots; i++) {
        if (!slots[i].in_use) return i;
    }
    return -1;
}

static void handle_job_msg(const char *line) {
    /* Format: JOB <id> <timeout> <command> */
    char id[ID_MAX];
    int timeout = 0;
    int offset = 0;

    if (sscanf(line, "JOB %63s %d %n", id, &timeout, &offset) < 2 || offset <= 0) {
        fprintf(stderr, "worker: malformed JOB message: %s\n", line);
        return;
    }
    const char *cmd = line + offset;

    pthread_mutex_lock(&slots_lock);
    int idx = find_free_slot_locked();
    if (idx == -1) {
        pthread_mutex_unlock(&slots_lock);
        fprintf(stderr, "worker: warning: received JOB %s when all %d slots are busy (server bug)\n",
                id, max_slots);
        return;
    }

    slots[idx].in_use = true;
    snprintf(slots[idx].id, sizeof(slots[idx].id), "%s", id);
    slots[idx].timeout_sec = (timeout > 0) ? timeout : 1;
    slots[idx].cmd = strdup(cmd);
    slots[idx].pid = 0;
    slots[idx].reason = REASON_NONE;
    pthread_mutex_unlock(&slots_lock);

    /* Block SIGTERM in job threads so only main thread catches SIGTERM */
    sigset_t set, oldset;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, &oldset);

    pthread_t tid;
    if (pthread_create(&tid, NULL, job_thread_main, &slots[idx]) != 0) {
        perror("pthread_create");
        pthread_mutex_lock(&slots_lock);
        free(slots[idx].cmd);
        slots[idx].cmd = NULL;
        slots[idx].in_use = false;
        pthread_mutex_unlock(&slots_lock);
    } else {
        pthread_detach(tid);
    }

    pthread_sigmask(SIG_SETMASK, &oldset, NULL);
}

static void handle_cancel_msg(const char *line) {
    /* Format: CANCEL <id> */
    char id[ID_MAX];
    if (sscanf(line, "CANCEL %63s", id) != 1) return;

    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < max_slots; i++) {
        if (slots[i].in_use && strcmp(slots[i].id, id) == 0) {
            if (slots[i].reason == REASON_NONE) {
                slots[i].reason = REASON_CANCEL;
            }
            if (slots[i].pid > 0) {
                kill(-slots[i].pid, SIGKILL);
            }
            break;
        }
    }
    pthread_mutex_unlock(&slots_lock);
}

static void shutdown_all_jobs(bool send_bye) {
    /* 1. Kill every running process group (leave reason = REASON_NONE -> KILLED SIGNAL 9) */
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < max_slots; i++) {
        if (slots[i].in_use && slots[i].pid > 0) {
            kill(-slots[i].pid, SIGKILL);
        }
    }
    pthread_mutex_unlock(&slots_lock);

    /* 2. Wait for all job threads to reap children and send best-effort REPORTs (< 1.5s) */
    for (int attempt = 0; attempt < 150; attempt++) {
        bool any_active = false;
        pthread_mutex_lock(&slots_lock);
        for (int i = 0; i < max_slots; i++) {
            if (slots[i].in_use) {
                any_active = true;
                break;
            }
        }
        pthread_mutex_unlock(&slots_lock);

        if (!any_active) break;
        usleep(10000); /* 10 ms */
    }

    /* 3. Send BYE (see the protocol in README.md) if shutting down due to SIGTERM */
    if (send_bye && server_fd >= 0) {
        pthread_mutex_lock(&send_lock);
        send_line(server_fd, "BYE");
        pthread_mutex_unlock(&send_lock);
    }
}


#ifndef TEST_RUN_JOB
int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "Usage: %s <server-host> <server-port> [K]\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int port = atoi(argv[2]);
    max_slots = (argc == 4) ? atoi(argv[3]) : 1;
    if (max_slots < 1) max_slots = 1;

    slots = calloc((size_t)max_slots, sizeof(job_slot_t));
    if (!slots) {
        perror("calloc");
        return 1;
    }

    install_signal_handlers();

    server_fd = client_connect(host, port);
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);   /* jobs must not inherit the server socket */
    printf("worker: connected to %s:%d, K=%d\n", host, port, max_slots);
    fflush(stdout);

    char hello[64];
    snprintf(hello, sizeof(hello), "HELLO %d", max_slots);
    if (send_line(server_fd, hello) != 0) {
        fprintf(stderr, "worker: failed to send HELLO\n");
        close(server_fd);
        free(slots);
        return 1;
    }

    char line[PROTO_LINE];
    struct pollfd pfd;
    pfd.fd = server_fd;
    pfd.events = POLLIN;

    while (!stop_requested) {
        int pr = poll(&pfd, 1, 100); /* 100 ms timeout so stop_requested is checked promptly */
        if (stop_requested) {
            break;
        }
        if (pr < 0) {
            if (errno == EINTR) {
                continue; /* Re-check stop_requested at top of loop */
            }
            perror("poll");
            break;
        }
        if (pr == 0) {
            continue; /* 100 ms elapsed with no data; loop back to check stop_requested */
        }

        /* Only call recv_line() when poll() reports data or hangup/error */
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            int rc = recv_line(server_fd, line, sizeof(line));
            if (rc <= 0) {
                break; /* Server closed connection or read error */
            }

            if (strncmp(line, "JOB ", 4) == 0) {
                handle_job_msg(line);
            } else if (strncmp(line, "CANCEL ", 7) == 0) {
                handle_cancel_msg(line);
            } else {
                fprintf(stderr, "worker: ignoring unknown message: %s\n", line);
            }
        }
    }

    shutdown_all_jobs(stop_requested);
    if (server_fd >= 0) close(server_fd);
    free(slots);
    printf("worker: exiting\n");
    return 0;

}
#else
/* Standalone test mode:
 * gcc -Wall -Wextra -pthread -DTEST_RUN_JOB src/worker.c -o test_worker
 */
int main(int argc, char *argv[]) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <timeout_sec> <command>\n", argv[0]);
        return 1;
    }

    job_slot_t slot;
    memset(&slot, 0, sizeof(slot));
    slot.in_use = true;
    slot.timeout_sec = atoi(argv[1]);
    slot.cmd = argv[2];

    char result[64];
    char *out = malloc(OUT_MAX + 1);
    size_t out_len = 0;

    run_job(&slot, result, sizeof(result), out, &out_len);
    out[out_len] = '\0';

    printf("RESULT: %s (captured=%zu bytes)\n", result, out_len);
    printf("OUTPUT:\n%s\n", out);
    free(out);
    return 0;
}
#endif
