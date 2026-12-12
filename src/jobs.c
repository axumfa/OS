/* src/jobs.c - job table, states, journal and recovery (Durability and recovery)
 *
 * Rules this file keeps:
 *   1. Every change goes through a line of text: set_state() / job_submit() build the
 *      line, journal_append() puts it on disk, and only then apply() changes the table.
 *   2. apply() never writes to the journal; replay at startup is apply() on every line.
 *   3. A final state (DONE, KILLED TIMEOUT, KILLED SIGNAL, CANCELLED) never changes.
 *   4. jobs[] is an array of pointers: each job_t is malloc'd once and never moves.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "jobs.h"
#include "journal.h"

#ifndef JOURNAL_LINE
#define JOURNAL_LINE 4096
#endif

pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;

static job_t **jobs  = NULL;  /* jobs[n] = job number n, NULL = never issued */
static int     cap   = 0;     /* slots allocated in jobs[] */
static int     count = 0;     /* highest job number issued so far */
static int     jfd   = -1;    /* journal open for appending; -1 until jobs_recover */

/* ---------- small helpers ---------- */

static double now_mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int is_final(jstate_t s)
{
    return s == DONE || s == KILLED_TIMEOUT || s == KILLED_SIGNAL || s == CANCELLED;
}

/* Which changes are allowed. Everything else is refused. */
static int allowed(jstate_t from, jstate_t to)
{
    if (from == QUEUED)  return to == RUNNING || to == CANCELLED;
    if (from == RUNNING) return to == QUEUED || is_final(to);
    return 0;                                  /* final states never change */
}

/* "T12-7" -> 7. Only the exact prefix followed by digits, no leading zero.
   Does not look at the table, so it is safe without the lock. */
static int parse_num(const char *id)
{
    size_t plen = strlen(TEAM_PREFIX);
    if (id == NULL || strncmp(id, TEAM_PREFIX, plen) != 0)
        return -1;
    const char *p = id + plen;
    if (*p < '1' || *p > '9')
        return -1;
    char *end;
    errno = 0;
    long n = strtol(p, &end, 10);
    if (*end != '\0' || errno == ERANGE || n > 1000000000L)
        return -1;
    return (int)n;
}

/* Make jobs[n] a valid slot, doubling the array as needed.
   Only the array of pointers moves; the jobs themselves never do. */
static int ensure_cap(int n)
{
    if (n < cap)
        return 0;
    int nc = cap ? cap : 64;
    while (nc <= n)
        nc *= 2;
    job_t **p = realloc(jobs, (size_t)nc * sizeof *p);
    if (p == NULL)
        return -1;                             /* old array is still valid */
    memset(p + cap, 0, (size_t)(nc - cap) * sizeof *p);
    jobs = p;
    cap = nc;
    return 0;
}

/* The words after the id in a status line: "QUEUED", "DONE 0", "KILLED SIGNAL 9" ... */
static void state_words(jstate_t s, int code, char *buf, size_t n)
{
    switch (s) {
    case QUEUED:         snprintf(buf, n, "QUEUED");               break;
    case RUNNING:        snprintf(buf, n, "RUNNING");              break;
    case DONE:           snprintf(buf, n, "DONE %d", code);        break;
    case KILLED_TIMEOUT: snprintf(buf, n, "KILLED TIMEOUT");       break;
    case KILLED_SIGNAL:  snprintf(buf, n, "KILLED SIGNAL %d", code); break;
    case CANCELLED:      snprintf(buf, n, "CANCELLED");            break;
    }
}

/* The reverse: "KILLED SIGNAL 9" -> KILLED_SIGNAL, 9. Returns 0, or -1 if not understood. */
static int parse_state(const char *w, jstate_t *s, int *code)
{
    int end = -1;
    *code = 0;
    if (strcmp(w, "QUEUED") == 0)         { *s = QUEUED;         return 0; }
    if (strcmp(w, "RUNNING") == 0)        { *s = RUNNING;        return 0; }
    if (strcmp(w, "KILLED TIMEOUT") == 0) { *s = KILLED_TIMEOUT; return 0; }
    if (strcmp(w, "CANCELLED") == 0)      { *s = CANCELLED;      return 0; }
    if (sscanf(w, "DONE %d%n", code, &end) == 1 && w[end] == '\0') {
        *s = DONE;
        return 0;
    }
    end = -1;
    if (sscanf(w, "KILLED SIGNAL %d%n", code, &end) == 1 && w[end] == '\0') {
        *s = KILLED_SIGNAL;
        return 0;
    }
    return -1;
}

