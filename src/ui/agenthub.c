/* agenthub.c - subagent visibility in the interactive UI (ports of omp's tui overlays/agent-hub*.ts,
 * agent-activity.ts, agent-transcript-viewer.ts, running-subagent-badge.ts, coding-agent activity/index.ts,
 * modes/controllers/session-focus-controller.ts and the subagent HUD of modes/interactive-mode.ts):
 *
 *   - the "Subagents · N running" HUD above the working row (display.pinnedAgents, display.subagentLivePreview)
 *   - the Agent Hub (/hub, Alt+A, ←← on an empty composer): Agents roster + inspector, Activity log, r/x revive/kill
 *   - the transcript viewer (Enter on an activity row): an agent's transcript with a message box that prompts it
 *   - session focus (Enter on a roster row): the main view shows the subagent's live session until Esc / ←←
 *
 * The registry (coding/agents.c) is process-global; its change listener posts one coalesced refresh to the UI loop. In a Tern
 * terminal the hub and the viewer are the nodes of overlays/agent_hub.c and overlays/agent_transcript_viewer.c. */
#include "ui/agenthub.h"
#include "modes/tray.h"
#include "ui/title.h"
#include "ui/tools/tc.h"

#include "coding/agents.h"
#include "tools/jobtext.h"
#include "tui/agentcolor.h"
#include "config/settings.h"
#include "config/usage.h"
#include "tui/keys.h"

#include "tui/fuzzy.h"
#include "ui/overlays/common.h"

#include <time.h>

#define HUB_REFRESH_MS 100 /* a Tern terminal's hub: registry changes that come together are read once */

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }
static const char *sym(const char *k) { return tui_sym(k); }

/* append styled text (owned helper result) */
static void put(sb_t *b, char *owned) {
    sb_append(b, owned);
    free(owned);
}
static void putc_s(sb_t *b, tui_tc_t slot, const char *s) { put(b, S(slot, s)); }

static char *bold_fg(tui_tc_t slot, const char *s) {
    char *c = S(slot, s), *r = tui_bold(c);
    free(c);
    return r;
}

#include <ctype.h>
#include <math.h>
#include <strings.h>

/* ---------- formatting (pi-utils format.ts) ---------- */

static char *fmt_age(int64_t secs) {
    if (!secs) return xstrdup("");
    int64_t mins = secs / 60, hours = mins / 60, days = hours / 24, weeks = days / 7, months = days / 30, years = days / 365;
    if (years > 0) return xasprintf("%lldy ago", (long long)years);
    if (months > 0) return xasprintf("%lldmo ago", (long long)months);
    if (weeks > 0) return xasprintf("%lldw ago", (long long)weeks);
    if (days > 0) return xasprintf("%lldd ago", (long long)days);
    if (hours > 0) return xasprintf("%lldh ago", (long long)hours);
    if (mins > 0) return xasprintf("%lldm ago", (long long)mins);
    return xstrdup("just now");
}

static char *age_of(int64_t last_ms) {
    int64_t s = (now_ms() - last_ms + 500) / 1000;
    return fmt_age(MAX(1, s));
}

char *aghub_clock(int64_t ms) {
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    return xasprintf("%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/* formatLocalDateTimeWithOffset */
char *aghub_datetime(int64_t ms) {
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
#ifdef _WIN32
    long off = (long)(_mkgmtime(&tm) - t) / 60; /* no tm_gmtoff: local wall time read as UTC, minus the instant */
#else
    long off = tm.tm_gmtoff / 60;
#endif
    char sign = off >= 0 ? '+' : '-';
    off = labs(off);
    return xasprintf("%04d-%02d-%02d %02d:%02d %c%02ld:%02ld", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                     tm.tm_min, sign, off / 60, off % 60);
}

/* sanitizeDisplaySingleLine: control bytes dropped, line breaks collapsed to one space */
char *aghub_line(const char *s) {
    char *plain = tui_strip_ansi(s ? s : "");
    sb_t b = SB_INIT;
    for (const char *p = plain; *p; p++) {
        if (*p == '\r' || *p == '\n') {
            while (p[1] == '\r' || p[1] == '\n') p++;
            sb_putc(&b, ' ');
        } else if (*p == '\t') sb_putc(&b, ' ');
        else if ((unsigned char)*p >= 0x20 && *p != 0x7f) sb_putc(&b, *p);
    }
    free(plain);
    return sb_detach(&b);
}

/* activityOneLine: whitespace runs collapsed, trimmed */
static char *squash(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') sp = b.len > 0;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *p);
        }
    }
    return sb_detach(&b);
}

static char *trunc_w(const char *s, int w) { return tui_truncate_to_width(s, MAX(0, w), NULL); }

static char *pad_to(const char *s, int w) {
    int vw = tui_visible_width(s);
    if (vw > w) return tui_truncate_to_width(s, w, "");
    sb_t b = SB_INIT;
    sb_append(&b, s);
    tui_sb_spaces(&b, w - vw);
    return sb_detach(&b);
}

static char *key_hints2(const char *a, const char *b) {
    char *x = tui_key_hint(a), *y = tui_key_hint(b), *r = xasprintf("%s/%s", x, y);
    free(x);
    free(y);
    return r;
}

/* ---------- roster helpers (agent-hub-renderer.ts) ---------- */

static int status_order(const char *st) {
    return str_eq(st, "running") ? 0 : str_eq(st, "idle") ? 1 : str_eq(st, "parked") ? 2 : 3;
}

static tui_tc_t status_tone(const char *st) {
    return str_eq(st, "running") ? TUI_TC_ACCENT : str_eq(st, "idle") ? TUI_TC_SUCCESS : str_eq(st, "parked") ? TUI_TC_MUTED : TUI_TC_ERROR;
}

static const char *status_symbol(const char *st) {
    return sym(str_eq(st, "running") ? "status.running"
               : str_eq(st, "idle")  ? "status.enabled"
               : str_eq(st, "parked") ? "status.shadowed"
                                      : "status.aborted");
}

static char *status_glyph(const char *st) { return S(status_tone(st), status_symbol(st)); }

/* hubRowMetrics: observer progress (exact executor usage), else the live session's assistant messages */
bool aghub_metrics(const json_t *ref, aghub_metrics_t *m) {
    memset(m, 0, sizeof *m);
    const json_t *p = json_get_obj(ref, "progress");
    if (!p) return false;
    m->cost = json_get_num(p, "cost", 0);
    m->duration = json_get_int(p, "durationMs", 0);
    m->requests = json_get_int(p, "requests", 0);
    m->tools = json_get_int(p, "toolCount", 0);
    m->tokens = json_get_int(p, "tokens", 0);
    m->ctx_tokens = json_get_int(p, "contextTokens", 0);
    m->ctx_window = json_get_int(p, "contextWindow", 0);
    m->active = true;
    return true;
}

char *aghub_duration(const aghub_metrics_t *m) {
    if (m->duration <= 0) return NULL;
    char *d = fmt_duration(m->duration), *r = xasprintf("%s %s", d, m->active ? "active" : "duration");
    free(d);
    return r;
}

char *aghub_metrics_text(const aghub_metrics_t *m) {
    char *c = usage_fmt_cost(m->cost), *d = aghub_duration(m), *rq = fmt_number((double)m->requests, -1), *tl = fmt_number((double)m->tools, -1),
         *tk = fmt_number((double)m->tokens, -1);
    const char *dot = sym("sep.dot");
    char *r = xasprintf("%s%s%s%s%s req%s%s tools%s%s tok", c, dot, d ? d : "time —", dot, rq, dot, tl, dot, tk);
    free(c), free(d), free(rq), free(tl), free(tk);
    return r;
}

/* formatMetricColumns: fixed cells 8L 13R 8R 9R 8R 8R, one space apart */
static char *metric_columns(const aghub_metrics_t *m, const char *age) {
    char *c = usage_fmt_cost(m->cost), *d = aghub_duration(m), *rq = fmt_number((double)m->requests, -1), *tl = fmt_number((double)m->tools, -1),
         *tk = fmt_number((double)m->tokens, -1);
    char *cells[6];
    cells[0] = xstrdup(c);
    cells[1] = xstrdup(d ? d : "—");
    cells[2] = xasprintf("%s req", rq);
    cells[3] = xasprintf("%s tools", tl);
    cells[4] = xasprintf("%s tok", tk);
    cells[5] = xstrdup(age);
    static const int W[6] = {8, 13, 8, 9, 8, 8};
    sb_t b = SB_INIT;
    for (int i = 0; i < 6; i++) {
        int vw = tui_visible_width(cells[i]);
        char *f = i > 0 && vw > W[i] ? tui_truncate_to_width(cells[i], W[i], NULL) : xstrdup(cells[i]);
        int pad = MAX(0, W[i] - tui_visible_width(f));
        if (i) sb_putc(&b, ' ');
        if (i == 0) {
            sb_append(&b, f);
            tui_sb_spaces(&b, pad);
        } else {
            tui_sb_spaces(&b, pad);
            sb_append(&b, f);
        }
        free(f);
        free(cells[i]);
    }
    free(c), free(d), free(rq), free(tl), free(tk);
    return sb_detach(&b);
}

static char *context_gauge(int64_t tokens, int64_t window) {
    double ratio = window > 0 ? (double)tokens / (double)window : 0;
    if (ratio < 0) ratio = 0;
    if (ratio > 1) ratio = 1;
    int filled = (int)lround(ratio * 10);
    sb_t f = SB_INIT, e = SB_INIT, b = SB_INIT;
    for (int i = 0; i < filled; i++) sb_append(&f, "━");
    for (int i = filled; i < 10; i++) sb_append(&e, "─");
    if (f.len) put(&b, S(TUI_TC_ACCENT, f.s));
    if (e.len) put(&b, S(TUI_TC_DIM, e.s));
    char *t = fmt_number((double)tokens, -1), *w = fmt_number((double)window, -1);
    sb_appendf(&b, " %s/%s %ld%%", t, w, lround(ratio * 100));
    free(t), free(w);
    sb_free(&f), sb_free(&e);
    return sb_detach(&b);
}

char *aghub_model(const json_t *ref, const char **level, tui_tc_t *color) {
    const char *resolved = json_get_str(json_get_obj(ref, "progress"), "resolvedModel"), *lv = json_get_str(ref, "thinking");
    ai_effort_t e;
    *level = NULL;
    if (!resolved) resolved = json_get_str(ref, "model");
    if (!resolved) return NULL;
    if (lv && json_get_bool(ref, "reasoning", false) && effort_parse(lv, &e) == 0 && e != EFFORT_OFF) {
        *level = lv;
        *color = (tui_tc_t)(TUI_TC_THINKING_OFF + (int)e);
    }
    const char *slash = strchr(resolved, '/');
    return aghub_line(slash ? slash + 1 : resolved);
}

/* modelBadge: the model + the thinking level when shown */
static char *model_badge(const json_t *ref) {
    const char *lv;
    tui_tc_t color;
    char *label = aghub_model(ref, &lv, &color);
    if (!label) return NULL;
    sb_t b = SB_INIT;
    put(&b, S(TUI_TC_MUTED, label));
    free(label);
    if (lv) {
        char key[40];
        snprintf(key, sizeof key, "thinking.%s", lv);
        sb_putc(&b, ' ');
        put(&b, S(color, *sym(key) ? sym(key) : lv));
    }
    return sb_detach(&b);
}

/* the roster's one-line task (agentTask): description, else the assignment, else the progress task (the assignment
 * rendered into the subagent template), else the activity */
const char *aghub_task(const json_t *ref) {
    const json_t *p = json_get_obj(ref, "progress");
    const char *t = json_get_str(p, "description");
    if (!t) t = json_get_str(p, "assignment");
    if (!t) t = json_get_str(p, "task");
    if (!t) t = json_get_str(ref, "activity");
    return t;
}

/* taskSummary: the task on one line, without the subagent template's `Complete assignment thoroughly:` lead (owned) */
char *aghub_task_summary(const char *task) {
    static const char lead[] = "complete assignment thoroughly:";
    const char *p = task;
    while (isspace((unsigned char)*p)) p++;
    if (!strncasecmp(p, lead, sizeof lead - 1)) {
        p += sizeof lead - 1;
        while (isspace((unsigned char)*p)) p++;
        task = p;
    }
    return aghub_line(task);
}

char *aghub_current(const json_t *ref) {
    const json_t *p = json_get_obj(ref, "progress");
    const char *tool = json_get_str(p, "currentTool"), *args = json_get_str(p, "currentToolArgs"), *intent = json_get_str(p, "lastIntent"),
               *activity = json_get_str(ref, "activity");
    if (tool) return args ? xasprintf("%s%s%s", tool, sym("sep.dot"), args) : xstrdup(tool);
    return intent ? tool_intent_label(intent) : activity ? xstrdup(activity) : NULL;
}

/* ---------- activity rows (agent-activity.ts + activity/index.ts over in-memory transcripts) ---------- */

static void arow_free(aghub_act_t *r) {
    free(r->id), free(r->agent), free(r->title), free(r->summary), free(r->tool);
}

static void arows_clear(aghub_acts_t *v) {
    for (size_t i = 0; i < v->n; i++) arow_free(&v->v[i]);
    v->n = 0;
}

static void arow_push(aghub_acts_t *v, const char *id, const char *agent, int64_t ts, int kind, const char *title,
                      const char *summary, int status, const char *tool) {
    aghub_act_t r = {xstrdup(id), xstrdup(agent), ts, kind, status, xstrdup(title ? title : ""), xstrdup(summary ? summary : ""),
                tool ? xstrdup(tool) : NULL, false};
    vec_push(v, r);
}

/* activitySummaryLabel: the full intent stays searchable, the list shows its headline */
char *aghub_act_summary(const aghub_act_t *r) { return r->intent ? tool_intent_label(r->summary) : xstrdup(r->summary); }

static int arow_cmp(const void *a, const void *b) {
    const aghub_act_t *x = a, *y = b;
    if (x->ts != y->ts) return x->ts < y->ts ? -1 : 1;
    return strcmp(x->id, y->id);
}

/* activityRowsFromProgress */
static void live_rows(const json_t *ref, int64_t last_update, aghub_acts_t *out) {
    const json_t *p = json_get_obj(ref, "progress");
    if (!p) return;
    const char *id = json_get_str(ref, "id");
    const json_t *recent = json_get_arr(p, "recentTools");
    for (size_t i = json_len(recent); i > 0; i--) {
        const json_t *t = json_at(recent, i - 1);
        int64_t end = json_get_int(t, "endMs", last_update);
        char *rid = xasprintf("live:%s:tool:%lld:%zu", id, (long long)end, i - 1);
        const char *tool = json_get_str(t, "tool");
        const char *args = json_get_str(t, "args");
        arow_push(out, rid, id, end, AK_TOOL, tool, args && *args ? args : tool, AS_SUCCESS, tool);
        free(rid);
    }
    const char *cur = json_get_str(p, "currentTool");
    if (cur) {
        char *rid = xasprintf("live:%s:current-tool", id);
        const char *sum = json_get_str(p, "lastIntent");
        bool is_intent = sum != NULL;
        if (!sum) sum = json_get_str(p, "currentToolArgs");
        if (!sum) sum = cur;
        arow_push(out, rid, id, json_get_int(p, "currentToolStartMs", last_update), AK_TOOL, cur, sum, AS_PENDING, cur);
        out->v[out->n - 1].intent = is_intent;
        free(rid);
    }
    const char *st = json_get_str(p, "status");
    char *rid = xasprintf("live:%s:lifecycle", id);
    const char *task = json_get_str(p, "assignment");
    if (!task) task = json_get_str(p, "task");
    if (!task) task = json_get_str(p, "description");
    char *sum = task ? squash(task) : xstrdup("Agent activity");
    arow_push(out, rid, id, last_update, AK_LIFECYCLE, st ? st : "running", sum,
              str_eq(st, "completed") ? AS_SUCCESS : str_eq(st, "failed") ? AS_ERROR : str_eq(st, "aborted") ? AS_ABORTED : AS_PENDING, NULL);
    free(sum);
    free(rid);
    sb_t o = SB_INIT;
    const json_t *x;
    json_arr_foreach(json_get_arr(p, "recentOutput"), k, x) if (json_is_str(x)) sb_appendf(&o, "%s%s", o.len ? " " : "", json_sv(x));
    char *resp = squash(o.s ? o.s : "");
    sb_free(&o);
    if (*resp) {
        rid = xasprintf("live:%s:response", id);
        arow_push(out, rid, id, last_update, AK_RESPONSE, "Response", resp,
                  str_eq(st, "failed") ? AS_ERROR : str_eq(st, "aborted") ? AS_ABORTED : AS_PENDING, NULL);
        free(rid);
    }
    free(resp);
}

