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

/* usage-row.ts USAGE_ITEMS: the facts usage lines show (display.usage.items); `turn.*` draw the line under the answer
 * that ends a turn, `request.*` a row under each request */
enum {
    UI_USAGE_TURN_TIME = 1 << 0,
    UI_USAGE_TURN_TOKENS = 1 << 1,
    UI_USAGE_TURN_COST = 1 << 2,
    UI_USAGE_REQ_STAMP = 1 << 3,
    UI_USAGE_REQ_DELTA = 1 << 4,
    UI_USAGE_REQ_DURATION = 1 << 5,
    UI_USAGE_REQ_INPUT = 1 << 6,
    UI_USAGE_REQ_OUTPUT = 1 << 7,
    UI_USAGE_REQ_CACHE = 1 << 8,
    UI_USAGE_REQ_TTFT = 1 << 9,
    UI_USAGE_REQ_RATE = 1 << 10,
    UI_USAGE_REQ_COST = 1 << 11,
};
#define UI_USAGE_TURN (UI_USAGE_TURN_TIME | UI_USAGE_TURN_TOKENS | UI_USAGE_TURN_COST)
#define UI_USAGE_REQUEST 0xff8u
/* usageItems: display.usage.items, none while display.usage.enabled is off */
unsigned ui_usage_items(void);
/* usageMetrics: a request's dim metric strip (`⤵ 18K  ⤴ 640  💾 12K`) of the selected `request.*` items. usage is the
 * assistant message's usage; duration_ms / ttft_ms / timestamp / turn_ms are 0 when unknown. NULL when nothing shows.
 * Owned. */
char *ui_usage_row(const json_t *usage, double duration_ms, double ttft_ms, double timestamp, double turn_ms, unsigned items);
/* the same for a Tern terminal: {line: `18:02 · in 18K · out 640 · 42.1 tok/s`, stamp?: the exact time} (owned) */
json_t *ui_usage_native(const json_t *usage, double duration_ms, double ttft_ms, double timestamp, double turn_ms, unsigned items);
/* formatTurnUsage: `4.0s · 3K tok · $0.02 this turn` of the selected `turn.*` items (elapsed_ms 0 = unknown); NULL when
 * none shows. Owned. */
char *ui_usage_turn_line(double elapsed_ms, double input, double output, double cost, unsigned items);
/* chat.c TurnUsageTally: a turn's prompt starts its clock (live message_start), a run's start drops a clock older
 * than the last run's end, and an assistant message_end (before u->cur_assistant is let go) adds its request: the
 * line under the answer that ends the run, and the request's row */
void ui_usage_observe(const json_t *msg);
void ui_usage_run_start(void);
void ui_usage_run_end(void);
void ui_usage_row_live(ui_t *u, const json_t *msg);
/* chat.c: a turn_end of the viewed session: with display.stepSummaries, the step's live usage row asks the `tiny`
 * role's model for its caption (`› …` above the metrics) once the step called tools */
void ui_step_caption_turn_end(ui_t *u, const json_t *msg, const json_t *tool_results);

#endif
