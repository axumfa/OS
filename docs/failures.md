# Failures diary

Every real bug we hit goes here, newest first. Report section 5 ("One real failure")
is picked from this list. Copy the log lines from `tests/logs/` (a failed
`selfcheck.sh` run keeps a copy in `tests/logs/failed-<date>/`).

Format of one entry:

```
## YYYY-MM-DD: short name of the bug
Symptom: what we saw, and which test showed it
Log:     the real lines from tests/logs/...
Cause:   why it happened
Fix:     what we changed (commit id)
Test:    the test that now catches it (e.g. tests/selfcheck.sh row 4)
```

<!-- Add real entries below this line. -->

## 2026-12-18: crash.sh reported finished jobs as lost
Symptom: tests/crash.sh failed "every printed id survived the crashes and finished",
         although the ids were not lost: a moment later they were DONE 0.
Log:     (copy the FAIL lines from tests/logs/failed-<date>/ of that run here)
Cause:   a race in the TEST, not in the server. crash.sh waited only for the
         newest id, then checked all ids once. But after a kill -9 restart, jobs
         that were RUNNING go back to QUEUED, so an OLD job can finish AFTER a
         newer one. The old ones were still running when the check looked.
Fix:     check every id again and again until all are DONE 0, with one shared
         60 s limit (not 60 s per id, so a real loss cannot hang the test for hours).
         Same idea in the new helper wait_all_state in tests/lib.sh.
Test:    tests/crash.sh (fixed); tests/stress.sh uses wait_all_state everywhere.