static char *first_arg(const json_t *args, const char *const *keys) {
    for (; *keys; keys++) {
        const char *v = json_get_str(args, *keys);
        if (v) {
            char *t = squash(v);
            if (*t) return t;
            free(t);
        }
    }
    return NULL;
}

/* pathSummary: the call's `path` arg, the home directory shown as `~` */
static char *path_summary(const json_t *args) {
    static const char *const PATH[] = {"path", NULL};
    char *p = first_arg(args, PATH);
    if (!p) return NULL;
    char *r = tc_shorten_path(p);
    free(p);
    return r;
}

/* argumentsSummary */
static char *activity_args_summary(const char *tool, const json_t *args) {
    static const char *const INTENT[] = {"intent", NULL}, *const CMD[] = {"command", NULL},
                             *const PAT[] = {"pattern", NULL},
                             *const COMMON[] = {"path", "query", "name", "task", "title", NULL};
    char *v = first_arg(args, INTENT);
    if (v) return v;
    if (str_eq(tool, "read")) return (v = path_summary(args)) ? v : xstrdup("Read resource");
    if (str_eq(tool, "grep")) {
        char *p = first_arg(args, PAT), *q = path_summary(args);
        char *r = p && q ? xasprintf("%s · %s", p, q) : p ? xstrdup(p) : q ? xstrdup(q) : xstrdup("Search text");
        free(p), free(q);
        return r;
    }
    if (str_eq(tool, "glob")) return (v = path_summary(args)) ? v : xstrdup("Map files");
    if (str_eq(tool, "bash") || str_eq(tool, "powershell")) return (v = first_arg(args, CMD)) ? v : xstrdup("Run command");
    if (str_eq(tool, "write") || str_eq(tool, "edit"))
        return (v = path_summary(args)) ? v : xstrdup(str_eq(tool, "write") ? "Write files" : "Edit files");
    if (str_eq(tool, "wait")) return xstrdup("Waiting for background work or a peer");
    if ((v = path_summary(args)) || (v = first_arg(args, COMMON))) return v;
    char *j = args ? json_dump(args, 0) : xstrdup("{}");
    char *s = squash(j);
    free(j);
    if (str_eq(s, "{}")) {
        free(s);
        return xstrdup(tool);
    }
    return s;
}

/* transcript rows: assistant responses and tool calls (status from their results), newest 256 */
static void transcript_rows(const char *agent, const json_t *msgs, aghub_acts_t *out) {
    size_t start = out->n;
    const json_t *m;
    json_arr_foreach(msgs, i, m) {
        const char *role = json_get_str(m, "role");
        int64_t ts = json_get_int(m, "timestamp", 0);
        if (str_eq(role, "assistant")) {
            char *text = ai_message_text(m), *resp = squash(text);
            free(text);
            if (*resp) {
                char *rid = xasprintf("%s:response:%zu", agent, i);
                arow_push(out, rid, agent, ts, AK_RESPONSE, "Response", resp,
                          json_get_bool(m, "isError", false) ? AS_ERROR : AS_SUCCESS, NULL);
                free(rid);
            }
            free(resp);
            const json_t *b;
            json_arr_foreach(json_get_arr(m, "content"), k, b) {
                if (!str_eq(json_get_str(b, "type"), "toolCall") || !json_get_str(b, "id") || !json_get_str(b, "name")) continue;
                char *rid = xasprintf("%s:tool:%s", agent, json_get_str(b, "id"));
                static const char *const I[] = {"i", NULL};
                char *intent = first_arg(json_get(b, "arguments"), I);
                char *sum = intent ? intent : activity_args_summary(json_get_str(b, "name"), json_get(b, "arguments"));
                for (size_t o = start; o < out->n; o++) { /* a provider may use an id again: the row is the latest call's */
                    if (!str_eq(out->v[o].id, rid)) continue;
                    arow_free(&out->v[o]);
                    memmove(&out->v[o], &out->v[o + 1], (out->n - o - 1) * sizeof(aghub_act_t));
                    out->n--;
                    break;
                }
                arow_push(out, rid, agent, ts, AK_TOOL, json_get_str(b, "name"), sum, AS_PENDING, json_get_str(b, "name"));
                out->v[out->n - 1].intent = intent != NULL;
                free(sum);
                free(rid);
            }
        } else if (str_eq(role, "toolResult") && json_get_str(m, "toolCallId")) {
            char *rid = xasprintf("%s:tool:%s", agent, json_get_str(m, "toolCallId"));
            for (size_t k = start; k < out->n; k++)
                if (str_eq(out->v[k].id, rid)) {
                    out->v[k].status = json_get_bool(m, "isError", false) ? AS_ERROR : AS_SUCCESS;
                    if (ts > out->v[k].ts) out->v[k].ts = ts;
                }
            free(rid);
        }
    }
    size_t n = out->n - start;
    if (n > 256) {
        for (size_t k = start; k < start + n - 256; k++) arow_free(&out->v[k]);
        memmove(&out->v[start], &out->v[start + n - 256], 256 * sizeof(aghub_act_t));
        out->n = start + 256;
    }
}

/* one agent's merged rows: transcript rows not echoed by a live row, then the live rows; sorted */
static void agent_rows(const json_t *ref, aghub_acts_t *out) {
    const char *id = json_get_str(ref, "id");
    aghub_acts_t live = {0}, tr = {0};
    live_rows(ref, json_get_int(ref, "lastActivity", now_ms()), &live);
    json_t *msgs = agents_messages(id);
    transcript_rows(id, msgs, &tr);
    json_free(msgs);
    size_t start = out->n;
    for (size_t i = 0; i < tr.n; i++) {
        bool echoed = false;
        for (size_t k = 0; k < live.n && !echoed; k++) {
            const char *lt = live.v[k].tool ? live.v[k].tool : live.v[k].title, *tt = tr.v[i].tool ? tr.v[i].tool : tr.v[i].title;
            echoed = live.v[k].kind == tr.v[i].kind && str_eq(lt, tt) && str_eq(live.v[k].summary, tr.v[i].summary) &&
                     live.v[k].intent == tr.v[i].intent;
        }
        if (echoed) arow_free(&tr.v[i]);
        else vec_push(out, tr.v[i]);
    }
    for (size_t i = 0; i < live.n; i++) vec_push(out, live.v[i]);
    vec_free(&tr);
    vec_free(&live);
    xqsort(&out->v[start], out->n - start, sizeof(aghub_act_t), arow_cmp);
}

const char *aghub_act_glyph(const aghub_act_t *r, tui_tc_t *color) {
    if (r->status == AS_ERROR) return *color = TUI_TC_ERROR, sym("status.error");
    if (r->status == AS_ABORTED) return *color = TUI_TC_WARNING, sym("status.aborted");
    if (r->status == AS_PENDING) return *color = TUI_TC_ACCENT, sym("status.running");
    switch (r->kind) {
    case AK_RESPONSE: return *color = TUI_TC_SUCCESS, "◆";
    case AK_TOOL: return *color = TUI_TC_SUCCESS, sym("status.success");
    case AK_IRC: return *color = TUI_TC_ACCENT, "→";
    default: return *color = TUI_TC_MUTED, "○";
    }
}

static char *activity_glyph(const aghub_act_t *r) {
    tui_tc_t color;
    const char *glyph = aghub_act_glyph(r, &color);
    return S(color, glyph);
}

const char *aghub_act_title(const aghub_act_t *r) { return r->kind == AK_TOOL && r->tool ? r->tool : r->title; }

/* conciseActivityLine (tool-block.tsx): the call's intent label, else a short summary of its args. A failure appends the last
 * line of what it reported after the summary's first 48 cells, so the error stays readable without opening the card. */
char *ui_concise_activity_summary(const char *tool, const json_t *args, const char *error) {
    static const char *const I[] = {"i", NULL};
    char *intent = first_arg(args, I);
    char *summary;
    if (intent) {
        summary = tool_intent_label(intent);
        free(intent);
    } else summary = activity_args_summary(tool ? tool : "", args);
    if (error) {
        char *t = tc_trim_end(error);
        const char *nl = strrchr(t, '\n');
        char *gist = str_trim(nl ? nl + 1 : t);
        if (*gist) {
            char *cut = tui_truncate_to_width(summary, 48, NULL);
            free(summary);
            summary = xasprintf("%s \xe2\x80\x94 %s", cut, gist);
            free(cut);
        }
        free(gist);
        free(t);
    }
    char *line = aghub_line(summary);
    free(summary);
    return line;
}

/* ======================================================================================================== */
/* ---------- subagent HUD ---------- */

typedef struct {
    tui_component_t base;
    ui_t *u;
} hud_t;

/* the pinned list: subagents with an executor run in progress (observer status "active"), registration order */
static bool hud_member(const json_t *ref) {
    const char *ps = json_get_str(json_get_obj(ref, "progress"), "status");
    return str_eq(json_get_str(ref, "status"), "running") && (str_eq(ps, "running") || str_eq(ps, "pending"));
}

static char *hud_preview(const json_t *p, int width) {
    if (!str_eq(json_get_str(p, "status"), "running")) return NULL;
    const char *cur = json_get_str(p, "currentTool");
    const json_t *recent = json_at(json_get_arr(p, "recentTools"), 0);
    const char *tool = cur ? cur : json_get_str(recent, "tool");
    if (!tool) return NULL;
    const char *intent = cur ? json_get_str(p, "currentToolIntent") : json_get_str(recent, "intent");
    const char *args = cur ? json_get_str(p, "currentToolArgs") : json_get_str(recent, "args");
    char *ilabel = intent ? tool_intent_label(intent) : NULL;
    const char *detail = ilabel ? ilabel : args;
    int64_t elapsed = cur && json_get_int(p, "currentToolStartMs", 0) ? now_ms() - json_get_int(p, "currentToolStartMs", 0) : 0;
    char *el = NULL;
    if (elapsed > 5000) {
        char *d = fmt_duration(elapsed), *w = S(TUI_TC_WARNING, d);
        el = xasprintf("%s%s", sym("sep.dot"), w);
        free(d), free(w);
    }
    int elw = el ? tui_visible_width(el) : 0;
    sb_t b = SB_INIT;
    put(&b, S(TUI_TC_DIM, sym("tree.hook")));
    sb_putc(&b, ' ');
    if (!cur && recent) {
        bool err = json_get_bool(recent, "isError", false);
        put(&b, S(err ? TUI_TC_ERROR : TUI_TC_SUCCESS, sym(err ? "status.error" : "status.success")));
        sb_putc(&b, ' ');
    }
    int prefix_w = tui_visible_width(b.s);
    char *rt = tui_replace_tabs(tool);
    char *st = tui_truncate_to_width(rt, MAX(0, width - prefix_w - elw), "");
    free(rt);
    put(&b, S(cur ? TUI_TC_MUTED : TUI_TC_DIM, st));
    int budget = width - prefix_w - tui_visible_width(st) - elw - 2;
    free(st);
    if (detail && budget >= 8) {
        char *one = aghub_line(detail), *tr = trunc_w(one, MIN(40, budget));
        sb_append(&b, ": ");
        put(&b, S(TUI_TC_DIM, tr));
        free(one), free(tr);
    }
    if (el) sb_append(&b, el);
    free(el);
    free(ilabel);
    char *r = tui_truncate_to_width(b.s, width, "");
    sb_free(&b);
    return r;
}

/* headLine: `⟳ Id ⟦type⟧: description` (or the id and a muted assignment preview); `label` is the agent's own id
 * segment, nesting is drawn by the tree */
static char *hud_head(const json_t *ref, int row_w, const char *label) {
    const json_t *p = json_get_obj(ref, "progress");
    char *dot = S(TUI_TC_ACCENT, sym("status.running"));
    char *did = tui_truncate_to_width(label, MAX(0, row_w - tui_visible_width(dot) - 1), NULL);
    sb_t line = SB_INIT;
    sb_appendf(&line, "%s ", dot);
    free(dot);
    put(&line, bold_fg(TUI_TC_ACCENT, did));
    const char *agent = json_get_str(ref, "agent");
    if (agent && !str_eq(agent, "task")) {
        char *br = xasprintf("%s%s%s", sym("format.bracketLeft"), agent, sym("format.bracketRight"));
        char *bd = S(TUI_TC_DIM, br), *bt = xasprintf(" %s", bd);
        char *fit = tui_truncate_to_width(bt, MAX(0, row_w - tui_visible_width(line.s)), NULL);
        sb_append(&line, fit);
        free(br), free(bd), free(bt), free(fit);
    }
    free(did);
    const char *desc = json_get_str(p, "description");
    if (desc && *desc) {
        int budget = MAX(0, row_w - tui_visible_width(line.s) - 2);
        if (budget > 0) {
            char *f = aghub_line(desc), *t = trunc_w(f, budget);
            put(&line, S(TUI_TC_ACCENT, ":"));
            sb_putc(&line, ' ');
            put(&line, S(TUI_TC_ACCENT, t));
            free(f), free(t);
        }
    } else {
        const char *pv = json_get_str(p, "assignment");
        if (!pv) pv = json_get_str(p, "task");
        char *trim = pv ? str_trim(pv) : NULL;
        if (trim && *trim && !str_eq(trim, json_get_str(ref, "id"))) {
            /* line breaks shown as ↵ */
            sb_t f = SB_INIT;
            for (const char *c = trim; *c; c++) {
                if (*c == '\r' || *c == '\n') {
                    while (f.len && f.s[f.len - 1] == ' ') f.s[--f.len] = 0;
                    while (c[1] == '\r' || c[1] == '\n' || c[1] == ' ' || c[1] == '\t') c++;
                    sb_append(&f, " ↵ ");
                } else sb_putc(&f, *c == '\t' ? ' ' : *c);
            }
            int budget = MAX(0, row_w - tui_visible_width(line.s) - 1);
            if (budget > 0) {
                char *t = trunc_w(f.s ? f.s : "", budget);
                sb_putc(&line, ' ');
                put(&line, S(TUI_TC_MUTED, t));
                free(t);
            }
            sb_free(&f);
        }
        free(trim);
    }
    char *head = tui_truncate_to_width(line.s, row_w, "");
    sb_free(&line);
    return head;
}

