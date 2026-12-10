/* transcript.h - portable session transcripts (omc-only: /export-transcript, /import-transcript).
 *
 * A transcript is one JSONL file that carries a whole session to another machine:
 *   {"type":"omc-transcript","version":1, omcVersion, exportedAt, home, agentDir, sessionDir, sessionFile, cwd}
 *   the session header ({"type":"session",...}) with every entry after it, images inline
 *   {"type":"omc-transcript-file","path":"artifacts/<rel>"|"local/<rel>","encoding":"utf8"|"base64","data":...}
 * Importing writes a new session (fresh id) for the importing cwd, with every folder reference of the source machine
 * (artifacts and session dirs, agent dir, cwd, home, plus explicit OLD=NEW maps) rewritten to this one's. Signed or
 * encrypted payloads (thinking blocks, signatures, encrypted reasoning, images) are left byte-identical. */
#ifndef OMC_TRANSCRIPT_H
#define OMC_TRANSCRIPT_H

#include "session/session.h"

#define TRANSCRIPT_VERSION 1

typedef struct {
    size_t entries;      /* session entries written */
    size_t files;        /* artifact / local:// files carried */
    size_t dropped_dirs; /* additional workspace dirs that do not exist here (import only) */
} transcript_stats_t;

/* Write `s` to `out` (absolute). 0, or -1 with *err (owned). */
int transcript_export(session_t *s, const char *out, transcript_stats_t *st, char **err);

/* Read the transcript at `in` and write it as a new session of `cwd` in `session_dir` (NULL: the cwd's default
 * sessions dir). `maps` holds extra "OLD=NEW" folder rewrites. Returns the new session file (owned), or NULL with
 * *err (owned). */
char *transcript_import(const char *in, const char *cwd, const char *session_dir, const strvec_t *maps,
                        transcript_stats_t *st, char **err);

/* Replace each `from[i]` with `to[i]` where it appears as a whole path prefix in `s` (the longest match wins; a match
 * is neither preceded nor followed by a file name character). NULL when nothing changed, else owned. */
char *transcript_rewrite_paths(const char *s, size_t len, const strvec_t *from, const strvec_t *to, size_t *out_len);

#endif
