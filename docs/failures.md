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