/* buildSubagentForest: a first-seen ordered forest of the listed agents by their dotted ids; a missing parent (one that
 * already finished) stays an inert placeholder */
typedef VEC(int) hud_ints_t;
typedef struct {
    char *label;
    int entry; /* index into the listed agents, -1 for a placeholder */
    hud_ints_t children;
} hud_node_t;
typedef VEC(hud_node_t) hud_forest_t;

static void hud_forest_build(const json_t *running, hud_forest_t *f, hud_ints_t *roots) {
    hmap_t by_id;
    hmap_init(&by_id);
    for (size_t e = 0; e < json_len(running); e++) {
        const char *id = json_get_str(json_at(running, e), "id");
        if (!id) continue;
        int parent = -1;
        size_t seg = 0;
        for (;;) {
            const char *sep = strchr(id + seg, '.');
            size_t end = sep ? (size_t)(sep - id) : strlen(id);
            char *prefix = xstrndup(id, end);
            intptr_t got = (intptr_t)hmap_get(&by_id, prefix);
            int node;
            if (got) {
                node = (int)got - 1;
                free(prefix);
            } else {
                char *raw = xstrndup(id + seg, end - seg);
                hud_node_t n = {.label = aghub_line(raw), .entry = -1};
                free(raw);
                vec_push(f, n);
                node = (int)f->n - 1;
                hmap_put(&by_id, prefix, (void *)(intptr_t)(node + 1));
                free(prefix);
                if (parent >= 0) vec_push(&f->v[parent].children, node);
                else vec_push(roots, node);
            }
            parent = node;
            if (!sep) break;
            seg = end + 1;
        }
        if (parent >= 0) f->v[parent].entry = (int)e;
    }
    hmap_free(&by_id, NULL);
}

/* limitSubagentForest: keep a preorder prefix counting only listed agents, not their missing ancestors */
static void hud_forest_limit(hud_forest_t *f, int *nodes, size_t *n, size_t limit, size_t *items) {
    size_t visible = 0;
    for (size_t i = 0; i < *n; i++) {
        if (*items >= limit) break;
        hud_node_t *b = &f->v[nodes[i]];
        if (b->entry >= 0) (*items)++;
        hud_forest_limit(f, b->children.v, &b->children.n, limit, items);
        if (b->entry >= 0 || b->children.n) nodes[visible++] = nodes[i];
    }
    *n = visible;
}

typedef struct {
    const json_t *running;
    hud_forest_t *f;
    int content;
    bool preview;
    strvec_t *out, *ids;
} hud_walk_t;

static void hud_push(hud_walk_t *w, char *row, const char *id) {
    strvec_push_own(w->out, xasprintf(" %s", row)); /* terminalPaddingX */
    free(row);
    if (w->ids) strvec_push(w->ids, id ? id : "");
}

static void hud_walk(hud_walk_t *w, const int *nodes, size_t n, const char *guides) {
    char *vertical = S(TUI_TC_DIM, sym("tree.vertical"));
    for (size_t i = 0; i < n; i++) {
        hud_node_t *b = &w->f->v[nodes[i]];
        bool last = i + 1 == n;
        char *br = S(TUI_TC_DIM, sym(last ? "tree.last" : "tree.branch"));
        char *lead = xasprintf(" %s%s ", guides, br);
        free(br);
        char *next = last ? xasprintf("%s%*s", guides, tui_visible_width(vertical) + 2, "") : xasprintf("%s%s  ", guides, vertical);
        int lead_w = tui_visible_width(lead);
        if (b->entry >= 0) {
            const json_t *ref = json_at(w->running, (size_t)b->entry);
            const char *id = json_get_str(ref, "id");
            char *head = hud_head(ref, MAX(0, w->content - lead_w), b->label);
            char *row = xasprintf("%s%s", lead, head);
            hud_push(w, tui_truncate_to_width(row, w->content, ""), id);
            free(row), free(head);
            if (w->preview) {
                char *call_lead = xasprintf(" %s%s%s", next, b->children.n ? vertical : "", b->children.n ? " " : "");
                char *pv = hud_preview(json_get_obj(ref, "progress"), MAX(0, w->content - tui_visible_width(call_lead)));
                if (pv) {
                    char *r2 = xasprintf("%s%s", call_lead, pv);
                    hud_push(w, tui_truncate_to_width(r2, w->content, ""), id);
                    free(r2), free(pv);
                }
                free(call_lead);
            }
        } else {
            char *mark = S(TUI_TC_DIM, sym("status.pending"));
            char *label = tui_truncate_to_width(b->label, MAX(0, w->content - lead_w - tui_visible_width(mark) - 1), "");
            char *dl = S(TUI_TC_DIM, label);
            char *row = xasprintf("%s%s %s", lead, mark, dl);
            hud_push(w, tui_truncate_to_width(row, w->content, ""), NULL);
            free(mark), free(label), free(dl), free(row);
        }
        if (b->children.n) hud_walk(w, b->children.v, b->children.n, next);
        free(lead), free(next);
    }
    free(vertical);
}

/* renderSubagentHudLines (the dock as a tree, omp ce7b67f1b4 / 504a9ebd33); `ids` (may be NULL) gets each row's agent */
static void hud_lines(ui_t *u, int columns, strvec_t *out, strvec_t *ids) {
    const char *mode = settings_str("display.pinnedAgents", "collapsed");
    if (str_eq(mode, "off")) return;
    json_t *all = agents_list(), *running = json_arr(), *r;
    json_arr_foreach(all, i, r) if (hud_member(r)) json_push(running, json_clone(r));
    json_free(all);
    size_t n = json_len(running);
    if (!n) {
        json_free(running);
        return;
    }
    bool expanded = str_eq(mode, "full");
    bool live_preview = settings_bool("display.subagentLivePreview", false);
    int content = MAX(0, columns - 2);
    size_t items = expanded || n <= 3 ? n : 3;
    strvec_push(out, "");
    if (ids) strvec_push(ids, "");
    char *title = bold_fg(TUI_TC_ACCENT, "Subagents");
    char *cnt = xasprintf("%s%zu running", sym("sep.dot"), n), *dc = S(TUI_TC_DIM, cnt);
    char *tt = xasprintf("%s%s", title, dc), *tt2 = trunc_w(tt, content);
    free(title), free(cnt), free(dc), free(tt);
    const strvec_t *hk = tui_keybindings_get(tui_keybindings_global(), "app.agents.hub");
    char *key = hk && hk->n ? tui_key_hint(hk->v[0]) : NULL;
    char *hint = key && *key ? S(TUI_TC_DIM, key) : xstrdup("");
    int gap = content - tui_visible_width(tt2) - tui_visible_width(hint);
    if (*hint && gap >= 2) {
        sb_t h = SB_INIT;
        sb_append(&h, tt2);
        tui_sb_spaces(&h, gap);
        sb_append(&h, hint);
        strvec_push_own(out, xasprintf(" %s", h.s));
        sb_free(&h);
    } else {
        strvec_push_own(out, xasprintf(" %s", tt2));
    }
    if (ids) strvec_push(ids, "");
    free(tt2), free(hint), free(key);
    hud_forest_t f = {0};
    hud_ints_t roots = {0};
    hud_forest_build(running, &f, &roots);
    size_t counted = 0;
    hud_forest_limit(&f, roots.v, &roots.n, items, &counted);
    hud_walk_t w = {.running = running, .f = &f, .content = content, .preview = live_preview, .out = out, .ids = ids};
    hud_walk(&w, roots.v, roots.n, "");
    for (size_t i = 0; i < f.n; i++) {
        free(f.v[i].label);
        vec_free(&f.v[i].children);
    }
    vec_free(&f);
    vec_free(&roots);
    if (!expanded && n > 3) {
        char *t = xasprintf("… %zu more — expand", n - items), *d = S(TUI_TC_DIM, t);
        char *row = xasprintf(" %s", d), *fr = tui_truncate_to_width(row, content, "");
        strvec_push_own(out, xasprintf(" %s", fr));
        if (ids) strvec_push(ids, "");
        free(t), free(d), free(row), free(fr);
    }
    json_free(running);
    UNUSED(u);
}

/* click targets of the last HUD render (composer #lastClickSpans): frame row -> agent id */
static size_t g_hud_base;
static strvec_t g_hud_ids;

static void hud_render(tui_component_t *c, int width, strvec_t *out) {
    hud_t *h = (hud_t *)c;
    size_t base = out->n;
    g_hud_base = tui_frame_base(c->tui) + base;
    strvec_free(&g_hud_ids);
    hud_lines(h->u, width, out, &g_hud_ids);
    const char *hover = h->u->hover_id;
    if (!hover) return;
    for (size_t i = base; i < out->n; i++) { /* #paintHoverBand: selectedBg over the hovered agent's rows */
        if (!str_eq(g_hud_ids.v[i - base], hover)) continue;
        sb_t s = SB_INIT;
        const char *bg = tui_bg_seq(TH(), TUI_TC_SELECTED_BG);
        sb_append(&s, bg);
        for (const char *p = out->v[i]; *p;) {
            size_t l = 0;
            if (p[0] == '\x1b' && p[1] == '[') { /* drop nested background opens; re-arm after resets */
                const char *e = p + 2;
                while (*e && !(*e >= 0x40 && *e <= 0x7e)) e++;
                if (*e == 'm') {
                    l = (size_t)(e - p) + 1;
                    bool bgopen = (p[2] == '4' && p[3] >= '0' && p[3] <= '8' && p[4] != '9') || (p[2] == '1' && p[3] == '0');
                    if (!strncmp(p, "\x1b[49m", 5) || !strncmp(p, "\x1b[0m", 4)) {
                        sb_appendn(&s, p, l);
                        sb_append(&s, bg);
                    } else if (!bgopen) {
                        sb_appendn(&s, p, l);
                    }
                    p += l;
                    continue;
                }
            }
            sb_putc(&s, *p++);
        }
        sb_append(&s, "\x1b[49m");
        free(out->v[i]);
        out->v[i] = sb_detach(&s);
    }
}

const char *ui_hud_agent_at(int frame_row) {
    if (frame_row < (int)g_hud_base || frame_row >= (int)(g_hud_base + g_hud_ids.n)) return NULL;
    const char *id = g_hud_ids.v[frame_row - (int)g_hud_base];
    return *id ? id : NULL;
}

static const tui_component_vt HUD_VT = {"subagent-hud", hud_render, NULL, NULL, NULL};

tui_component_t *ui_subagent_hud_new(ui_t *u) {
    hud_t *h = xcalloc(1, sizeof *h);
    tui_component_init(&h->base, &HUD_VT);
    h->u = u;
    u->subagent_hud = &h->base;
    return &h->base;
}

/* ======================================================================================================== */
/* ---------- transcript viewer (agent-transcript-viewer.ts) ---------- */

static void viewer_reload(atv_t *v) {
    if (tui_native_rendering()) {
        atv_poll(v);
        return;
    }
    json_t *msgs = agents_messages(v->id);
    size_t n = json_len(msgs);
    char *sig = n ? json_dump(json_at(msgs, n - 1), 0) : xstrdup("");
    if (n == v->msg_count && str_eq(sig, v->last_sig ? v->last_sig : "")) {
        free(sig);
        json_free(msgs);
        return;
    }
    free(v->last_sig);
    v->last_sig = sig;
    v->msg_count = n;
    json_t *entries = json_arr(), *m;
    free(v->model);
    v->model = NULL;
    json_arr_foreach(msgs, i, m) {
        json_t *e = json_obj();
        json_set_str(e, "type", "message");
        char *eid = xasprintf("m%zu", i);
        json_set_str(e, "id", eid);
        free(eid);
        json_set(e, "message", json_clone(m));
        json_push(entries, e);
        if (!v->model && str_eq(json_get_str(m, "role"), "assistant") && json_get_str(m, "model")) {
            const char *prov = json_get_str(m, "provider");
            v->model = prov ? xasprintf("%s/%s", prov, json_get_str(m, "model")) : xstrdup(json_get_str(m, "model"));
        }
    }
    tui_container_clear(v->body);
    size_t *ends = xcalloc(json_len(entries) + 1, sizeof *ends);
    ui_chat_replay_into(v->u, v->body, entries, ends);
    free(ends);
    json_free(entries);
    json_free(msgs);
    tui_request_render(v->u->tui);
}

static void viewer_tick(void *ud) { viewer_reload(ud); }

char *atv_context_text(const json_t *p) {
    int64_t used = json_get_int(p, "contextTokens", 0), window = json_get_int(p, "contextWindow", 0);
    if (used <= 0) return NULL;
    if (window <= 0) return fmt_number((double)used, -1);
    char *w = fmt_number((double)window, -1), *t = xasprintf("%.1f%%/%s", (double)used / (double)window * 100.0, w);
    free(w);
    return t;
}

static char *viewer_status_badge(const char *st) {
    tui_tc_t c = str_eq(st, "running") ? TUI_TC_SUCCESS : str_eq(st, "idle") ? TUI_TC_ACCENT : str_eq(st, "parked") ? TUI_TC_MUTED : TUI_TC_ERROR;
    return S(c, st);
}

