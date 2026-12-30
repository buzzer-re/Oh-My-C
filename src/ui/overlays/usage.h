/* usage.h - the `/usage` dashboard's state, between its two halves: ui/usage.c (reports, cards, activity, and the rows a text terminal
 * gets) and ui/overlays/usage_dashboard.c (the sheet of a Tern terminal). */
#ifndef OMC_UI_OVERLAYS_USAGE_H
#define OMC_UI_OVERLAYS_USAGE_H

#include "config/usage.h"
#include "ui/overlays/common.h"
#include "ui/usage.h"

#define ULTRA "google-ai-ultra"
#define CARD_MAX_WINDOWS 4

/* ---------- the model (panels/usage-dashboard-model.ts) ---------- */

/* one quota bucket of a provider: the mean across its accounts */
typedef struct {
    char *label, *tag;
    bool has_f;
    double f;
    const char *status;
    bool has_reset;
    double reset_ms;
    char *used_text;
    json_t *allowance; /* natively: a pooled allowance, one account's own limit */
} uquota_t;

/* purchased credits of an account where they pay or a cap stops them */
typedef struct {
    char *account;
    usage_credits_summary_t s;
} ucredits_t;

typedef struct {
    char *provider, *name;
    int accounts;
    strvec_t unavailable;
    VEC(uquota_t) windows;
    bool unlimited, idle;
    strvec_t notes;
    bool has_resets;
    int64_t banked, redeemable;
    bool has_exp;
    double exp_ms;
    strvec_t reasons;
    VEC(ucredits_t) credits;
    strvec_t daybreak;
    double worst;
} ucard_t;
typedef VEC(ucard_t) ucards_t;

typedef struct udash udash_t;

/* creditAccountLabel: whose credits a row names; Codex workspaces that share an email carry their workspace (owned) */
char *usage_credit_account(const json_t *report, const json_t *peers, size_t index);

typedef struct {
    int refs;   /* the dashboard's and the worker's (handed to the posted callback) */
    tui_t *tui;
    udash_t *d; /* NULL once the dashboard closed */
    json_t *result;
    bool failed;
    char *error;
} udash_job_t;

struct udash {
    tui_component_t base;
    ui_t *u;
    json_t *reports;
    json_t *unavailable;
    ucards_t cards;
    double now;
    bool refreshing;
    char *refresh_error;
    bool detail;
    int scroll;
    json_t *activity; /* NULL while loading: [{day, cost, requests}] */
    char *activity_error;
    bool syncing;
    int detail_w;
    strvec_t detail_cache;
    int viewport;
    udash_job_t *activity_job, *refresh_job;
    tui_scroll_req_t scrolled;
    uint32_t rev; /* natively: moved by every change it shows */
};

/* buildProviderCards. `native`: as omp 19.8.11 does; a text terminal's grid leaves out what a spent longer window does to a shorter one,
 * and pools Google AI Ultra's accounts */
void usage_cards(const json_t *reports, double now, const json_t *unavailable, bool native, ucards_t *out);
void usage_cards_free(ucards_t *c);
const char *usage_card_status(const ucard_t *c); /* accounts without a report raise it to a warning */

/* ---------- activity ---------- */

typedef struct {
    char day[11]; /* YYYY-MM-DD */
    double cost, requests;
} upoint_t;
typedef VEC(upoint_t) upoints_t;

/* week columns, Monday first, ending with today's */
typedef struct {
    int weeks;
    const char *month_labels[64];
    int cells[7][64]; /* a level 0..4, -1: after today */
    double total_cost, total_requests;
    time_t start, today;
} ucalendar_t;

extern const char *const USAGE_MONTHS[12];
void usage_points(const json_t *activity, upoints_t *out);
const upoint_t *usage_point(const upoints_t *p, const char *day); /* NULL: nothing that day */
void usage_calendar(const upoints_t *pts, int weeks, time_t today, ucalendar_t *h);
time_t usage_day(time_t midnight, int days);     /* local midnight of the day `days` later */
time_t usage_midnight(time_t t);
void usage_day_iso(time_t t, char buf[11]);      /* YYYY-MM-DD */
bool usage_allowance_critical(const json_t *limit);
char *usage_format_allowance(const json_t *limit); /* `42.5% used (57.5% remaining)`; NULL without a fraction */

void udash_view(udash_t *d, bool detail);
void udash_refresh(udash_t *d);
void udash_close(udash_t *d);
void udash_native(udash_t *d); /* gives the component its description */
tui_node_t *udash_sheet(const udash_t *d); /* the sheet, without handlers (owned) */

#endif
