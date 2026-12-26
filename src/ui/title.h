/* title.h - what the terminal is told about the session beside the title itself (port of the Tern part of omp utils/title-generator.ts and
 * of #syncTerminalProgress in modes/controllers/event-controller.ts): in a Tern pane the session file (OSC 1337) and the directory
 * (OSC 7), in any terminal that asks for it the command that resumes the session (OSC 7577, coding/program_resume.h), and the busy
 * indicator (OSC 9;4), always in a Tern pane, elsewhere with `terminal.showProgress`. UI thread only. */
#ifndef OMC_UI_TITLE_H
#define OMC_UI_TITLE_H

#include "ui/ui.h"

void ui_title_session_init(ui_t *u);     /* the UI has the terminal: the first reports */
/* reportTernSession: what changed since the last report. After a switch, a fork, a move, a rename. */
void ui_title_session_changed(void);
/* the user quits, so nothing brings the session back; `/restart` hands the terminal to the next omc; a signal or a lost terminal ends the
 * program, and Tern is to bring the session back in this pane */
typedef enum { UI_END_QUIT, UI_END_RESTART, UI_END_KILLED } ui_end_t;
void ui_title_session_end(ui_end_t how);

/* the program works: the main run, an automatic compaction, or the viewed subagent's run */
typedef enum { UI_BUSY_RUN = 1, UI_BUSY_COMPACTION = 2, UI_BUSY_VIEW = 4 } ui_busy_t;
void ui_title_busy(ui_t *u, ui_busy_t what, bool on);

void ui_title_idle(ui_t *u); /* the session is another one: nothing of the old one runs */

char *ui_osc7_url(const char *cwd, const char *host); /* osc7Url; owned */

#endif