static void viewer_render(tui_component_t *c, int width, strvec_t *out) {
    atv_t *v = (atv_t *)c;
    int frame_w = MAX(0, width);
    int content_w = MAX(1, frame_w - 1), chrome_w = MAX(1, frame_w - 2);
    json_t *ref = agents_get(v->id);
    const char *dot = sym("sep.dot");
    strvec_t header = {0}, footer = {0};
    char *h1 = xasprintf("Agent Hub %s %s", dot, v->id);
    strvec_push_own(&header, S(TUI_TC_ACCENT, h1));
    free(h1);
    if (ref) {
        const char *parent = json_get_str(ref, "parentId");
        sb_t b = SB_INIT;
        put(&b, tui_bold(v->id));
        sb_putc(&b, ' ');
        put(&b, viewer_status_badge(json_get_str(ref, "status")));
        char *kt = parent ? xasprintf(" sub %s of %s", dot, parent) : xstrdup(" sub");
        put(&b, S(TUI_TC_DIM, kt));
        free(kt);
        if (v->model) {
            char *ml = xasprintf("%s%s", dot, v->model);
            put(&b, S(TUI_TC_MUTED, ml));
            free(ml);
        }
        strvec_push_own(&header, sb_detach(&b));
    }
    if (v->notice) {
        char *one = aghub_line(v->notice), *t = trunc_w(one, chrome_w);
        strvec_push_own(&footer, S(TUI_TC_ERROR, t));
        free(one), free(t);
    }
    if (v->ed) tui_component_render(&v->ed->base, chrome_w, &footer);
    /* stats line */
    const json_t *p = json_get_obj(ref, "progress");
    if (p) {
        strvec_t st = {0};
        char *context = atv_context_text(p);
        if (context) strvec_push_own(&st, context);
        int64_t dur = json_get_int(p, "durationMs", 0);
        if (dur > 0) strvec_push_own(&st, fmt_duration(dur));
        int64_t tools = json_get_int(p, "toolCount", 0);
        sb_t line = SB_INIT;
        if (st.n || tools > 0) {
            sb_t s = SB_INIT;
            if (tools > 0) {
                char *tn = fmt_number((double)tools, -1);
                sb_appendf(&s, "%s %s", tn, sym("icon.extensionTool"));
                free(tn);
            }
            for (size_t i = 0; i < st.n; i++) sb_appendf(&s, "%s%s", s.len ? dot : "", st.v[i]);
            put(&line, S(TUI_TC_DIM, s.s ? s.s : ""));
            sb_free(&s);
        }
        double cost = json_get_num(p, "cost", 0);
        if (cost > 0) {
            char *cs = xasprintf("$%.2f", cost);
            if (line.len) sb_append(&line, dot);
            put(&line, S(TUI_TC_STATUS_LINE_COST, cs));
            free(cs);
        }
        if (line.len) strvec_push_own(&footer, sb_detach(&line));
        else sb_free(&line);
        strvec_free(&st);
    }
    {
        char *esc = tui_key_hint("escape"), *ex = tui_key_hint("ctrl+o"), *jk = key_hints2("j", "k"), *gg = key_hints2("g", "shift+g");
        char *keys = xasprintf("%s:close  %s:expand  %s%s:scroll  %s:top/bottom", esc, ex, v->ed ? "empty input → " : "", jk, gg);
        char *hint;
        if (v->ed) {
            char *sub = ui_editor_key("tui.input.submit");
            hint = xasprintf("%s:send  %s", sub, keys);
            free(sub);
        } else hint = xstrdup(keys);
        strvec_push_own(&footer, S(TUI_TC_DIM, hint));
        free(esc), free(ex), free(jk), free(gg), free(keys), free(hint);
    }
    /* body */
    strvec_t body = {0};
    if (!tui_container_count(v->body)) {
        char *ph = S(TUI_TC_DIM, "No messages yet.");
        strvec_push_own(&body, xasprintf(" %s", ph));
        free(ph);
    } else {
        bool main_expand = v->u->expand_tools; /* the viewer's own Ctrl+O state drives its cards */
        v->u->expand_tools = v->expanded;
        tui_component_render(&v->body->base, content_w, &body);
        v->u->expand_tools = main_expand;
    }
    int height = tui_term(v->u->tui)->rows > 0 ? tui_term(v->u->tui)->rows : 40;
    int chrome = (int)header.n + (int)footer.n + (frame_w > 0 ? 3 : 0);
    int body_h = MAX(3, height - chrome);
    int max_off = MAX(0, (int)body.n - body_h);
    if (v->follow) v->offset = max_off;
    if (v->offset > max_off) v->offset = max_off;
    if (v->offset < 0) v->offset = 0;
    sb_t rule = SB_INIT;
    for (int i = 0; i < frame_w; i++) sb_append(&rule, sym("boxSharp.horizontal"));
    char *border = S(TUI_TC_BORDER, rule.s ? rule.s : "");
    sb_free(&rule);
    if (frame_w > 0) strvec_push(out, border);
    for (size_t i = 0; i < header.n; i++) {
        char *t = trunc_w(header.v[i], MAX(0, frame_w - 1));
        strvec_push_own(out, xasprintf(" %s", t));
        free(t);
    }
    if (frame_w > 0) strvec_push(out, border);
    strvec_t vis = {0};
    int off = v->offset;
    ui_scroll_view(&body, body_h, &off, frame_w, &vis);
    for (size_t i = 0; i < vis.n; i++) strvec_push(out, vis.v[i]);
    strvec_free(&vis);
    for (size_t i = 0; i < footer.n; i++) {
        char *t = trunc_w(footer.v[i], MAX(0, frame_w - 1));
        strvec_push_own(out, xasprintf(" %s", t));
        free(t);
    }
    if (frame_w > 0) strvec_push(out, border);
    free(border);
    strvec_free(&body);
    strvec_free(&header);
    strvec_free(&footer);
    json_free(ref);
}

static void viewer_submit(tui_editor_t *ed, const char *text, void *ud) {
    atv_t *v = ud;
    char *t = str_trim(text ? text : "");
    tui_editor_clear(ed);
    v->rev++;
    if (*t) {
        free(v->notice);
        v->notice = NULL;
        char *err = NULL;
        if (!agents_prompt(v->id, t, &err)) v->notice = err;
        v->follow = true;
    }
    free(t);
    tui_request_render(v->u->tui);
}

void atv_escape(atv_t *v) {
    if (v->ed && !tui_editor_is_empty(v->ed)) {
        tui_editor_clear(v->ed);
        v->rev++;
        tui_request_render(v->u->tui);
    } else atv_close(v, false);
}

static bool viewer_key(tui_component_t *c, const tui_key_t *k) {
    atv_t *v = (atv_t *)c;
    v->rev++;
    if (tui_kb(k, "app.agents.hub") || tui_kb(k, "app.session.observe")) {
        atv_close(v, true);
        return true;
    }
    if (tui_key_matches(k, "escape")) {
        atv_escape(v);
        return true;
    }
    if (tui_kb(k, "app.tools.expand")) {
        v->expanded = !v->expanded;
        for (size_t i = 0; i < tui_container_count(v->body); i++) {
            tui_component_t *b = v->body->children.v[i];
            if (!strcmp(b->vt->name, "message")) mv_drop_folds((msgview_t *)b);
            tui_component_invalidate(b);
        }
        tui_request_render(v->u->tui);
        return true;
    }
    bool empty = !v->ed || tui_editor_is_empty(v->ed);
    if (empty && tui_native_rendering()) { /* the page scrolls by itself, and where it is asked to */
        const char *text = tui_key_text(k);
        const char *by = str_eq(text, "j") ? "line-down" : str_eq(text, "k") ? "line-up" : str_eq(text, "g") ? "start" : str_eq(text, "G") ? "end" : NULL;
        if (by) v->scrolled = (tui_scroll_req_t){by, v->scrolled.n + 1};
        if (by || ov_scroll_key(&v->scrolled, k)) {
            tui_request_render(v->u->tui);
            return true;
        }
    } else if (empty) {
        int page = MAX(1, (tui_term(v->u->tui)->rows > 0 ? tui_term(v->u->tui)->rows : 40) - 10);
        int d = 0;
        bool top = false, bottom = false;
        if (tui_key_matches(k, "j") || tui_kb(k, "tui.select.down")) d = 1;
        else if (tui_key_matches(k, "k") || tui_kb(k, "tui.select.up")) d = -1;
        else if (k->kind == TUI_KEY_PAGEDOWN) d = page;
        else if (k->kind == TUI_KEY_PAGEUP) d = -page;
        else if (tui_key_matches(k, "g")) top = true;
        else if (tui_key_matches(k, "shift+g") || (k->kind == TUI_KEY_CHAR && k->codepoint == 'G')) bottom = true;
        if (d || top || bottom) {
            if (top) v->offset = 0, v->follow = false;
            else if (bottom) v->follow = true;
            else {
                v->offset += d;
                v->follow = false;
                if (d > 0) {
                    /* reaching the end resumes following */
                    strvec_t body = {0};
                    tui_component_render(&v->body->base, MAX(1, tui_term(v->u->tui)->cols - 1), &body);
                    int rows = tui_term(v->u->tui)->rows > 0 ? tui_term(v->u->tui)->rows : 40;
                    if (v->offset >= (int)body.n - MAX(3, rows - 9)) v->follow = true;
                    strvec_free(&body);
                }
            }
            tui_request_render(v->u->tui);
            return true;
        }
    }
    if (v->ed) {
        tui_editor_handle_key(v->ed, k);
        tui_request_render(v->u->tui);
    }
    return true;
}

static void viewer_destroy(tui_component_t *c) {
    atv_t *v = (atv_t *)c;
    if (v->timer) tui_remove_timer(v->u->tui, v->timer);
    if (v->ed) tui_component_destroy(&v->ed->base);
    tui_component_destroy(&v->body->base);
    free(v->id), free(v->notice), free(v->model), free(v->last_sig), free(v->meta), free(v->file.path);
    json_free(v->entries);
    free(v);
}

static const tui_component_vt VIEWER_VT = {"agent-transcript-viewer", viewer_render, viewer_key, NULL, viewer_destroy};

/* ======================================================================================================== */
/* ---------- Agent Hub (agent-hub.ts) ---------- */

static const char *const FILTERS[] = {"all", "errors", "responses", "tools"};

static aghub_t *g_sort_hub;
static int rank_cmp(const void *x, const void *y) {
    const json_t *a = *(const json_t *const *)x, *b = *(const json_t *const *)y;
    const json_t *ra = json_get(g_sort_hub->ranks, json_get_str(a, "id")), *rb = json_get(g_sort_hub->ranks, json_get_str(b, "id"));
    int64_t d;
    if ((d = json_get_int(ra, "b", 0) - json_get_int(rb, "b", 0))) return d < 0 ? -1 : 1;
    if ((d = json_get_int(ra, "s", 0) - json_get_int(rb, "s", 0))) return d < 0 ? -1 : 1;
    if ((d = json_get_int(rb, "l", 0) - json_get_int(ra, "l", 0))) return d < 0 ? -1 : 1;
    return strcmp(json_get_str(a, "id"), json_get_str(b, "id"));
}

static bool fuzzy_has(const char *query, const char *text) {
    /* subsequence match, case-insensitive (fuzzyMatch's acceptance) */
    const char *t = text;
    for (const char *q = query; *q; q++) {
        if (*q == ' ') continue;
        char lc = (char)tolower((unsigned char)*q);
        while (*t && tolower((unsigned char)*t) != lc) t++;
        if (!*t) return false;
        t++;
    }
    return true;
}

const json_t *aghub_selected(const aghub_t *h) { return json_at(h->rows, (size_t)h->sel); }

typedef struct {
    json_t *ref;
    int64_t group, order;
} sibling_t;

static int sibling_cmp(const void *x, const void *y) {
    const sibling_t *a = x, *b = y;
    return a->group != b->group ? (a->group < b->group ? -1 : 1) : a->order < b->order ? -1 : a->order > b->order;
}

/* groupOrder: a group sits where its earliest row would, and a child spawned while the hub is open does not lift its parent's */
static void order_groups(const aghub_t *h, const json_t *rows, json_t *children) {
    json_t *order = json_obj(), *group = json_obj(), *sibs;
    const json_t *r;
    const char *k;
    json_arr_foreach(rows, i, r) {
        json_set_int(order, json_get_str(r, "id"), (int64_t)i);
        json_set_int(group, json_get_str(r, "id"), (int64_t)i);
    }
    size_t n = json_len(rows);
    for (size_t i = 0; i < n; i++) {
        const char *at = json_get_str(json_at(rows, i), "id");
        for (size_t depth = 0; depth < n; depth++) { /* no deeper: a cycle */
            const char *up = json_get_str(h->parent, at);
            if (!up || str_eq(up, "Main")) break;
            if (json_get_int(json_get(h->ranks, at), "b", 0) < 0 && json_get_int(order, at, 0) < json_get_int(order, up, 0)) break;
            if ((int64_t)i < json_get_int(group, up, 0)) json_set_int(group, up, (int64_t)i);
            at = up;
        }
    }
    json_obj_foreach(children, oi, k, sibs) {
        UNUSED(k);
        size_t count = json_len(sibs);
        sibling_t *v = xcalloc(count, sizeof *v);
        for (size_t i = 0; i < count; i++) {
            const char *id = json_get_str(json_at(sibs, i), "id");
            v[i] = (sibling_t){json_ref(json_at(sibs, i)), json_get_int(group, id, 0), json_get_int(order, id, 0)};
        }
        xqsort(v, count, sizeof *v, sibling_cmp);
        while (json_len(sibs)) json_free(json_arr_remove(sibs, json_len(sibs) - 1));
        for (size_t i = 0; i < count; i++) json_push(sibs, v[i].ref);
        free(v);
    }
    json_free(order), json_free(group);
}

static void project_tree(aghub_t *h, json_t *rows) {
    /* parent-before-child projection (projectAgentTree; in cells without the order of groups) */
    json_free(h->depth), json_free(h->parent), json_free(h->last_sib);
    h->depth = json_obj(), h->parent = json_obj(), h->last_sib = json_obj();
    h->max_depth = 0;
    json_t *ids = json_obj(), *r;
    json_arr_foreach(rows, i, r) json_set_bool(ids, json_get_str(r, "id"), true);
    json_t *children = json_obj();
    json_arr_foreach(rows, i, r) {
        const char *p = json_get_str(r, "parentId");
        const char *par = p && !str_eq(p, "Main") && json_get(ids, p) ? p : "Main";
        json_set_str(h->parent, json_get_str(r, "id"), par);
        json_t *sib = json_get(children, par);
        if (!sib) {
            json_set(children, par, json_arr());
            sib = json_get(children, par);
        }
        json_push(sib, json_clone(r));
    }
    if (tui_native_rendering()) order_groups(h, rows, children);
    const char *k;
    json_t *sibs;
    json_obj_foreach(children, oi, k, sibs) {
        UNUSED(k);
        size_t n = json_len(sibs);
        for (size_t i = 0; i < n; i++) json_set_bool(h->last_sib, json_get_str(json_at(sibs, i), "id"), i + 1 == n);
    }
    json_t *out = json_arr();
    json_t *visited = json_obj();
    /* iterative DFS from Main's children */
    VEC(const json_t *) stack = {0};
    VEC(int) depths = {0};
    json_t *roots = json_get(children, "Main");
    for (size_t pass = 0; pass < 2; pass++) {
        json_t *src = pass == 0 ? roots : rows;
        for (size_t ri = 0; ri < json_len(src); ri++) {
            vec_push(&stack, json_at(src, ri));
            vec_push(&depths, 0);
            while (stack.n) {
                const json_t *cur = stack.v[--stack.n];
                int d = depths.v[--depths.n];
                const char *id = json_get_str(cur, "id");
                if (json_get(visited, id)) continue;
                json_set_bool(visited, id, true);
                json_set_int(h->depth, id, d);
                if (d > h->max_depth) h->max_depth = d;
                json_push(out, json_clone(cur));
                json_t *desc = json_get(children, id);
                for (size_t c = json_len(desc); c > 0; c--) {
                    vec_push(&stack, json_at(desc, c - 1));
                    vec_push(&depths, d + 1);
                }
            }
        }
    }
    vec_free(&stack);
    vec_free(&depths);
    json_free(visited);
    json_free(children);
    json_free(ids);
    /* swap contents */
    while (json_len(rows)) json_free(json_arr_remove(rows, 0));
    json_arr_foreach(out, i, r) json_push(rows, json_clone(r));
    json_free(out);
}

/* the session header's id of a transcript (owned), NULL when unreadable */
static char *transcript_header_id(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[4096];
    char *id = NULL;
    if (fgets(line, sizeof line, f)) {
        json_t *h = json_parse_str(line);
        const char *v = json_get_str(h, "id");
        if (v) id = xstrdup(v);
        json_free(h);
    }
    fclose(f);
    return id;
}

/* inSession: the registry outlives /new and session switches, so earlier sessions' agents stay registered. A ref belongs when it has
 * no transcript, its transcript is the root's or under its artifacts tree (sessionFileBelongsToRoot), or a fork copied its idle or
 * killed transcript here without detaching the source ref: the copy keeps the source's header id, a separately created same-id agent
 * does not, so only proven copies count. */
