/* program_resume.h - OSC 7577 Program Resume Protocol (port of omp utils/program-resume.ts and program-resume-token.ts;
 * https://www.superlogical.com/rex/docs/build/program-resume).
 *
 * A terminal that hands the program a token in OSC7577_TOKEN is told the command that brings the session back, `omc --restore <file>
 * <flags>`, and its directory, signed with the token: as the session starts, reaches the disk, switches or moves. A quit takes the
 * record back; a signal, a lost terminal, a crash and /restart leave it, so that the terminal starts the session again. A launcher that
 * wraps omc passes `--resume-prefix '<json argv array>'`: the reported command starts with those words. */
#ifndef OMC_CODING_PROGRAM_RESUME_H
#define OMC_CODING_PROGRAM_RESUME_H

#include "core/core.h"

/* Keeps the token to itself and takes it out of the environment, before anything can start a child. */
void program_resume_capture_token(void);
const char *program_resume_token(void); /* borrowed; NULL: the terminal gave none. For /restart's replacement on the same terminal. */

typedef struct {
    char *(*session_file)(void *ud);  /* owned; NULL while the session is not on disk */
    char *(*cwd)(void *ud);           /* owned */
    bool (*write)(void *ud, const char *seq); /* false: there is no terminal */
    void *ud;
} program_resume_source_t;

void program_resume_init(const program_resume_source_t *source); /* and the first report */
void program_resume_report(void);  /* when the command or the directory changed; one that cannot be said clears the record */
void program_resume_resend(void);  /* again with a new time: back from a stop */
bool program_resume_active(void);  /* the terminal holds a record of this session */
void program_resume_clear(void);   /* a quit: the record goes, and no late call reports again */
void program_resume_dispose(void); /* no more reports, the record stays */

/* ---------- for tests ---------- */

char *program_resume_format(const strvec_t *argv, const char *cwd, const char *token, int64_t pid, int64_t time); /* owned; NULL: not allowed */
char *program_resume_format_clear(const char *token, int64_t pid, int64_t time);
strvec_t program_resume_prefix(const char *raw); /* parseResumePrefix; empty for anything invalid */

#endif