/* ---------- apply: the only code that changes the table ---------- */

/* Changes the table according to one journal line. Never writes to the journal.
   Returns 0 if the line was applied, -1 if it was skipped. */
static int apply(const char *line)
{
    char id[16];
    int off = -1;

    /* SUBMIT <id> <timeout> <prio> <command> */
    int timeout, prio;
    if (sscanf(line, "SUBMIT %15s %d %d%n", id, &timeout, &prio, &off) == 3 && off > 0) {
        if (line[off] != ' ' || line[off + 1] == '\0')
            return -1;                         /* no command */
        const char *cmd = line + off + 1;      /* everything after one space, spaces kept */
        int n = parse_num(id);
        if (n < 1 || ensure_cap(n) != 0 || jobs[n] != NULL)
            return -1;                         /* bad id, no memory, or duplicate */
        job_t *j = calloc(1, sizeof *j);
        if (j == NULL)
            return -1;
        j->cmd = strdup(cmd);
        if (j->cmd == NULL) {
            free(j);
            return -1;
        }
        snprintf(j->id, sizeof j->id, "%s", id);
        j->num = n;
        j->timeout = timeout;
        j->prio = prio;
        j->state = QUEUED;
        j->worker = -1;
        j->queued_at = now_mono();
        jobs[n] = j;
        if (n > count)
            count = n;
        return 0;
    }

    /* STATE <id> <state words> */
    off = -1;
    if (sscanf(line, "STATE %15s %n", id, &off) == 1 && off > 0) {
        int n = parse_num(id);
        if (n < 1 || n > count || jobs[n] == NULL)
            return -1;                         /* unknown job */
        jstate_t s;
        int code;
        if (parse_state(line + off, &s, &code) != 0)
            return -1;
        job_t *j = jobs[n];
        j->state = s;
        j->code = code;
        if (s == QUEUED) {                     /* back in the queue: no worker, age restarts */
            j->worker = -1;
            j->queued_at = now_mono();
        }
        return 0;
    }

    return -1;                                 /* a line we don't understand */
}

/* ---------- the one function that changes a state ---------- */

/* Check, write the line to disk, then apply it. Returns 0, or -1 if refused or not written. */
static int set_state(job_t *j, jstate_t s, int code)
{
    if (!allowed(j->state, s))
        return -1;                             /* e.g. anything out of a final state */

    char words[48], line[JOURNAL_LINE];
    state_words(s, code, words, sizeof words);
    snprintf(line, sizeof line, "STATE %s %s", j->id, words);

    if (journal_append(jfd, line) != 0)        /* FIRST: on disk, or nothing changes */
        return -1;
    apply(line);                               /* THEN: the table */
    return 0;                                  /* LAST: the caller answers the client */
}

/* ---------- the API in jobs.h ---------- */

int jobs_recover(const char *path)
{
    char line[JOURNAL_LINE];
    int applied = 0, skipped = 0, requeued = 0;

    /* 1. Replay: apply every line, top to bottom. jfd is still -1, so nothing is written. */
    int r = journal_read_open(path);
    while (journal_next(r, line, sizeof line) == 1) {
        if (apply(line) == 0)
            applied++;
        else
            skipped++;
    }
    journal_read_close(r);

    /* 2. Jobs that were RUNNING when the server died run again from the start.
          Not journalled: after another crash, replay would requeue them again anyway. */
    double now = now_mono();
    for (int n = 1; n <= count; n++) {
        job_t *j = jobs[n];
        if (j != NULL && j->state == RUNNING) {
            j->state = QUEUED;
            j->worker = -1;
            j->queued_at = now;
            requeued++;
        }
    }

    /* 3. Output files go here. */
    if (mkdir(OUT_DIR, 0755) != 0 && errno != EEXIST) {
        perror("server: mkdir " OUT_DIR);
        return -1;
    }

    /* 4. Only now open the journal for appending (it also cuts a half-written last line). */
    jfd = journal_open(path);
    if (jfd < 0) {
        perror("server: journal_open");
        return -1;
    }

    printf("server: recovered %d jobs from %s (%d lines applied, %d skipped, %d requeued)\n",
           count, path, applied, skipped, requeued);
    fflush(stdout);
    return 0;
}