static bool ref_in_session(const json_t *ref, const char *root) {
    const char *file = json_get_str(ref, "sessionFile");
    if (!file || !*file) return true;
    if (!strcmp(file, root)) return true;
    size_t al = strlen(root) - strlen(".jsonl");
    if (!strncmp(file, root, al) && file[al] == '/') return true;
    const char *status = json_get_str(ref, "status");
    if (!str_eq(json_get_str(ref, "kind"), "sub") || !(str_eq(status, "idle") || str_eq(status, "aborted"))) return false;
    const char *base = strrchr(file, '/');
    char *copy = xasprintf("%.*s/%s", (int)al, root, base ? base + 1 : file);
    char *a = transcript_header_id(file), *b = transcript_header_id(copy);
    bool same = a && b && !strcmp(a, b);
    free(a), free(b), free(copy);
    return same;
}

static json_t *session_refs(aghub_t *h) {
    json_t *refs = agents_list();
    session_t *s = h->u->app->session;
    const char *root = s ? s->file : NULL;
    size_t rl = root ? strlen(root) : 0;
    if (rl <= 6 || strcmp(root + rl - 6, ".jsonl")) return refs;
    json_t *out = json_arr(), *r;
    json_arr_foreach(refs, i, r) if (ref_in_session(r, root)) json_push(out, json_clone(r));
    json_free(refs);
    return out;
}

void aghub_refresh(aghub_t *h) {
    const json_t *cur = aghub_selected(h);
    char *selected = cur ? xstrdup(json_get_str(cur, "id")) : NULL;
    json_t *refs = session_refs(h), *r;
    int batch = 0;
    bool batch_set = false;
    json_arr_foreach(refs, i, r) {
        const char *id = json_get_str(r, "id");
        if (json_get(h->ranks, id)) continue;
        if (h->opened && !batch_set) batch = --h->spawn_batches, batch_set = true;
        json_t *rk = json_obj();
        json_set_int(rk, "b", h->opened ? batch : 0);
        json_set_int(rk, "s", status_order(json_get_str(r, "status")));
        json_set_int(rk, "l", json_get_int(r, "lastActivity", 0));
        json_set(h->ranks, id, rk);
    }
    h->opened = true;
    size_t n = json_len(refs);
    json_t **arr = xcalloc(n + 1, sizeof *arr);
    for (size_t i = 0; i < n; i++) arr[i] = json_at(refs, i);
    g_sort_hub = h;
    xqsort(arr, n, sizeof *arr, rank_cmp);
    json_t *ordered = json_arr();
    const char *q = ui_input_value(&h->agent_filter);
    char *qt = str_trim(q ? q : "");
    bool native = tui_native_rendering();
    tui_fuzzy_query_t *fq = native && *qt ? tui_fuzzy_query_new(qt) : NULL;
    size_t counts[4] = {0};
    for (size_t i = 0; i < n; i++) { /* id and display name, else the task summary the row shows */
        char *hay = xasprintf("%s %s", json_get_str(arr[i], "id"), json_get_str(arr[i], "displayName") ? json_get_str(arr[i], "displayName") : "");
        bool hit = !*qt || (fq ? tui_fuzzy_query_match(fq, hay, NULL) : fuzzy_has(qt, hay));
        const char *task = hit ? NULL : aghub_task(arr[i]);
        if (task) {
            char *sum = aghub_task_summary(task);
            hit = fq ? tui_fuzzy_query_match(fq, sum, NULL) : fuzzy_has(qt, sum);
            free(sum);
        }
        if (hit) json_push(ordered, json_clone(arr[i]));
        free(hay);
        counts[status_order(json_get_str(arr[i], "status"))]++;
    }
    tui_fuzzy_query_free(fq);
    free(qt);
    h->total = n, h->running = counts[0], h->idle = counts[1], h->parked = counts[2];
    /* activity: every listed agent's rows; natively the filter of the roster is not one of the log */
    arows_clear(&h->acts);
    for (size_t i = 0; native && i < n; i++) agent_rows(arr[i], &h->acts);
    free(arr);
    json_free(refs);
    json_free(h->matched);
    h->matched = json_ref(ordered);
    if (native && h->status) {
        ordered = json_arr();
        json_arr_foreach(h->matched, i, r) if (str_eq(json_get_str(r, "status"), h->status)) json_push(ordered, json_ref(r));
    } else if (h->tree) { /* the projection puts its order in place */
        ordered = json_arr();
        json_arr_foreach(h->matched, i, r) json_push(ordered, json_ref(r));
    }
    if (h->tree) project_tree(h, ordered);
    json_free(h->rows);
    h->rows = ordered;
    int keep = -1;
    json_arr_foreach(h->rows, i, r) if (selected && str_eq(json_get_str(r, "id"), selected)) keep = (int)i;
    int nrows = (int)json_len(h->rows);
    h->sel = keep >= 0 ? keep : MIN(h->sel, MAX(0, nrows - 1));
    free(selected);
    const char *did = aghub_selected(h) ? json_get_str(aghub_selected(h), "id") : NULL;
    if (!str_eq(did, h->detail_id)) {
        free(h->detail_id);
        h->detail_id = did ? xstrdup(did) : NULL;
        h->detail_scroll = 0;
    }
    if (!native) json_arr_foreach(h->rows, i, r) agent_rows(r, &h->acts);
    xqsort(h->acts.v, h->acts.n, sizeof(aghub_act_t), arow_cmp);
    json_free(h->items);
    h->items = NULL;
    if (h->section == AGHUB_ACTIVITY) aghub_refresh_activity(h);
}

int aghub_children(const aghub_t *h, const char *id) {
    int n = 0;
    const json_t *r;
    json_arr_foreach(h->matched, i, r) if (str_eq(json_get_str(r, "parentId") ? json_get_str(r, "parentId") : "Main", id)) n++;
    return n;
}

static bool in_scope(const aghub_t *h, const char *agent) {
    if (h->scope == 0) return true;
    const json_t *s = aghub_selected(h);
    if (!s) return false;
    const char *sid = json_get_str(s, "id");
    if (str_eq(agent, sid)) return true;
    if (h->scope == 1) return false;
    /* subtree: walk the agent's ancestry */
    char *cur = xstrdup(agent);
    for (int guard = 0; guard < 64; guard++) {
        const char *p = NULL;
        const json_t *r;
        json_arr_foreach(h->matched, i, r) if (str_eq(json_get_str(r, "id"), cur)) p = json_get_str(r, "parentId");
        free(cur);
        if (!p) return false;
        if (str_eq(p, sid)) return true;
        cur = xstrdup(p);
    }
    free(cur);
    return false;
}

void aghub_refresh_activity(aghub_t *h) {
    h->act_view.n = 0;
    json_free(h->act_items);
    h->act_items = NULL;
    const char *q = ui_input_value(&h->act_search);
    char *search = q && *q ? str_lower(q) : NULL;
    char *st = search ? str_trim(search) : NULL;
    for (size_t i = 0; i < h->acts.n; i++) {
        const aghub_act_t *r = &h->acts.v[i];
        if (!in_scope(h, r->agent)) continue;
        if (h->filter == 2 && r->kind != AK_RESPONSE) continue;
        if (h->filter == 3 && r->kind != AK_TOOL) continue;
        if (h->filter == 1 && r->status != AS_ERROR) continue;
        if (st && *st) {
            char *hay = xasprintf("%s %s %s", r->agent, r->title, r->summary), *lh = str_lower(hay);
            bool ok = strstr(lh, st) != NULL;
            free(hay), free(lh);
            if (!ok) continue;
        }
        vec_push(&h->act_view, i);
    }
    free(search), free(st);
    if (h->act_view.n > 2000) {
        size_t drop = h->act_view.n - 2000;
        memmove(h->act_view.v, h->act_view.v + drop, 2000 * sizeof(size_t));
        h->act_view.n = 2000;
    }
    if (!h->act_view.n) h->act_sel = 0;
    else if (h->follow) h->act_sel = (int)h->act_view.n - 1;
    else h->act_sel = MIN(h->act_sel, (int)h->act_view.n - 1);
}

/* the box rows */
static char *hub_row(const char *content, int width) { return ui_box_row(content, width); }

static char *top_split(int width, const char *title, int left_w) {
    const char *H = sym("boxRound.horizontal");
    int dcol = left_w + 3, left_len = MAX(0, dcol - 1), right_len = MAX(0, width - 2 - dcol);
    sb_t b = SB_INIT, r = SB_INIT;
    sb_appendf(&r, "%s%s", sym("boxRound.topLeft"), H);
    putc_s(&b, TUI_TC_BORDER, r.s);
    sb_clear(&r);
    char *t = xasprintf(" %s ", title), *shown = tui_truncate_to_width(t, MAX(0, left_len - 1), NULL);
    free(t);
    int fill = MAX(0, left_len - 1 - tui_visible_width(shown));
    put(&b, bold_fg(TUI_TC_ACCENT, shown));
    free(shown);
    for (int i = 0; i < fill; i++) sb_append(&r, H);
    sb_append(&r, sym("boxSharp.teeDown"));
    for (int i = 0; i < right_len; i++) sb_append(&r, H);
    sb_append(&r, sym("boxRound.topRight"));
    putc_s(&b, TUI_TC_BORDER, r.s);
    sb_free(&r);
    return sb_detach(&b);
}

static char *divider_split(int width, int left_w) {
    const char *H = sym("boxRound.horizontal");
    int dcol = left_w + 3, left_len = MAX(0, dcol - 1), right_len = MAX(0, width - 2 - dcol);
    sb_t r = SB_INIT;
    sb_append(&r, sym("boxSharp.teeRight"));
    for (int i = 0; i < left_len; i++) sb_append(&r, H);
    sb_append(&r, sym("boxSharp.teeUp"));
    for (int i = 0; i < right_len; i++) sb_append(&r, H);
    sb_append(&r, sym("boxSharp.teeLeft"));
    char *res = S(TUI_TC_BORDER, r.s);
    sb_free(&r);
    return res;
}

static char *tab_chip(bool active, const char *label) {
    char *t = xasprintf(" %s ", label);
    char *r;
    if (active) {
        char *b = bold_fg(TUI_TC_ACCENT, t);
        r = tui_bgs(NULL, TUI_TC_SELECTED_BG, b);
        free(b);
    } else r = S(TUI_TC_MUTED, t);
    free(t);
    return r;
}

static char *section_tabs(const aghub_t *h) {
    sb_t b = SB_INIT;
    put(&b, tab_chip(h->section == 0, "1 Agents"));
    putc_s(&b, TUI_TC_DIM, sym("sep.dot"));
    put(&b, tab_chip(h->section == 1, "2 Activity"));
    return sb_detach(&b);
}

static char *status_text(const char *st, const char *text) { return S(status_tone(st), text); }

static void summary_lines(aghub_t *h, int width, strvec_t *out) {
    const char *dot = sym("sep.dot");
    sb_t hd = SB_INIT;
    put(&hd, tui_bold("Roster"));
    putc_s(&hd, TUI_TC_DIM, dot);
    put(&hd, tab_chip(!h->tree, "Flat"));
    putc_s(&hd, TUI_TC_DIM, "/");
    put(&hd, tab_chip(h->tree, "By parent"));
    static const char *const ST[] = {"running", "idle", "parked", "aborted"};
    int counts[4] = {0};
    const json_t *r;
    json_arr_foreach(h->rows, i, r) counts[status_order(json_get_str(r, "status"))]++;
    bool first = true;
    for (int s = 0; s < 4; s++) {
        if (!counts[s]) continue;
        if (first) putc_s(&hd, TUI_TC_DIM, dot); /* the counts themselves join with a plain separator */
        else sb_append(&hd, dot);
        first = false;
        put(&hd, status_glyph(ST[s]));
        sb_putc(&hd, ' ');
        char *t = xasprintf("%d %s", counts[s], ST[s]);
        put(&hd, status_text(ST[s], t));
        free(t);
    }
    tui_wrap_text_with_ansi(hd.s, MAX(1, width), out);
    sb_free(&hd);
    /* aggregate */
    aghub_metrics_t tot = {0};
    int reported = 0, timed = 0;
    json_arr_foreach(h->rows, i, r) {
        aghub_metrics_t m;
        if (!aghub_metrics(r, &m)) continue;
        reported++;
        tot.tokens += m.tokens, tot.requests += m.requests, tot.tools += m.tools, tot.cost += m.cost;
        if (m.active) tot.duration += m.duration, timed++;
    }
    size_t nrows = json_len(h->rows);
    if (!reported) {
        char *t = xasprintf("Usage —%s0/%zu measured", dot, nrows), *d = S(TUI_TC_DIM, t);
        tui_wrap_text_with_ansi(d, MAX(1, width), out);
        free(t), free(d);
        return;
    }
    tot.active = true;
    char *dur = aghub_duration(&tot);
    char *c = usage_fmt_cost(tot.cost), *rq = fmt_number((double)tot.requests, -1), *tl = fmt_number((double)tot.tools, -1), *tk = fmt_number((double)tot.tokens, -1);
    sb_t u = SB_INIT;
    put(&u, S(TUI_TC_STATUS_LINE_COST, c));
    char *parts[6];
    parts[0] = dur ? xasprintf("%s agent time", dur) : xstrdup("agent time —");
    parts[1] = xasprintf("%s req", rq);
    parts[2] = xasprintf("%s tools", tl);
    parts[3] = xasprintf("%s tok", tk);
    parts[4] = xasprintf("%d/%d timed", timed, reported);
    parts[5] = xasprintf("%d/%zu measured", reported, nrows);
    for (int i = 0; i < 6; i++) {
        putc_s(&u, TUI_TC_DIM, dot);
        putc_s(&u, TUI_TC_DIM, parts[i]);
        free(parts[i]);
    }
    tui_wrap_text_with_ansi(u.s, MAX(1, width), out);
    sb_free(&u);
    free(dur), free(c), free(rq), free(tl), free(tk);
}

static char *tree_prefix(aghub_t *h, const json_t *ref, int max_w, bool cont) {
    const char *id = json_get_str(ref, "id");
    if (json_get_int(h->depth, id, 0) == 0) return xstrdup("");
    bool last = json_get_bool(h->last_sib, id, false);
    strvec_t segs = {0};
    strvec_push(&segs, cont ? (last ? "    " : "│   ") : last ? "└── " : "├── ");
    const char *p = json_get_str(h->parent, id);
    for (int guard = 0; p && !str_eq(p, "Main") && guard < 64; guard++) {
        const char *gp = json_get_str(h->parent, p);
        if (!gp || str_eq(gp, "Main")) break;
        strvec_push(&segs, json_get_bool(h->last_sib, p, false) ? "    " : "│   ");
        p = gp;
    }
    int max_segs = MAX(1, MAX(4, max_w - 2) / 4);
    size_t shown = MIN(segs.n, (size_t)max_segs);
    sb_t b = SB_INIT;
    if (segs.n > shown) sb_append(&b, cont ? "  " : "… ");
    for (size_t i = shown; i > 0; i--) sb_append(&b, segs.v[i - 1]);
    strvec_free(&segs);
    char *r = S(TUI_TC_DIM, b.s ? b.s : "");
    sb_free(&b);
    return r;
}

