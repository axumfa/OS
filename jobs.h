#ifndef JOBS_H
#define JOBS_H

#include <pthread.h>
#include <stddef.h>

#ifndef TEAM_PREFIX
#define TEAM_PREFIX  "T12-"      /* your real team number */
#endif
#define JOURNAL_PATH "jobs.log"
#define OUT_DIR      "out"
#define CMD_MAX      3900

typedef enum {
    QUEUED,
    RUNNING,
    DONE,
    KILLED_TIMEOUT,
    KILLED_SIGNAL,
    CANCELLED
} jstate_t;

typedef struct {
    char id[16];
    int num;
    char *cmd;
    int timeout;
    int prio;
    jstate_t state;
    int code;
    int worker;
    double queued_at;
} job_t;

enum { CANCEL_OK = 0, CANCEL_FINISHED = 1, CANCEL_UNKNOWN = 2, CANCEL_ERROR = 3 };

/* Only server.c takes this lock. Call every function below with it held,
   except jobs_recover (once, before listen) and job_save_output. */
extern pthread_mutex_t table_lock;

int jobs_recover(const char *path);

const char *job_submit(const char *cmd, int timeout, int prio);

job_t *job_find(const char *id);

int job_status(const char *id, char *out, size_t n);

int job_cancel(const char *id, int *running_on);

int job_start(job_t *j, int worker);

int job_save_output(const char *id, const char *data, size_t n);

int job_report(int worker, const char *id, const char *result);

void jobs_worker_gone(int worker);

int job_output_path(const char *id, char *path, size_t n);

int jobs_count(void);
job_t *jobs_at(int i);

#endif
