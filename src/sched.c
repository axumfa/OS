#define _POSIX_C_SOURCE 200809L
#include "sched.h"
#include "proto.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define MAX_WORKERS 128

typedef struct {
    int id, fd, capacity, free_slots;
} Worker;

static Worker workers[MAX_WORKERS];
static int next_id = 1;
static int priority_mode = 1;

static double now_seconds(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
        return 0;
    return t.tv_sec + t.tv_nsec / 1000000000.0;
}

static int job_priority(const job_t *job, double now)
{
    if (!priority_mode)
        return 0;
    int p = job->prio;
    if (p < 0) p = 0;
    if (p > 9) p = 9;
    double waited = now - job->queued_at;
    if (waited <= 0) return p;
    if (waited >= (9 - p) * AGE_STEP) return 9;
    return p + (int)(waited / AGE_STEP);
}

static Worker *worker_by_id(int wid)
{
    for (int i = 0; i < MAX_WORKERS; i++)
        if (workers[i].id == wid && wid > 0)
            return &workers[i];
    return NULL;
}

static Worker *free_worker(void)
{
    Worker *best = NULL;
    for (int i = 0; i < MAX_WORKERS; i++) {
        Worker *w = &workers[i];
        if (w->id == 0 || w->fd < 0 || w->free_slots == 0)
            continue;
        // Prefer the worker with the most free slots.
        if (best == NULL || w->free_slots > best->free_slots ||
            (w->free_slots == best->free_slots && w->id < best->id))
            best = w;
    }
    return best;
}

void sched_init(void)
{
    memset(workers, 0, sizeof(workers));
    next_id = 1;
    const char *policy = getenv("POLICY");
    priority_mode = (policy == NULL || strcmp(policy, "fifo") != 0);
    fprintf(stderr, "sched: policy %s", priority_mode ? "prio" : "fifo");
    if (priority_mode) fprintf(stderr, ", aging +1 per %d s", AGE_STEP);
    fputc('\n', stderr);
}

int sched_worker_add(int fd, int k)
{
    if (fd < 0 || k < 1 || next_id == INT_MAX)
        return -1;
    for (int i = 0; i < MAX_WORKERS; i++)
        if (workers[i].id && workers[i].fd == fd)
            return -1;
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (workers[i].id == 0 || workers[i].fd < 0) {
            workers[i] = (Worker){next_id++, fd, k, k};
            return workers[i].id;
        }
    }
    return -1;
}

void sched_worker_remove(int wid)
{
    Worker *w = worker_by_id(wid);
    if (w != NULL) {
        w->fd = -1;
        w->free_slots = 0;
    }
}

void sched_slot_free(int wid)
{
    Worker *w = worker_by_id(wid);
    // Call once per validated REPORT, never immediately on CANCEL.
    if (w != NULL && w->fd >= 0 && w->free_slots < w->capacity)
        w->free_slots++;
}

int sched_worker_fd(int wid)
{
    Worker *w = worker_by_id(wid);
    return w == NULL ? -1 : w->fd;
}

job_t *sched_pick_next(void)
{
    job_t *best = NULL;
    int best_p = -1;
    double now = now_seconds();
    fprintf(stderr, "sched: queue");
    for (int i = 1; i <= jobs_count(); i++) {
        job_t *j = jobs_at(i);
        if (j == NULL || j->state != QUEUED)
            continue;
        int p = job_priority(j, now);
        fprintf(stderr, " %s(p%d,e%d)", j->id, j->prio, p);
        if (best == NULL || p > best_p ||
            (p == best_p && (j->queued_at < best->queued_at ||
             (j->queued_at == best->queued_at && j->num < best->num)))) {
            best = j;
            best_p = p;
        }
    }
    fputc('\n', stderr);
    return best;
}

void sched_dispatch(void)
{
    for (;;) {
        Worker *w = free_worker();
        if (w == NULL) return;
        job_t *j = sched_pick_next();
        if (j == NULL) return;

        char line[PROTO_LINE];
        if (j->cmd == NULL || *j->cmd == '\0' || strpbrk(j->cmd, "\r\n"))
            return;
        int n = snprintf(line, sizeof(line), "JOB %s %d %s", j->id, j->timeout, j->cmd);
        if (n < 0 || (size_t)n >= sizeof(line) - 1)
            return;

        double now = now_seconds();
        int p = job_priority(j, now);
        double waited = now - j->queued_at;
        if (waited < 0) waited = 0;
        // job_start must write the RUNNING journal record first.
        if (job_start(j, w->id) != 0)
            return;
        w->free_slots--;
        if (send_line(w->fd, line) != 0) {
            // The worker EOF handler must requeue unfinished jobs.
            int fd = w->fd;
            w->fd = -1;
            w->free_slots = 0;
            shutdown(fd, SHUT_RDWR);
            return;
        }
        fprintf(stderr, "sched: pick %s prio=%d eff=%d waited=%.1fs -> worker %d (free %d/%d)\n",
                j->id, j->prio, p, waited, w->id, w->free_slots, w->capacity);
    }
}