/* #renderEntry: identity row, task row, metrics row */
static void render_entry(aghub_t *h, const json_t *ref, bool selected, int width, strvec_t *out) {
    int max = MAX(1, width);
    char *cursor = selected ? S(TUI_TC_ACCENT, sym("nav.cursor")) : xstrdup(" ");
    char *branch = h->tree ? tree_prefix(h, ref, max, false) : xstrdup("");
    char *id = aghub_line(json_get_str(ref, "id"));
    char *sid;
    if (selected) sid = bold_fg(TUI_TC_ACCENT, id);
    else { /* the agent's identity colour (omp e696bb732b) */
        char *col = tui_agent_colored(json_get_str(ref, "id"), id);
        sid = tui_bold(col);
        free(col);
    }
    const char *st = json_get_str(ref, "status");
    char *gl = status_glyph(st);
    sb_t left = SB_INIT;
    sb_appendf(&left, "%s %s%s %s", cursor, branch, gl, sid);
    free(gl), free(sid), free(id), free(cursor);
    const char *pid = json_get_str(ref, "parentId");
    if (!h->tree && pid && !str_eq(pid, "Main")) {
        char *t = xasprintf("↳ %s", pid);
        sb_append(&left, "  ");
        putc_s(&left, TUI_TC_DIM, t);
        free(t);
    }
    char *right = model_badge(ref);
    int lw = tui_visible_width(left.s), rw = right ? tui_visible_width(right) : 0;
    if (rw > 0 && lw + 2 + rw <= max) {
        sb_t l = SB_INIT;
        sb_append(&l, left.s);
        tui_sb_spaces(&l, max - lw - rw);
        sb_append(&l, right);
        strvec_push_own(out, sb_detach(&l));
    } else {
        strvec_push_own(out, tui_truncate_to_width(left.s, max, NULL));
    }
    sb_free(&left);
    free(right);
    int bw = tui_visible_width(branch);
    int detail_indent = MIN(max - 1, 4 + bw);
    char *indent, *meta_prefix;
    if (h->tree) {
        char *contp = tree_prefix(h, ref, max, true);
        char *own = aghub_children(h, json_get_str(ref, "id")) ? S(TUI_TC_DIM, "│ ") : xstrdup("  ");
        char *cont = xasprintf("  %s%s", contp, own);
        free(contp), free(own);
        int meta_indent = MIN(MAX(0, max - 1), 4 + MAX(0, h->max_depth) * 4);
        if (tui_visible_width(cont) == detail_indent) {
            indent = xstrdup(cont);
            sb_t m = SB_INIT;
            sb_append(&m, cont);
            tui_sb_spaces(&m, meta_indent - detail_indent);
            meta_prefix = sb_detach(&m);
        } else {
            sb_t a = SB_INIT, m = SB_INIT;
            tui_sb_spaces(&a, detail_indent);
            tui_sb_spaces(&m, meta_indent);
            indent = sb_detach(&a);
            meta_prefix = sb_detach(&m);
        }
        free(cont);
    } else {
        sb_t a = SB_INIT;
        tui_sb_spaces(&a, detail_indent);
        indent = sb_detach(&a);
        meta_prefix = xstrdup(indent);
    }
    free(branch);
    int dw = MAX(1, max - detail_indent);
    const char *task = aghub_task(ref);
    if (task) {
        char *one = aghub_task_summary(task), *t = trunc_w(one, dw), *m = S(TUI_TC_MUTED, t);
        strvec_push_own(out, xasprintf("%s%s", indent, m));
        free(one), free(t), free(m);
    }
    char *age = age_of(json_get_int(ref, "lastActivity", now_ms()));
    aghub_metrics_t mt;
    char *meta = aghub_metrics(ref, &mt) ? metric_columns(&mt, age) : xasprintf("usage %s %s", sym("sep.dot"), age);
    char *dm = S(TUI_TC_DIM, meta);
    strvec_push_own(out, xasprintf("%s%s", meta_prefix, dm));
    free(age), free(meta), free(dm), free(indent), free(meta_prefix);
}

static void roster_panel(aghub_t *h, int width, int rows, strvec_t *out) {
    strvec_t lines = {0};
    summary_lines(h, width, &lines);
    if (rows >= 8) strvec_push(&lines, "");
    int notice_n = h->notice ? 1 : 0;
    int budget = MAX(0, rows - (int)lines.n - notice_n);
    int n = (int)json_len(h->rows);
    if (!n) {
        const char *empty[3];
        char *a = S(TUI_TC_MUTED, sym("status.shadowed")), *b = tui_bold("No agents in this session");
        char *l0 = xasprintf("%s %s", a, b);
        char *l1 = S(TUI_TC_DIM, "Finished, parked, and killed subagents remain with the session that created them.");
        char *l2 = S(TUI_TC_DIM, "Resume that session with omc --continue, or spawn a task here.");
        empty[0] = l0, empty[1] = l1, empty[2] = l2;
        for (int i = 0; i < 3 && i < budget; i++) strvec_push(&lines, empty[i]);
        free(a), free(b), free(l0), free(l1), free(l2);
    } else if (budget > 0) {
        /* grow a window around the selection */
        strvec_t *ent = xcalloc((size_t)n, sizeof *ent);
        bool *done = xcalloc((size_t)n, sizeof *done);
#define ENTRY(i) (done[i] ? &ent[i] : (render_entry(h, json_at(h->rows, (size_t)(i)), (i) == h->sel, width, &ent[i]), done[i] = true, &ent[i]))
        int start = h->sel, end = h->sel + 1;
        int used = (int)ENTRY(h->sel)->n;
        if (used > budget) {
            for (int k = 0; k < budget; k++) strvec_push(&lines, ENTRY(h->sel)->v[k]);
        } else {
            for (bool grew = true; grew;) {
                grew = false;
                if (end < n && used + (int)ENTRY(end)->n <= budget) used += (int)ENTRY(end)->n, end++, grew = true;
                if (start > 0 && used + (int)ENTRY(start - 1)->n <= budget) start--, used += (int)ENTRY(start)->n, grew = true;
            }
            for (int markers = (start > 0) + (end < n); used + markers > budget && start < end; markers = (start > 0) + (end < n)) {
                if (end - 1 > h->sel) end--, used -= (int)ENTRY(end)->n;
                else if (start < h->sel) used -= (int)ENTRY(start)->n, start++;
                else break;
            }
            bool top = start > 0 && used < budget;
            bool bottom = end < n && used + (top ? 1 : 0) < budget;
            if (top) {
                char *t = xasprintf("… %d more", start);
                strvec_push_own(&lines, S(TUI_TC_DIM, t));
                free(t);
            }
            for (int i = start; i < end; i++)
                for (size_t k = 0; k < ENTRY(i)->n; k++) strvec_push(&lines, ENTRY(i)->v[k]);
            if (bottom) {
                char *t = xasprintf("… %d more", n - end);
                strvec_push_own(&lines, S(TUI_TC_DIM, t));
                free(t);
            }
        }
#undef ENTRY
        for (int i = 0; i < n; i++) strvec_free(&ent[i]);
        free(ent);
        free(done);
    }
    if (h->notice) {
        char *one = aghub_line(h->notice), *t = trunc_w(one, MAX(10, width));
        strvec_push_own(&lines, S(TUI_TC_ERROR, t));
        free(one), free(t);
    }
    for (size_t i = 0; i < lines.n && (int)i < rows; i++) strvec_push(out, lines.v[i]);
    for (int i = (int)lines.n; i < rows; i++) strvec_push(out, "");
    strvec_free(&lines);
}

static void detail_panel(aghub_t *h, int width, int rows, strvec_t *out) {
    const json_t *ref = aghub_selected(h);
    if (!ref) {
        strvec_push_own(out, S(TUI_TC_DIM, "Select an agent to inspect"));
        for (int i = 1; i < rows; i++) strvec_push(out, "");
        return;
    }
    const char *dot = sym("sep.dot");
    strvec_t L = {0};
#define ADD(s) strvec_push_own(&L, trunc_w((s), width))
#define SECTION(label, content_rows)                                                         \
    do {                                                                                     \
        if (L.n > 0 && (int)L.n + 1 + (content_rows) < rows) strvec_push(&L, "");            \
        char *sec_ = bold_fg(TUI_TC_ACCENT, label);                                          \
        ADD(sec_);                                                                           \
        free(sec_);                                                                          \
    } while (0)
    const char *st = json_get_str(ref, "status");
    const char *id = json_get_str(ref, "id");
    const char *dn = json_get_str(ref, "displayName");
    {
        char *g = status_glyph(st), *nm = aghub_line(dn && *dn ? dn : id), *b = tui_bold(nm), *l = xasprintf("%s %s", g, b);
        ADD(l);
        free(g), free(nm), free(b), free(l);
    }
    if (dn && *dn && !str_eq(dn, id)) {
        char *t = S(TUI_TC_DIM, id);
        ADD(t);
        free(t);
    }
    aghub_metrics_t m;
    bool has_m = aghub_metrics(ref, &m);
    {
        char *d = has_m ? aghub_duration(&m) : NULL;
        char *age = age_of(json_get_int(ref, "lastActivity", now_ms()));
        char *details = d ? xasprintf("%s%sactive %s", d, dot, age) : xasprintf("active %s", age);
        char *tail = xasprintf("%s%s", dot, details), *dt = S(TUI_TC_DIM, tail), *sw = status_text(st, st);
        char *l = xasprintf("%s%s", sw, dt);
        ADD(l);
        free(d), free(age), free(details), free(tail), free(dt), free(sw), free(l);
    }
    char *badge = model_badge(ref);
    if (badge) {
        ADD(badge);
        free(badge);
    }
    const char *task = aghub_task(ref);
    if (task) {
        SECTION("Task", 0);
        char *one = aghub_task_summary(task);
        strvec_t w = {0};
        tui_wrap_text_with_ansi(one, MAX(1, width), &w);
        for (size_t i = 0; i < w.n && i < 2; i++) ADD(w.v[i]);
        strvec_free(&w);
        free(one);
    }
    char *current = aghub_current(ref);
    if (current) {
        SECTION("Current", 0);
        char *one = aghub_line(current);
        strvec_t w = {0};
        tui_wrap_text_with_ansi(one, MAX(1, width), &w);
        for (size_t i = 0; i < w.n && i < 2; i++) ADD(w.v[i]);
        strvec_free(&w);
        free(one);
        free(current);
    }
    SECTION("Usage", 1);
    if (has_m) {
        char *mt = aghub_metrics_text(&m);
        strvec_t w = {0};
        tui_wrap_text_with_ansi(mt, MAX(1, width), &w);
        for (size_t i = 0; i < w.n && i < 3; i++) ADD(w.v[i]);
        strvec_free(&w);
        free(mt);
        if (m.ctx_tokens && m.ctx_window) {
            char *g = context_gauge(m.ctx_tokens, m.ctx_window);
            ADD(g);
            free(g);
        }
    } else {
        char *t = S(TUI_TC_DIM, "usage —");
        ADD(t);
        free(t);
    }
    SECTION("Lineage", 0);
    int nchild = aghub_children(h, id);
    {
        const char *pid = json_get_str(ref, "parentId");
        char *l = nchild ? xasprintf("Spawned by %s%s%d children", pid ? pid : "Main", dot, nchild) : xasprintf("Spawned by %s", pid ? pid : "Main");
        ADD(l);
        free(l);
    }
    if (nchild) {
        sb_t ids = SB_INIT;
        int shown = 0;
        const json_t *r;
        json_arr_foreach(h->rows, i, r) {
            const char *pp = json_get_str(r, "parentId");
            if (!str_eq(pp ? pp : "Main", id)) continue;
            char *cand = ids.len ? xasprintf("%s, %s", ids.s, json_get_str(r, "id")) : xstrdup(json_get_str(r, "id"));
            int rem = nchild - shown - 1;
            char *sfx = rem > 0 ? xasprintf(", … +%d", rem) : xstrdup("");
            char *full = xasprintf("%s%s", cand, sfx);
            bool over = tui_visible_width(full) > width;
            free(full), free(sfx);
            if (over) {
                int omitted = nchild - shown - (ids.len ? 0 : 1);
                char *t = xasprintf("%s%s", ids.len ? ids.s : json_get_str(r, "id"), omitted > 0 ? "" : "");
                char *t2 = omitted > 0 ? xasprintf("%s, … +%d", t, omitted) : xstrdup(t);
                sb_clear(&ids);
                put(&ids, trunc_w(t2, width));
                free(t), free(t2), free(cand);
                shown = nchild;
                break;
            }
            sb_clear(&ids);
            sb_append(&ids, cand);
            free(cand);
            shown++;
        }
        char *d = S(TUI_TC_DIM, ids.s ? ids.s : "");
        ADD(d);
        free(d);
        sb_free(&ids);
    }
    {
        char *dt = aghub_datetime(json_get_int(ref, "createdAt", now_ms())), *t = xasprintf("Registered %s", dt), *d = S(TUI_TC_DIM, t);
        ADD(d);
        free(dt), free(t), free(d);
    }
    SECTION("Changes", 0);
    {
        char *d = S(TUI_TC_DIM, json_get_bool(ref, "readOnly", false) ? "Read-only · 0 LoC"
                                                                        : "Shared workspace · per-agent LoC not attributable");
        ADD(d);
        free(d);
    }
    if (json_get_str(ref, "outputPath")) { /* the `<id>.md` output artifact (addWrapped, two rows) */
        char *sp = tc_shorten_path(json_get_str(ref, "outputPath")), *l = xasprintf("Output %s", sp), *one = aghub_line(l);
        strvec_t w = {0};
        tui_wrap_text_with_ansi(one, MAX(1, width), &w);
        for (size_t i = 0; i < w.n && i < 2; i++) ADD(w.v[i]);
        strvec_free(&w);
        free(sp), free(l), free(one);
    }
    if ((int)L.n < rows) strvec_push(&L, "");
    if ((int)L.n < rows) {
        char *t = bold_fg(TUI_TC_ACCENT, "Recent activity");
        ADD(t);
        free(t);
    }
    int budget = MAX(0, rows - (int)L.n);
    size_t total = 0;
    for (size_t i = 0; i < h->acts.n; i++)
        if (str_eq(h->acts.v[i].agent, id)) total++;
    if (!total && budget > 0) {
        char *t = S(TUI_TC_MUTED, "No response or tool activity yet");
        ADD(t);
        free(t);
    } else if (budget > 0) {
        size_t skip = total > (size_t)budget ? total - (size_t)budget : 0, seen = 0;
        for (size_t i = 0; i < h->acts.n; i++) {
            const aghub_act_t *a = &h->acts.v[i];
            if (!str_eq(a->agent, id)) continue;
            if (seen++ < skip) continue;
            char *clk = aghub_clock(a->ts), *dc = S(TUI_TC_DIM, clk), *gl = activity_glyph(a);
            char *tt = aghub_line(aghub_act_title(a)), *ttt = trunc_w(tt, width), *mt = S(TUI_TC_MUTED, ttt);
            char *prefix = xasprintf("%s %s %s ", dc, gl, mt);
            char *sl = aghub_act_summary(a), *sm = aghub_line(sl), *smt = trunc_w(sm, MAX(1, width - tui_visible_width(prefix)));
            char *l = xasprintf("%s%s", prefix, smt);
            ADD(l);
            free(clk), free(dc), free(gl), free(tt), free(ttt), free(mt), free(prefix), free(sm), free(smt), free(l), free(sl);
        }
    }
#undef ADD
#undef SECTION
    int max_scroll = MAX(0, (int)L.n - rows);
    h->detail_scroll = MIN(h->detail_scroll, max_scroll);
    for (int i = 0; i < rows; i++) {
        int k = h->detail_scroll + i;
        strvec_push(out, k < (int)L.n ? L.v[k] : "");
    }
    strvec_free(&L);
}

