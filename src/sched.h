#ifndef SCHED_H
#define SCHED_H

#include "jobs.h"

#define AGE_STEP 5

// The server holds table_lock when calling these functions.
// Call sched_init once, before server threads start.
void sched_init(void);
int sched_worker_add(int fd, int k);
void sched_worker_remove(int wid);
void sched_slot_free(int wid);
int sched_worker_fd(int wid);
job_t *sched_pick_next(void);
void sched_dispatch(void);

#endif
