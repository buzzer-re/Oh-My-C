/* usage.h - `/usage` in the interactive UI (usage.c) and the per-turn usage row (chat.c): ports of omp
 * packages/tui/src/overlays/{usage-dashboard,usage-row,reset-usage-selector}.ts and command-controller.ts
 * renderUsageReports. */
#ifndef OMC_UI_USAGE_H
#define OMC_UI_USAGE_H

#include "core/core.h"
#include "core/json.h"

typedef struct ui ui_t;

/* `/usage [show|reset [target]]`: the dashboard (reports fetched off the UI thread), the reset picker or a reset */
void ui_usage_command(ui_t *u, const char *args);
bool ui_usage_dashboard_open(void);

/* the classic per-account report the dashboard's Details view shows (owned, "\n"-joined lines) */
char *ui_usage_detail(const json_t *reports, double now, int width, const char *active_provider, const json_t *identity,
                      const json_t *selectors, const json_t *unavailable);
/* per-local-day {day, cost, requests} of the assistant requests in the session files under sessions_dir (the
 * activity heatmap's input; owned array, oldest first) */
void ui_usage_load_activity(const char *sessions_dir, json_t **points_out);

/* usage-row.ts: the dim metric strip under a finished turn (`display.showTokenUsage`). usage is the
 * assistant message's usage; duration_ms / ttft_ms / timestamp / turn_ms are 0 when unknown. Owned. */
char *ui_usage_row(const json_t *usage, double duration_ms, double ttft_ms, double timestamp, double turn_ms);
/* chat.c: the prompt->yield anchor of the running turn (a user-attributed prompt's timestamp) and the live row
 * after an assistant message_end (no-op unless display.showTokenUsage and the request was billed) */
void ui_usage_turn_start(double ts);
void ui_usage_row_live(ui_t *u, const json_t *msg);
/* chat.c: a turn_end of the viewed session: with display.stepSummaries, the step's live usage row asks the `tiny`
 * role's model for its caption (`› …` above the metrics) once the step called tools */
void ui_step_caption_turn_end(ui_t *u, const json_t *msg, const json_t *tool_results);

#endif