static char *footer_agents(aghub_t *h, bool narrow_details, int avail) {
    const char *next = h->tree ? "flat" : "by parent";
    char *filter;
    if (h->agent_filter_editing) {
        char *in = ui_input_render(&h->agent_filter, "", tui_visible_width(ui_input_value(&h->agent_filter)) + 1, true);
        filter = xasprintf("/%s  ·  ", in);
        free(in);
    } else if (*ui_input_value(&h->agent_filter)) filter = xasprintf("/%s  ·  ", ui_input_value(&h->agent_filter));
    else filter = xstrdup("");
    char *jk = key_hints2("j", "k"), *pg = key_hints2("pageUp", "pageDown"), *en = tui_key_hint("enter"), *t = tui_key_hint("t"),
         *esc = tui_key_hint("escape"), *tab = tui_key_hint("tab"), *rx = key_hints2("r", "x"), *r = tui_key_hint("r"), *x = tui_key_hint("x");
    char *s;
    if (narrow_details)
        s = xasprintf("%s1:agents  2:activity  %s:roster  %s:scroll  %s:open  %s:%s  %s:roster", filter, tab, pg, en, t, next, esc);
    else if (avail < 96)
        s = xasprintf("%s%s:select  %s:open  %s:%s  %s:details  %s:manage  %s:close", filter, jk, en, t, next, tab, rx, esc);
    else
        s = xasprintf("%s1:agents  2:activity  %s/wheel:select  %s:details  %s/click:open  %s:%s  %s:revive  %s:kill  %s:close", filter,
                      jk, pg, en, t, next, r, x, esc);
    char *d = S(TUI_TC_DIM, s);
    free(s), free(filter), free(jk), free(pg), free(en), free(t), free(esc), free(tab), free(rx), free(r), free(x);
    return d;
}

static int term_rows(const ui_t *u) { return tui_term(u->tui)->rows > 0 ? tui_term(u->tui)->rows : 40; }

static void render_agents(aghub_t *h, int width, strvec_t *out) {
    int content = MAX(1, term_rows(h->u) - 4);
    /* SplitPane: prefix "│ ", divider " │ ", suffix " │"; left ratio 0.58 min 48, right min 34, split at 96 */
    int avail = MAX(0, width - 7);
    bool split = width >= 96 && avail >= 48 + 34;
    h->split = split;
    int L = 0, R = 0;
    if (split) {
        int desired = (int)floor(width * 0.58);
        L = MAX(0, MIN(avail - 34, MAX(48, desired)));
        R = MAX(0, avail - L);
    }
    const json_t *sel = aghub_selected(h);
    if (split) strvec_push_own(out, top_split(width, "Agent Hub", L));
    else if (h->narrow_details && sel) {
        char *t = xasprintf("Agent Hub · %s", json_get_str(sel, "id"));
        strvec_push_own(out, ui_box_top(width, t));
        free(t);
    } else strvec_push_own(out, ui_box_top(width, "Agent Hub"));
    char *bar = S(TUI_TC_BORDER, sym("boxRound.vertical"));
    if (split) {
        strvec_t left = {0}, right = {0};
        roster_panel(h, L, content, &left);
        detail_panel(h, R, content, &right);
        for (int i = 0; i < content; i++) {
            char *l = pad_to(i < (int)left.n ? left.v[i] : "", L), *r = pad_to(i < (int)right.n ? right.v[i] : "", R);
            strvec_push_own(out, xasprintf("%s %s %s %s %s", bar, l, bar, r, bar));
            free(l), free(r);
        }
        strvec_free(&left), strvec_free(&right);
        strvec_push_own(out, divider_split(width, L));
    } else {
        int w = MAX(0, width - 4);
        strvec_t pane = {0};
        if (h->narrow_details) detail_panel(h, w, content, &pane);
        else roster_panel(h, w, content, &pane);
        for (int i = 0; i < content; i++) strvec_push_own(out, hub_row(i < (int)pane.n ? pane.v[i] : "", width));
        strvec_free(&pane);
        strvec_push_own(out, ui_box_divider(width));
    }
    free(bar);
    char *f = footer_agents(h, split ? false : h->narrow_details, MAX(1, width - 4));
    strvec_push_own(out, hub_row(f, width));
    free(f);
    strvec_push_own(out, ui_box_bottom(width));
}

static void render_activity(aghub_t *h, int width, strvec_t *out) {
    int inner = MAX(1, width - 4);
    int content = MAX(1, term_rows(h->u) - 4);
    strvec_t body = {0};
    strvec_push_own(&body, section_tabs(h));
    const json_t *s = aghub_selected(h);
    const char *sid = s ? json_get_str(s, "id") : NULL;
    char *scope = h->scope == 0 ? xstrdup("all agents") : h->scope == 1 ? xstrdup(sid ? sid : "selected agent")
                                                                           : xasprintf("%s subtree", sid ? sid : "selected");
    char *search;
    if (h->act_search_editing) {
        char *in = ui_input_render(&h->act_search, "", tui_visible_width(ui_input_value(&h->act_search)) + 1, true);
        char *t = xasprintf("search: %s", in);
        search = S(TUI_TC_ACCENT, t);
        free(in), free(t);
    } else if (*ui_input_value(&h->act_search)) search = xasprintf("search: %s", ui_input_value(&h->act_search));
    else search = xstrdup("search: —");
    const char *dot = sym("sep.dot");
    char *st = xasprintf("%s%s%s%s%s%s%s", scope, dot, FILTERS[h->filter], dot, h->follow ? "following" : "paused", dot, search);
    strvec_push_own(&body, S(TUI_TC_DIM, st));
    free(st), free(scope), free(search);
    if (content >= 8) strvec_push(&body, "");
    int budget = MAX(0, content - (int)body.n);
    int n = (int)h->act_view.n;
    if (!n && budget > 0) {
        strvec_push_own(&body, S(TUI_TC_MUTED, *ui_input_value(&h->act_search) ? "No matching activity" : "No agent activity recorded yet"));
    } else if (budget > 0) {
        int sel = MIN(h->act_sel, n - 1);
        int start = h->follow ? MAX(0, n - budget) : MAX(0, MIN(sel - budget / 2, n - budget));
        int end = MIN(n, start + budget);
        if (start > 0) {
            char *t = xasprintf("… %d earlier", start);
            strvec_push_own(&body, S(TUI_TC_DIM, t));
            free(t);
        }
        for (int i = start + (start > 0); i < end; i++) {
            const aghub_act_t *a = &h->acts.v[h->act_view.v[i]];
            char *cursor = i == sel ? S(TUI_TC_ACCENT, sym("nav.cursor")) : xstrdup(" ");
            char *clk = aghub_clock(a->ts), *dc = S(TUI_TC_DIM, clk), *gl = activity_glyph(a);
            char *ag1 = aghub_line(a->agent), *ag = trunc_w(ag1, MAX(8, MIN(18, (int)floor(inner * 0.18)))), *agb = tui_bold(ag);
            char *tt1 = aghub_line(aghub_act_title(a)), *tt = trunc_w(tt1, inner), *ttc = S(a->kind == AK_RESPONSE ? TUI_TC_SUCCESS : TUI_TC_MUTED, tt);
            char *prefix = xasprintf("%s %s %s %s %s", cursor, dc, gl, agb, ttc);
            int availw = MAX(1, inner - tui_visible_width(prefix) - tui_visible_width(dot));
            char *sl = aghub_act_summary(a), *sm1 = aghub_line(sl), *sm = trunc_w(sm1, availw), *dd = S(TUI_TC_DIM, dot);
            strvec_push_own(&body, xasprintf("%s%s%s", prefix, dd, sm));
            free(cursor), free(clk), free(dc), free(gl), free(ag1), free(ag), free(agb), free(tt1), free(tt), free(ttc), free(prefix),
                free(sm1), free(sm), free(dd), free(sl);
        }
    }
    strvec_push_own(out, ui_box_top(width, "Agent Hub"));
    for (int i = 0; i < content; i++) strvec_push_own(out, hub_row(i < (int)body.n ? body.v[i] : "", width));
    strvec_free(&body);
    strvec_push_own(out, ui_box_divider(width));
    char *jk = key_hints2("j", "k"), *en = tui_key_hint("enter"), *sp = tui_key_hint("space"), *f = tui_key_hint("f"), *s2 = tui_key_hint("s"),
         *esc = tui_key_hint("escape");
    char *ft = xasprintf("1:agents  %s:select  %s:transcript  %s:follow  %s:filter  %s:scope  /:search  %s:close", jk, en, sp, f, s2, esc);
    char *fd = S(TUI_TC_DIM, ft);
    strvec_push_own(out, hub_row(fd, width));
    free(jk), free(en), free(sp), free(f), free(s2), free(esc), free(ft), free(fd);
    strvec_push_own(out, ui_box_bottom(width));
}

static void hub_render(tui_component_t *c, int width, strvec_t *out) {
    aghub_t *h = (aghub_t *)c;
    strvec_t frame = {0};
    if (h->section == 1) render_activity(h, width, &frame);
    else render_agents(h, width, &frame);
    int th = term_rows(h->u);
    if ((int)frame.n <= th) {
        for (size_t i = 0; i < frame.n; i++) strvec_push_own(out, tui_truncate_to_width(frame.v[i], MAX(1, width), ""));
    } else {
        int foot = MIN(3, (int)frame.n), body_end = MAX(0, th - foot);
        for (int i = 0; i < body_end; i++) strvec_push(out, frame.v[i]);
        for (int i = (int)frame.n - foot; i < (int)frame.n && (int)out->n < th; i++) strvec_push(out, frame.v[i]);
    }
    strvec_free(&frame);
}

static void hub_age_tick(void *ud) {
    aghub_t *h = ud;
    if (!tui_native_rendering()) tui_request_render(h->u->tui); /* Tern's picker shows no ages */
}

void aghub_open_transcript(aghub_t *h, const char *id) {
    json_t *ref = agents_get(id);
    if (!ref) return;
    json_free(ref);
    free(h->notice);
    h->notice = NULL;
    atv_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &VIEWER_VT);
    v->base.describe = atv_describe;
    v->base.focus_node = atv_focus;
    v->base.version = atv_version;
    v->u = h->u;
    v->hub = h;
    v->id = xstrdup(id);
    v->follow = true;
    v->body = ui_transcript_new(true);
    v->ed = tui_editor_new();
    tui_editor_set_composer(v->ed, "box");
    v->ed->max_height = 4;
    if (h->u->editor) snprintf(v->ed->text_fg, sizeof v->ed->text_fg, "%s", h->u->editor->text_fg);
    v->ed->base.tui = h->u->tui;
    v->ed->base.focused = true; /* the viewer routes keys to it: draw its caret */
    tui_editor_set_on_submit(v->ed, viewer_submit, v);
    viewer_reload(v);
    v->timer = tui_add_timer(h->u->tui, 250, true, viewer_tick, v);
    h->viewer = v;
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(h->u->tui, &v->base, &o);
    tui_set_focus(h->u->tui, &v->base);
    tui_request_render(h->u->tui);
}

void atv_close(atv_t *v, bool hub_too) {
    aghub_t *h = v->hub;
    tui_overlay_hide(v->u->tui, &v->base);
    h->viewer = NULL;
    tui_component_destroy(&v->base);
    if (hub_too) aghub_close(h);
    else {
        tui_set_focus(h->u->tui, &h->base);
        tui_request_render(h->u->tui);
    }
}

void aghub_notice(aghub_t *h, char *owned) {
    free(h->notice);
    h->notice = owned;
}

void aghub_activate(aghub_t *h, const json_t *ref) {
    ui_t *u = h->u; /* aghub_close frees h */
    aghub_notice(h, NULL);
    char *id = xstrdup(json_get_str(ref, "id")), *err = NULL;
    if (ui_focus_agent(u, id, &err)) aghub_close(h);
    else aghub_notice(h, err);
    free(id);
    tui_request_render(u->tui);
}

void aghub_revive(aghub_t *h) {
    const json_t *ref = aghub_selected(h);
    if (!ref) return;
    const char *st = json_get_str(ref, "status");
    if (!str_eq(st, "parked") && !str_eq(st, "aborted")) {
        aghub_notice(h, xasprintf("Agent \"%s\" is %s — only parked or killed agents can be revived.", json_get_str(ref, "id"), st));
        tui_request_render(h->u->tui);
        return;
    }
    aghub_notice(h, NULL);
    char *err = NULL;
    if (!agents_revive(json_get_str(ref, "id"), &err)) aghub_notice(h, err);
    aghub_refresh(h);
    tui_request_render(h->u->tui);
}

void aghub_kill(aghub_t *h) {
    const json_t *ref = aghub_selected(h);
    if (!ref) return;
    aghub_notice(h, NULL);
    char *err = NULL;
    char *id = xstrdup(json_get_str(ref, "id"));
    if (h->u->focus_id && str_eq(h->u->focus_id, id)) ui_unfocus(h->u, NULL);
    if (!agents_kill(id, &err)) aghub_notice(h, err);
    free(id);
    aghub_refresh(h);
    tui_request_render(h->u->tui);
}

void aghub_show(aghub_t *h, int s) {
    if (h->section == s) return;
    h->section = s;
    h->narrow_details = false;
    if (s == 1) aghub_refresh_activity(h);
    tui_request_render(h->u->tui);
}

void aghub_select(aghub_t *h, int i) {
    if (i != h->sel) h->detail_scroll = 0;
    h->sel = i;
    const json_t *r = aghub_selected(h);
    free(h->detail_id);
    h->detail_id = r ? xstrdup(json_get_str(r, "id")) : NULL;
}

static bool is_enter(const tui_key_t *k) { return k->kind == TUI_KEY_ENTER && !k->mods; }
static bool is_char(const tui_key_t *k, char c) {
    return k->kind == TUI_KEY_CHAR && k->codepoint == (uint32_t)c && !(k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER));
}

void aghub_toggle_follow(aghub_t *h) {
    h->follow = !h->follow;
    if (h->follow && h->act_view.n) h->act_sel = (int)h->act_view.n - 1;
}

static bool activity_key(aghub_t *h, const tui_key_t *k) {
    if (h->act_search_editing) {
        if (k->kind == TUI_KEY_ESCAPE || is_enter(k)) h->act_search_editing = false;
        else if (!ui_input_key(&h->act_search, k)) return true;
        aghub_refresh_activity(h);
        tui_request_render(h->u->tui);
        return true;
    }
    if (k->kind == TUI_KEY_ESCAPE) {
        if (*ui_input_value(&h->act_search)) {
            ui_input_set(&h->act_search, "");
            aghub_refresh_activity(h);
            tui_request_render(h->u->tui);
        } else aghub_close(h);
        return true;
    }
    if (k->kind == TUI_KEY_LEFT && !k->mods) {
        aghub_show(h, 0);
        return true;
    }
    if (is_char(k, '/')) h->act_search_editing = true;
    else if (is_char(k, ' ')) aghub_toggle_follow(h);
    else if (is_char(k, 'f')) {
        h->filter = (h->filter + 1) % 4;
        aghub_refresh_activity(h);
    } else if (is_char(k, 's')) {
        h->scope = (h->scope + 1) % 3;
        aghub_refresh_activity(h);
    } else if (is_char(k, 'j') || tui_kb(k, "tui.select.down")) {
        if (h->act_view.n) h->follow = false, h->act_sel = MIN(h->act_sel + 1, (int)h->act_view.n - 1);
    } else if (is_char(k, 'k') || tui_kb(k, "tui.select.up")) {
        if (h->act_view.n) h->follow = false, h->act_sel = MAX(h->act_sel - 1, 0);
    } else if (tui_key_matches(k, "home") || tui_key_matches(k, "end")) { /* the first / last row (omp 45a2089bf8) */
        if (h->act_view.n) h->follow = false, h->act_sel = tui_key_matches(k, "home") ? 0 : (int)h->act_view.n - 1;
    } else if (is_enter(k)) {
        if (h->act_sel < (int)h->act_view.n) {
            char *id = xstrdup(h->acts.v[h->act_view.v[h->act_sel]].agent);
            aghub_open_transcript(h, id);
            free(id);
        }
        return true;
    }
    tui_request_render(h->u->tui);
    return true;
}

