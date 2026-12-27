/* interactive.h - private interface between the interactive controller (interactive.c) and its input
 * queue controller (iqueue.c: message queue, follow-up/dequeue/interrupt keys, `!cmd`, /compact,
 * /handoff and /queue off the UI thread). Everything here runs on the UI thread. */
#ifndef OMC_MODES_INTERACTIVE_H
#define OMC_MODES_INTERACTIVE_H

#include "ui/ui.h"

/* interactive.c */
void ix_start_prompt(ui_t *u, const char *text);      /* draw the user message, start a run */
void ix_start_prompt_with(ui_t *u, const char *text, json_t *attachments); /* ... with staged images (owned) */
void ix_start_prompt_message(ui_t *u, json_t *m); /* a built user message (owned), sent as written, drawn at message_start */
void ix_cycle_thinking(ui_t *u);                       /* app.thinking.cycle and the composer's effort control */
bool ix_handle_command(ui_t *u, const char *line);    /* built-in slash command; false if unknown */
/* isSubagentCommand: whether a focused subagent view runs `/name args` against the viewed session */
bool ix_subagent_command(const char *name, const char *args);
void ix_start_queued_run(ui_t *u);                    /* run that delivers the agent's queued messages */
void ix_start_hidden(ui_t *u, const char *text, const char *ctype); /* synthetic prompt (not drawn) */
void ix_resume(ui_t *u);   /* the `.`/`c` continue shortcut */
void ix_job_wake(ui_t *u); /* deliver background results that settled while the session could not take them */
void ix_history_add(ui_t *u, const char *text);       /* editor + persisted prompt history */
/* #runSideFileCommand: a `side: true` file command answers as a /btw side question; false otherwise */
bool ix_side_file_command(ui_t *u, const char *text);
bool ix_is_skill_command(ui_t *u, const char *text);  /* isKnownSkillCommand */
bool ix_composer_has_draft(ui_t *u);                  /* #composerHasDraft: trimmed text (image chips included) */
/* #invokeSkillCommand: build the skill-prompt message and run it (or queue it as a steer / follow-up while
 * streaming); a skill that fails to load reports "Failed to load skill: ..." and restores the draft */
void ix_invoke_skill(ui_t *u, const char *text, json_t *attachments, bool follow_up);
/* Fork from here: the session moves onto a new file holding the conversation up to `entry_id`, once a running turn stopped */
void ix_fork_at(ui_t *u, const char *entry_id);
void ix_async_wait_restore(ui_t *u);
bool ix_plan_review_open(void);
size_t ix_schedule_count(void); /* the /schedule'd prompts pending */ /* a Plan Review awaits the user's pick (idle maintenance waits) */ /* the working row's label for a run waiting on background work */
/* the same with CLI stdin / @file `context` joined onto the skill's args (submitCliPrompt) */
void ix_invoke_skill_ctx(ui_t *u, const char *text, const char *context, json_t *attachments, bool follow_up);

/* iqueue.c */
/* Enter (text already trimmed and taken from the editor; attachments: staged images [{image, path?}], owned) */
void iq_submit(ui_t *u, const char *text, json_t *attachments);
/* ... `loop_body`: the inline prompt of `/loop … <prompt>` (submittedMode "loop": it becomes the loop prompt
 * even when it steers a running turn or queues behind a compaction); `paste_led`: the draft opened with a collapsed
 * paste, so a leading `!` or `$ ` is the paste's (Markdown's `![alt](url)`), never a shell or Python run */
void iq_submit_mode(ui_t *u, const char *text, json_t *attachments, bool loop_body, bool paste_led);
/* isCommandDraft: a `!` shell or `$ ` Python run rather than a message */
bool iq_command_draft(const char *text, bool paste_led);
bool iq_inject(ui_t *u, const char *text, char **reason); /* /btw inject: steer while running, else a new turn; never expanded */
void iq_follow_up(ui_t *u);                           /* app.message.followUp (ctrl+q / ctrl+enter) */
void iq_dequeue(ui_t *u);                             /* app.message.dequeue (alt+up / shift+up) */
bool iq_escape(ui_t *u);                              /* app.interrupt; false when Esc has nothing to do here */
/* #confirmTurnStop: run `stop` now, or once "Stop current turn?" says yes when input.confirmInterrupt is on */
void iq_confirm_turn_stop(ui_t *u, void (*stop)(ui_t *u));
extern bool iq_stop_confirmed; /* set while an explicit stop runs: nothing asks */
void iq_turn_ended(ui_t *u); /* agent_end: the turn's stop dialog closes unanswered */
void iq_flush_deferred(ui_t *u);                      /* record `!`/`$` results that finished mid-run */
bool iq_run_end(ui_t *u);                             /* a run's worker finished; true if it started follow-on work */
void iq_user_message_start(ui_t *u, const json_t *msg); /* user message_start: draw it, refresh the band */
void iq_compact(ui_t *u, const char *arg);            /* /compact [instructions] (Enter) */
/* handleCompactCommand(..., onBeforeFlush): compact with the current model, then then(u, ok, ud) on the UI thread
 * (ok: the compaction committed or there was nothing to compact; false when it failed, was cancelled or busy) */
