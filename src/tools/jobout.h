/* jobout.h - the output a background job keeps, line-addressable (port of omp async/job-output.ts): a bounded journal
 * of the job's own stdout+stderr (LineJournal; the last 1 MiB kept, line numbers counted from the first byte) and the
 * file a job redirects its output into. `wait` reads their new complete lines as `<tail src=… offset=N>` blocks and
 * proc://<id>/streams lists and pages them. Lines are normalized as omp's: ANSI escapes stripped, the text after the
 * last carriage return kept, tabs expanded, controls dropped. */
#ifndef OMC_JOBOUT_H
#define OMC_JOBOUT_H

#include "core/core.h"

#define JOBOUT_RETAINED_BYTES (1024 * 1024)
#define JOBOUT_RESULT_TAIL_LINES 20 /* RESULT_TAIL_LINES: a settled shell job's last lines */

typedef struct ljournal ljournal_t;

typedef struct {
    int64_t lines;      /* complete lines written (a closed stream's last fragment counts) */
    int64_t first_kept; /* first line still retained */
    int64_t bytes;      /* bytes written */
    int64_t modified;   /* epoch ms of the last write, 0 none */
    bool open, partial, binary;
} jobout_info_t;

/* a journal, shared by reference (the jobs one shell command left share its output pipe) */
ljournal_t *lj_new(void);
ljournal_t *lj_ref(ljournal_t *lj);
void lj_unref(ljournal_t *lj);
void lj_push(ljournal_t *lj, const char *data, size_t len);
void lj_end(ljournal_t *lj); /* the writers are gone */
void lj_info(ljournal_t *lj, jobout_info_t *info);
/* lines from line `from` (1-based) on, at most `max`; `newest`: the last `max` of them. Returns the number of the first
 * line returned (lines in *out, normalized and owned). */
int64_t lj_read(ljournal_t *lj, int64_t from, int64_t max, bool newest, strvec_t *out);

/* the same for a regular file (a job's `> log`): the info of its last JOBOUT_RETAINED_BYTES; false when unreadable */
bool jobout_file_info(const char *path, jobout_info_t *info);
int64_t jobout_file_read(const char *path, int64_t from, int64_t max, bool newest, strvec_t *out);

/* one line as a stream page shows it (normalize in job-output.ts), owned */
char *jobout_normalize_line(const char *s, size_t len);

#endif