static bool table_key(aghub_t *h, const tui_key_t *k) {
    int n = (int)json_len(h->rows);
    if (h->agent_filter_editing) {
        if (k->kind == TUI_KEY_ESCAPE || is_enter(k)) {
            h->agent_filter_editing = false;
            if (k->kind == TUI_KEY_ESCAPE) ui_input_set(&h->agent_filter, "");
        } else if (!ui_input_key(&h->agent_filter, k)) return true;
        aghub_refresh(h);
        tui_request_render(h->u->tui);
        return true;
    }
    if (k->kind == TUI_KEY_ESCAPE) {
        if (*ui_input_value(&h->agent_filter)) {
            ui_input_set(&h->agent_filter, "");
            aghub_refresh(h);
        } else if (h->narrow_details && !h->split) h->narrow_details = false;
        else {
            aghub_close(h);
            return true;
        }
        tui_request_render(h->u->tui);
        return true;
    }
    if (is_char(k, '/')) {
        h->agent_filter_editing = true;
    } else if (k->kind == TUI_KEY_TAB && !h->split) {
        if (n) h->narrow_details = !h->narrow_details;
    } else if ((h->split || h->narrow_details) && k->kind == TUI_KEY_PAGEUP) {
        h->detail_scroll = MAX(0, h->detail_scroll - 5);
    } else if ((h->split || h->narrow_details) && k->kind == TUI_KEY_PAGEDOWN) {
        h->detail_scroll += 5;
    } else if (is_char(k, 't')) {
        h->tree = !h->tree;
        aghub_refresh(h);
    } else if (k->kind == TUI_KEY_LEFT && !k->mods) {
        if (h->narrow_details && !h->split) h->narrow_details = false;
        else {
            int64_t now = now_ms();
            if (now - h->last_left_tap < 500) {
                h->last_left_tap = 0;
                aghub_close(h);
                return true;
            }
            h->last_left_tap = now;
        }
    } else if (is_char(k, 'j') || tui_kb(k, "tui.select.down")) {
        if (n) aghub_select(h, MIN(h->sel + 1, n - 1));
    } else if (is_char(k, 'k') || tui_kb(k, "tui.select.up")) {
        if (n) aghub_select(h, MAX(h->sel - 1, 0));
    } else if (tui_key_matches(k, "home") || tui_key_matches(k, "end")) { /* the first / last agent (omp 45a2089bf8) */
        if (n) aghub_select(h, tui_key_matches(k, "home") ? 0 : n - 1);
    } else if (is_enter(k)) {
        const json_t *r = aghub_selected(h);
        if (r) {
            json_t *ref = json_clone(r);
            aghub_activate(h, ref);
            json_free(ref);
        }
        return true;
    } else if (is_char(k, 'r')) {
        aghub_revive(h);
        return true;
    } else if (is_char(k, 'x')) {
        aghub_kill(h);
        return true;
    }
    tui_request_render(h->u->tui);
    return true;
}

static bool hub_key(tui_component_t *c, const tui_key_t *k) {
    aghub_t *h = (aghub_t *)c;
    if (tui_native_rendering()) {
        h->split = true; /* the preview stands beside the list: there is nothing to swap */
        if (h->section == AGHUB_AGENTS && (k->kind == TUI_KEY_PAGEUP || k->kind == TUI_KEY_PAGEDOWN)) {
            if (ov_scroll_key(&h->scrolled, k)) tui_request_render(h->u->tui);
            return true;
        }
    }
    if (tui_kb(k, "app.agents.hub") || tui_kb(k, "app.session.observe")) {
        aghub_close(h);
        return true;
    }
    if (h->section == 1 && h->act_search_editing) return activity_key(h, k);
    if (!h->agent_filter_editing && is_char(k, '1')) {
        aghub_show(h, 0);
        return true;
    }
    if (!h->agent_filter_editing && is_char(k, '2')) {
        aghub_show(h, 1);
        return true;
    }
    return h->section == 1 ? activity_key(h, k) : table_key(h, k);
}

static void hub_destroy(tui_component_t *c) {
    aghub_t *h = (aghub_t *)c;
    json_free(h->rows), json_free(h->ranks), json_free(h->depth), json_free(h->parent), json_free(h->last_sib);
    json_free(h->matched), json_free(h->items), json_free(h->act_items);
    ui_input_free(&h->agent_filter);
    ui_input_free(&h->act_search);
    free(h->notice), free(h->detail_id);
    arows_clear(&h->acts);
    vec_free(&h->acts);
    vec_free(&h->act_view);
    free(h);
}

static const tui_component_vt HUB_VT = {"agent-hub", hub_render, hub_key, NULL, hub_destroy};

void aghub_close(aghub_t *h) {
    ui_t *u = h->u;
    if (h->viewer) {
        atv_t *v = h->viewer;
        tui_overlay_hide(u->tui, &v->base);
        h->viewer = NULL;
        tui_component_destroy(&v->base);
    }
    if (h->age_timer) tui_remove_timer(u->tui, h->age_timer);
    if (h->refresh_timer) tui_remove_timer(u->tui, h->refresh_timer);
    tui_overlay_hide(u->tui, &h->base);
    tui_alt_screen(u->tui, false);
    /* a prompt that asked for the keys while the page was open has them now */
    if (!tui_focus(u->tui) || tui_focus(u->tui) == &u->editor->base) ui_focus_editor_area(u);
    u->hub = NULL;
    tui_component_destroy(&h->base);
    tui_request_render(u->tui);
}

void ui_agent_hub_open(ui_t *u, bool activity, bool require_content, bool arm_close) {
    if (u->hub) { /* a repeat request reuses the open hub, still honoring its deep link */
        if (activity) aghub_show(u->hub, 1);
        return;
    }
    if (require_content) {
        size_t all = 0;
        agents_counts(NULL, &all);
        if (!all) return;
    }
    aghub_t *h = xcalloc(1, sizeof *h);
    tui_component_init(&h->base, &HUB_VT);
    h->base.describe = aghub_describe;
    h->base.focus_node = aghub_focus;
    h->u = u;
    h->section = activity ? 1 : 0;
    h->follow = true;
    h->ranks = json_obj();
    h->depth = json_obj(), h->parent = json_obj(), h->last_sib = json_obj();
    aghub_refresh(h);
    if (arm_close) h->last_left_tap = now_ms();
    u->hub = h;
    h->age_timer = tui_add_timer(u->tui, 5000, true, hub_age_tick, h);
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, &h->base, &o);
    tui_overlay_block_under(u->tui, &h->base); /* blockUnderlyingFocus (omp 61384081d3) */
    tui_set_focus(u->tui, &h->base);
    tui_request_render(u->tui);
}

/* ======================================================================================================== */
/* ---------- session focus (session-focus-controller.ts) ---------- */

static void set_working(ui_t *u, app_t *a) {
    ui_title_busy(u, UI_BUSY_VIEW, u->view && agent_is_running(a->agent));
    if (agent_is_running(a->agent)) {
        ui_chrome_turn(u, true);
        ui_working_start(u);
    } else {
        ui_working_stop(u);
        ui_chrome_turn(u, false);
    }
}

bool ui_focus_agent(ui_t *u, const char *id, char **err) {
    *err = NULL;
    if (!id || str_eq(id, "Main")) {
        ui_unfocus(u, "Returned to main session");
        return true;
    }
    if (u->focus_id && str_eq(u->focus_id, id)) return true;
    if (!agents_revive(id, err)) return false;
    app_t *child = agents_pin(id);
    if (!child) {
        *err = xasprintf("Subagent not running: %s", id);
        return false;
    }
    ix_view_subscribe(u, ui_view_app(u), false);
    if (u->view) agents_unpin(u->view);
    u->view = child;
    free(u->focus_id);
    u->focus_id = xstrdup(id);
    json_t *ref = agents_get(id);
    u->focus_handed_at = str_eq(json_get_str(ref, "status"), "running") ? 0 : agents_accepted_at(id);
    json_free(ref);
    ix_view_subscribe(u, child, true);
    set_working(u, child);
    ui_chat_rebuild(u);
    tui_renew(u->tui);
    /* omp's "Viewing agent <id> — ⎋ returns to main, ←← hops to parent" status never reaches the rebuilt
     * transcript (showStatus lands before the replay settles), so nothing is added here */
    tui_request_render(u->tui);
    return true;
}

void ui_unfocus(ui_t *u, const char *status) {
    if (!u->view) return;
    ix_view_subscribe(u, u->view, false);
    agents_unpin(u->view);
    u->view = NULL;
    free(u->focus_id);
    u->focus_id = NULL;
    ix_view_subscribe(u, u->app, true);
    set_working(u, u->app);
    ui_chat_rebuild(u);
    tui_renew(u->tui);
    UNUSED(status); /* omp's "Returned to main session" status is not visible after the rebuild either */
    tui_request_render(u->tui);
}

/* showAgentHub({trayFirst}): where a tray shows the agents the key goes into it (or nowhere without cards) */
void ui_agent_hub_key(ui_t *u, bool require_content, bool arm_close) {
    if (tray_shown() && (tray_focus(u) || !str_eq(settings_str("display.pinnedAgents", "collapsed"), "off"))) return;
    ui_agent_hub_open(u, false, require_content, arm_close);
}

/* ←← on an empty composer: from main open the hub (when there is something to show); focused: back to main */
void ui_left_tap(ui_t *u) {
    int64_t now = now_ms(), since = now - u->last_left_tap;
    u->last_left_tap = now;
    if (since >= 500) {
        u->left_taps = 1;
        return;
    }
    u->left_taps++;
    if (u->left_taps == 2 && since >= 40) {
        u->left_taps = 0;
        u->last_left_tap = 0;
        if (u->focus_id) ui_unfocus(u, "Returned to main session");
        else {
            ui_hint_record("agents");
            ui_agent_hub_key(u, true, true);
        }
    }
}

/* ======================================================================================================== */
/* ---------- registry changes -> badge, HUD, hub, focus ---------- */

/* #ended: how a registry change ends the focused agent (`ref` NULL: gone): parked, aborted, or `done` once a run
 * handed its result over (a run that hands nothing over, a reply to what the user sent from the view, keeps it) */
static const char *focus_ended(ui_t *u, const json_t *ref) {
    if (!ref) return "gone";
    const char *st = json_get_str(ref, "status");
    if (str_eq(st, "parked") || str_eq(st, "aborted")) return st;
    int64_t at = agents_accepted_at(u->focus_id);
    if (str_eq(st, "idle") && at && at != u->focus_handed_at) return "done";
    return NULL;
}

/* #leave: the ended agent's parent while that is live (running or idle), else the main session. omp's
 * "Agent <id> is <state>; returned to <where>" status lands before the rebuilt transcript settles, as in ui_unfocus. */
static void focus_leave(ui_t *u, const json_t *ref) {
    const char *pid = ref ? json_get_str(ref, "parentId") : NULL;
    json_t *parent = pid && !str_eq(pid, "Main") ? agents_get(pid) : NULL;
    const char *pst = json_get_str(parent, "status");
    if (parent && (str_eq(pst, "running") || str_eq(pst, "idle"))) {
        char *err = NULL;
        ui_focus_agent(u, pid, &err);
        free(err); /* not viewable after all: main below */
    }
    json_free(parent);
    if (u->focus_id && (!pid || !str_eq(u->focus_id, pid))) ui_unfocus(u, NULL);
}

static void hub_refresh_due(void *ud) {
    aghub_t *h = ud;
    h->refresh_timer = 0;
    aghub_refresh(h);
    tui_request_render(h->u->tui);
}

static void agents_sync(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    u->agents_dirty = false;
    pthread_mutex_unlock(&u->mu);
    if (u->focus_id) {
        json_t *ref = agents_get(u->focus_id);
        if (focus_ended(u, ref)) focus_leave(u, ref);
        json_free(ref);
    }
    if (u->hub && !tui_native_rendering()) aghub_refresh(u->hub);
    else if (u->hub && !u->hub->refresh_timer) u->hub->refresh_timer = tui_add_timer(u->tui, HUB_REFRESH_MS, false, hub_refresh_due, u->hub);
    tray_receipts(u);
    tray_schedule(u);
    if (u->subagent_hud) tui_component_invalidate(u->subagent_hud);
    tui_request_render(u->tui);
}

static void agents_changed(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&u->mu);
    bool post = !u->agents_dirty;
    u->agents_dirty = true;
    pthread_mutex_unlock(&u->mu);
    if (post) tui_post(u->tui, agents_sync, u);
}

void ui_agents_init(ui_t *u) { agents_listen(agents_changed, u); }

void ui_agents_shutdown(ui_t *u) {
    agents_unlisten(agents_changed, u);
    if (u->view) {
        ix_view_subscribe(u, u->view, false);
        agents_unpin(u->view);
        u->view = NULL;
    }
    free(u->focus_id);
    u->focus_id = NULL;
}

/* ---------- unit-test hooks (tests/test_agenthub.c) ---------- */

char *ui_hub_format(const char *what, int64_t v) {
    if (str_eq(what, "duration")) return fmt_duration(v);
    if (str_eq(what, "number")) return fmt_number((double)v, -1);
    if (str_eq(what, "age")) return fmt_age(v);
    if (str_eq(what, "cost")) return usage_fmt_cost((double)v / 1e6);
    return NULL;
}

/* formatMetricColumns of a roster ref's progress (NULL without one); owned */
char *ui_hub_metric_columns(const json_t *ref, const char *age) {
    aghub_metrics_t m;
    return aghub_metrics(ref, &m) ? metric_columns(&m, age) : NULL;
}

/* one agent's activity rows as [{source, kind, title, summary, status}]: transcript rows, then live rows */
json_t *ui_hub_activity_rows(const json_t *ref, const json_t *messages) {
    aghub_acts_t live = {0}, tr = {0};
    live_rows(ref, 1000, &live);
    transcript_rows(json_get_str(ref, "id"), messages, &tr);
    json_t *out = json_arr();
    static const char *const K[] = {"response", "tool", "irc", "lifecycle"}, *const ST[] = {"", "pending", "success", "error", "aborted"};
    aghub_acts_t *src[2] = {&tr, &live};
    for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < src[s]->n; i++) {
            const aghub_act_t *a = &src[s]->v[i];
            json_t *o = json_obj();
            json_set_str(o, "source", s ? "live" : "transcript");
            json_set_str(o, "kind", K[a->kind]);
            json_set_str(o, "title", aghub_act_title(a));
            json_set_str(o, "summary", a->summary);
            json_set_str(o, "status", ST[a->status]);
            json_push(out, o);
        }
    arows_clear(&live), arows_clear(&tr);
    vec_free(&live);
    vec_free(&tr);
    return out;
}