void iq_compact_then(ui_t *u, void (*then)(ui_t *u, bool ok, void *ud), void *ud);
void iq_handoff(ui_t *u, const char *arg);            /* /handoff */
void iq_queue_command(ui_t *u, const char *text);     /* /queue <message> and the `->` / `=>` shorthand */
bool iq_busy(ui_t *u);                                /* a compaction/handoff runs (input queues behind it) */
void iq_shutdown(ui_t *u);                            /* cancel and join background work */
/* hold typed input behind other background work (branch summary) like a compaction; release delivers it */
void iq_hold(ui_t *u, bool on);

/* treectl.c (SelectorController.showTreeSelector / showUserMessageSelector) */
void tc_tree_open(ui_t *u);   /* /tree: session tree selector, optional branch summary */
void tc_rewind_from_escape(void); /* it was a double Escape that just opened the selector */
void tc_rewind_open(ui_t *u); /* /branch, /rewind, doubleEscapeAction: fullscreen rewind selector */
/* a turn's `edit`, `retry`, `rewind` or `fork` on the message of `role` sent at `at` (ms) */
void tc_turn_action(ui_t *u, const char *turn, const char *role, int64_t at);
void tc_rewind_settled(ui_t *u); /* the turn a rewind or tree pick aborted settled: move now */
/* restoreUnstartedTurn: withdraw the running turn past its prompt (the Edit move): the run stops, the leaf moves past
 * the last user request and its text returns to the editor ahead of what was typed since; no status */
void tc_withdraw_turn(ui_t *u);
bool tc_escape(ui_t *u);      /* app.interrupt while a branch summary runs: abort it */
void tc_shutdown(ui_t *u);    /* join a running branch summary */

/* loopctl.c (InteractiveMode loop mode: /loop, setLoopPrompt, pauseLoop, the auto-resubmit) */
char *lp_command(ui_t *u, const char *args);     /* handleLoopCommand: toggle; the inline prompt (owned) or NULL */
bool lp_enabled(ui_t *u);
void lp_set_prompt(ui_t *u, const char *prompt); /* setLoopPrompt (loop mode on only) */
void lp_capture(ui_t *u, const char *prompt);    /* typed input: the loop prompt only while the loop has none */
bool lp_escape(ui_t *u);                         /* app.interrupt with loop mode on: abort the turn, pause */
bool lp_run_end(ui_t *u);                        /* a run ended idle: schedule the next iteration; true when loop mode is on */
void lp_shutdown(ui_t *u);

/* predictctl.c (composer-prediction-controller.ts) */
void pred_attach(ui_t *u);        /* wire the composer's ghost predictions */
void pred_request(ui_t *u);       /* a run settled done: predict the next message */
void pred_cancel(ui_t *u);        /* abort an in-flight prediction and retire the shown one */
void pred_restore(ui_t *u);       /* a resumed session: revive its journaled, offered prediction */
void pred_shutdown(ui_t *u);      /* teardown: cancel and join the side turns */
void pred_job_done(void *ud);
char *pred_parse_one(const char *reply);                     /* parseComposerPrediction (owned or NULL) */
char *pred_ask(app_t *a, volatile sig_atomic_t *cancel, char **err); /* RPC predict_prompt: one side turn (owned or NULL) */
int pred_timeout_ms(void); /* composer.predictionTimeoutMs, or its default when out of range */
bool pred_parse_many(const char *reply, int max, strvec_t *out); /* parseComposerPredictions */
/* copyctl.c (builtin-collaboration.ts copy / open, SelectorController.showCopySelector) */
void cc_copy_command(ui_t *u, const char *arg); /* /copy [code|cmd|link]: picker or the latest target */
void cc_open_command(ui_t *u, const char *arg); /* /open [link] */
void cc_shutdown(ui_t *u);

/* extractl.c (WP-28 commands: /changelog, /setup, /force, /skillful): true when `cmd` (canonical name; `name` as
 * typed, for usage texts) was handled */
bool xc_command(ui_t *u, const char *cmd, const char *name, const char *arg);
char *xc_description(ui_t *u, const char *name); /* getTuiAutocompleteDescription (owned) or NULL */

/* the startup "What's New" block after the welcome banner (resolved by interactive_startup_changelog) */
void xc_whats_new(ui_t *u, tui_container_t *root);
/* /record: start, or stop and save (the `● REC` status badge); shutdown saves a running one */
void xc_toggle_recording(ui_t *u);
void xc_recording_shutdown(ui_t *u);

/* updatectl.c: the startup update check / update.auto (main.ts checkForNewVersion, auto-update.ts runAutoUpdate).
 * start: off the UI thread, silent on failure; `gate_open` false holds the notice until updatectl_open_gate (setup
 * wizard or startup session picker still up). shutdown: before the TUI is freed. */
void updatectl_start(ui_t *u, bool gate_open);
void updatectl_open_gate(ui_t *u);
void updatectl_shutdown(void);

/* debugctl.c (/debug, Shift+Ctrl+D: debug/index.ts DebugSelectorComponent) */
void dc_debug_open(ui_t *u);
/* `/debug <tool>` (runDebugTool): runs DEBUG_TOOLS entry `id`, or warns on an unknown one */
void dc_debug_run(ui_t *u, const char *id);
/* formatTerminalState over omc's renderer state (owned; exposed for tests) */
char *ui_debug_terminal_state(int cols, int rows, bool sync_output);

#endif