const char *job_submit(const char *cmd, int timeout, int prio)
{
    if (cmd == NULL || cmd[0] == '\0' || strchr(cmd, '\n') != NULL || strlen(cmd) > CMD_MAX)
        return NULL;
    if (timeout < 1 || prio < 0 || prio > 9)
        return NULL;

    int n = count + 1;                         /* ids are taken inside the lock: never twice */
    if (ensure_cap(n) != 0)                    /* grow BEFORE journalling, so a full memory */
        return NULL;                           /* can't leave a journalled job out of the table */

    char line[JOURNAL_LINE];
    snprintf(line, sizeof line, "SUBMIT %s%d %d %d %s", TEAM_PREFIX, n, timeout, prio, cmd);

    if (journal_append(jfd, line) != 0)        /* FIRST: on disk */
        return NULL;
    if (apply(line) != 0)                      /* THEN: the table */
        return NULL;
    return jobs[n]->id;                        /* LAST: the caller sends this id */
}

job_t *job_find(const char *id)
{
    int n = parse_num(id);
    if (n < 1 || n > count)
        return NULL;
    return jobs[n];
}

int job_status(const char *id, char *out, size_t n)
{
    job_t *j = job_find(id);
    if (j == NULL)
        return -1;
    char words[48];
    state_words(j->state, j->code, words, sizeof words);
    snprintf(out, n, "%s %s", j->id, words);
    return 0;
}

int job_cancel(const char *id, int *running_on)
{
    *running_on = -1;
    job_t *j = job_find(id);
    if (j == NULL)
        return CANCEL_UNKNOWN;
    if (is_final(j->state))
        return CANCEL_FINISHED;

    int was_running = (j->state == RUNNING);
    if (set_state(j, CANCELLED, 0) != 0)
        return CANCEL_ERROR;
    if (was_running)
        *running_on = j->worker;               /* worker stays recorded until its report frees the slot */
    return CANCEL_OK;
}

int job_start(job_t *j, int worker)
{
    if (j == NULL || j->state != QUEUED)
        return -1;
    if (set_state(j, RUNNING, 0) != 0)
        return -1;
    j->worker = worker;                        /* runtime only: worker ids mean nothing after a restart */
    return 0;
}

int job_save_output(const char *id, const char *data, size_t n)
{
    if (parse_num(id) < 1)                     /* only well-formed ids become file names */
        return -1;

    char path[64], tmp[72];
    snprintf(path, sizeof path, "%s/%s", OUT_DIR, id);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, data + done, n - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        done += (size_t)w;
    }
    if (fsync(fd) != 0) {                      /* the bytes are on the disk */
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) != 0) {              /* atomic: readers see the old file or the whole new one */
        unlink(tmp);
        return -1;
    }
    int dfd = open(OUT_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {                            /* make the rename itself durable */
        fsync(dfd);
        close(dfd);
    }
    return 0;
}

int job_report(int worker, const char *id, const char *result)
{
    job_t *j = job_find(id);
    if (j == NULL || j->worker != worker)
        return 0;                              /* not sent to this worker: stale or duplicate */

    jstate_t s;
    int code;
    if (parse_state(result, &s, &code) == 0 && is_final(s)) {
        if (j->state == RUNNING && set_state(j, s, code) != 0) {
            fprintf(stderr, "server: could not journal the result of %s\n", j->id);
        }
        /* already final (e.g. CANCELLED while running): the report is ignored */
    }
    j->worker = -1;                            /* the slot is freed exactly once */
    return 1;
}

void jobs_worker_gone(int worker)
{
    for (int n = 1; n <= count; n++) {
        job_t *j = jobs[n];
        if (j == NULL || j->worker != worker)
            continue;
        if (j->state == RUNNING)
            set_state(j, QUEUED, 0);           /* journalled; apply() also clears the worker */
        j->worker = -1;                        /* cancelled jobs waiting for this worker's report */
    }
}

int job_output_path(const char *id, char *path, size_t n)
{
    job_t *j = job_find(id);
    if (j == NULL)
        return -1;
    if (!is_final(j->state))
        return 1;
    snprintf(path, n, "%s/%s", OUT_DIR, j->id);
    return 0;
}

int jobs_count(void)
{
    return count;
}

job_t *jobs_at(int i)
{
    if (i < 1 || i > count)
        return NULL;
    return jobs[i];
}
