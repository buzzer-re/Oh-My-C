/* approval.c - the tool-approval prompt in the composer's place (port of omp packages/tui overlays/approval-dialog.ts
 * and ExtensionUiController.showCollabAwareApproval) plus the bridge that lets a tool thread wait on it.
 *
 * The approval title and its details sit over a list of choices — optional grants (led by a toggle that keeps them
 * across sessions), Approve, an optional "approve for this session", and Deny — and a key-hint footer. The arrows
 * move between the choices and Enter takes the highlighted one; `app.approval.approve` (Ctrl+Enter / Ctrl+Q)
 * approves this call outright and Esc denies. Enter and the approve chord only arm APPROVE_ARM_MS after mount.
 * The composer stays mounted beneath the dialog and takes every other key: while it holds a draft Enter sends it, and
 * a message sent that way (queued as steering) denies the call and is delivered first; the arrows still move the
 * highlight, and Enter on a navigated choice other than Deny takes it instead.
 * Page Up/Down scroll the details; with a full prompt the expand key (`app.tools.expand`) swaps it in, wrapped.
 *
 * A Tern terminal draws it as nodes (port of omp coding-agent ui/overlays/panels/approval-dialog.tsx): the call as a small
 * terminal, the scopes it can be granted in as a list, and Approve and Deny as buttons only. */
#include "ui/overlays/common.h"
#include "ui/overlays/hook_selector.h"
#include "ui/ui.h"

#include "config/settings.h"
#include "tools/approval.h"
#include "ui/signals.h"

#include <ctype.h>
#include <pthread.h>
#include <time.h>

#define MAX_DETAIL_ROWS 8     /* PREVIEW_LIMITS.COLLAPSED_ITEMS */
#define APPROVE_ARM_MS 500
#define DETAIL_ROWS 8         /* natively: details shown before they scroll */
#define DENY_AND_SEND_LABEL "Deny and send message"

enum { ANS_ONCE = -1, ANS_SESSION = -2, ANS_DENY = -3, ANS_REMEMBER = -4 }; /* >= 0: grant index */

typedef struct {
    char *label;
    int answer;
} choice_t;

typedef struct approval_req approval_req_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    approval_req_t *req;
    char *title;
    strvec_t summary, full;
    bool has_full, expanded;
    int scroll, body_rows;
    char *session_label;
    char *grant_label[2], *grant_always[2];
    size_t ngrants;
    VEC(choice_t) choices;
    int choice;
    bool remember_always;
    bool closed;
    int64_t armed_at;
    /* tools.approvalKeys: strict: only a click, the approve keys and cancel answer; Enter does nothing, not even send
     * a draft, and the arrows stay the draft's */
    bool strict;
    /* an arrow moved the highlight while a draft is open: Enter confirms the highlighted choice instead of the
     * forced deny-and-send; a fresh draft starts unnavigated (was_drafting: the draft flag last seen) */
    bool navigated, was_drafting;
    char *shell;        /* a bash call's whole command, natively in place of its details */
    int64_t scrolls;    /* natively: scroll requests so far, and the last one */
    const char *scroll_by;
    size_t steered;     /* messages queued as steering when it opened, or since some of them left */
    int hold; /* the run shows `blocked` on this approval (ui_signals_hold_blocked); 0: released */
} approval_view_t;

struct approval_req {
    const char *tool_call_id, *tool_name, *status;
    const approval_prompt_t *prompt;
    bool done;
    int answer; /* approval_answer_kind_t */
    int grant;
    bool always;
    bool cancel_posted;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_serial = PTHREAD_MUTEX_INITIALIZER; /* one dialog at a time */
static approval_req_t *g_req;       /* the request a dialog answers (under g_mu) */
static approval_view_t *g_view;     /* its dialog (UI thread) */
static bool g_closed;               /* the UI loop ended: nothing can answer any more */
static const json_t *g_denying[16]; /* steering messages that denied a call (identity tokens) */
static size_t g_ndenying;

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

/* sanitizeDisplayLines: split on newlines, keep what follows the last \r, sanitize, tabs to spaces */
static void display_lines(const char *text, strvec_t *out) {
    strvec_t lines = str_split(text ? text : "", "\n");
    for (size_t i = 0; i < lines.n; i++) {
        const char *l = lines.v[i];
        const char *cr = strrchr(l, '\r');
        if (cr) l = cr + 1;
        char *plain = tui_strip_ansi(l);
        sb_t b = SB_INIT;
        size_t n = strlen(plain);
        for (size_t k = 0; k < n;) {
            uint32_t cp;
            int m = utf8_decode(plain + k, n - k, &cp);
            bool ctl = (cp <= 0x08) || (cp >= 0x0B && cp <= 0x1F) || (cp >= 0x7F && cp <= 0x9F) || cp == 0xFFFD;
            if (!ctl) sb_appendn(&b, plain + k, (size_t)m);
            k += (size_t)m;
        }
        free(plain);
        char *t = tui_replace_tabs(sb_cstr(&b));
        sb_free(&b);
        strvec_push_own(out, t);
    }
    strvec_free(&lines);
}

/* promptDetails: every line after the title, trailing blanks dropped */
static void prompt_details(const strvec_t *lines, strvec_t *out) {
    size_t end = lines->n;
    while (end > 1) {
        char *t = str_trim(lines->v[end - 1]);
        bool blank = !*t;
        free(t);
        if (!blank) break;
        end--;
    }
    for (size_t i = 1; i < end; i++) strvec_push(out, lines->v[i]);
}

static void build_choices(approval_view_t *v) {
    for (size_t i = 0; i < v->choices.n; i++) free(v->choices.v[i].label);
    v->choices.n = 0;
    if (v->ngrants) {
        const char *glyph = tui_sym(v->remember_always ? "checkbox.checked" : "checkbox.unchecked");
        vec_push(&v->choices, ((choice_t){xasprintf("%s Remember across sessions", glyph), ANS_REMEMBER}));
    }
    for (size_t i = 0; i < v->ngrants; i++)
        vec_push(&v->choices, ((choice_t){xstrdup(v->remember_always ? v->grant_always[i] : v->grant_label[i]), (int)i}));
    vec_push(&v->choices, ((choice_t){xstrdup(v->ngrants ? "Approve Once" : "Approve"), ANS_ONCE}));
    if (v->session_label) vec_push(&v->choices, ((choice_t){xstrdup(v->session_label), ANS_SESSION}));
    vec_push(&v->choices, ((choice_t){xstrdup("Deny"), ANS_DENY}));
}

static bool drafting(approval_view_t *v) {
    bool d = !tui_editor_is_empty(v->u->editor) || json_len(v->u->att_images) > 0;
    if (d && !v->was_drafting) v->navigated = false; /* only a draft's start resets navigation, not its edits */
    v->was_drafting = d;
    return d;
}

/* what is highlighted: with a draft Enter sends it, which denies, until the arrows were used */
static int shown_choice(approval_view_t *v, bool draft) { return draft && !v->strict && !v->navigated ? (int)v->choices.n - 1 : v->choice; }

/* the approve keys (appApproveKeys: the bindings, else Ctrl+Enter / Ctrl+Q) formatted, slash-joined */
static char *approve_keys_hint(void) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.approval.approve");
    static const char *const DEF[] = {"ctrl+enter", "ctrl+q"};
    strvec_t parts = {0};
    size_t n = keys && keys->n ? keys->n : 2;
    for (size_t i = 0; i < n; i++) strvec_push_own(&parts, tui_key_hint(keys && keys->n ? keys->v[i] : DEF[i]));
    char *r = strvec_join(&parts, "/");
    strvec_free(&parts);
    return r;
}

static char *expand_key_hint(void) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), "app.tools.expand");
    return tui_key_hint(keys && keys->n ? keys->v[0] : "ctrl+o");
}

static char *footer_hint(approval_view_t *v, bool overflows, bool draft) {
    char *approve = approve_keys_hint(), *cancel = ui_editor_key("tui.select.cancel");
    char *expand = NULL;
    if (v->has_full) {
        char *ek = expand_key_hint();
        expand = xasprintf(" · %s %s", ek, v->expanded ? "less" : "details");
        free(ek);
    }
    char *keys = xasprintf("%s approve · %s deny%s", approve, cancel, expand ? expand : "");
    char *r;
    if (draft && !v->strict) {
        char *submit = ui_editor_key("tui.input.submit");
        r = xasprintf("%s deny and send · %s", submit, keys);
        free(submit);
    } else {
        char *scroll = NULL;
        if (overflows && !draft) {
            char *pu = ui_editor_key("tui.select.pageUp"), *pd = ui_editor_key("tui.select.pageDown");
            scroll = xasprintf(" · %s/%s scroll", pu, pd);
            free(pu);
            free(pd);
        }
        if (v->strict) { /* Enter and the arrows answer nothing: only the approve and deny keys are hinted */
            r = xasprintf("%s%s", keys, scroll ? scroll : "");
        } else {
            char *up = ui_editor_key("tui.select.up"), *down = ui_editor_key("tui.select.down"),
                 *confirm = ui_editor_key("tui.select.confirm");
            r = xasprintf("%s/%s choose · %s select · %s%s · type to deny and steer", up, down, confirm, keys,
                          scroll ? scroll : "");
            free(up);
            free(down);
            free(confirm);
        }
        free(scroll);
    }
    free(approve);
    free(cancel);
    free(expand);
    free(keys);
    return r;
}

static void detail_lines(approval_view_t *v, int width, strvec_t *out) {
    const strvec_t *d = v->expanded && v->has_full ? &v->full : &v->summary;
    for (size_t i = 0; i < d->n; i++) {
        if (!v->expanded) {
            char *c = S(TUI_TC_ACCENT, d->v[i]);
            strvec_push_own(out, tui_truncate_to_width(c, width, NULL));
            free(c);
        } else if (!*d->v[i]) {
            strvec_push(out, "");
        } else {
            char *c = S(TUI_TC_ACCENT, d->v[i]);
            tui_wrap_text_with_ansi(c, width, out);
            free(c);
        }
    }
}

static void approval_render(tui_component_t *c, int width, strvec_t *out) {
    approval_view_t *v = (approval_view_t *)c;
    int inner = MAX(1, width - 4);
    strvec_t lines = {0};
    detail_lines(v, inner, &lines);
    int rows = MAX(1, MIN((int)lines.n, MAX_DETAIL_ROWS));
    bool overflows = (int)lines.n > rows;
    if (overflows && inner > 1) { /* leave a column for the scrollbar */
        strvec_free(&lines);
        detail_lines(v, inner - 1, &lines);
    }
    v->body_rows = rows;
    strvec_t body = {0};
    if (overflows) ui_scroll_view(&lines, rows, &v->scroll, inner, &body);
    else {
        v->scroll = 0;
        for (size_t i = 0; i < lines.n; i++) strvec_push(&body, lines.v[i]);
        while ((int)body.n < rows) strvec_push(&body, "");
    }
    bool draft = drafting(v);
    int shown = shown_choice(v, draft);
    strvec_push_own(out, ui_box_top(width, v->title));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    for (size_t i = 0; i < v->choices.n; i++) {
        const choice_t *ch = &v->choices.v[i];
        const char *label = draft && !v->strict && ch->answer == ANS_DENY ? DENY_AND_SEND_LABEL : ch->label;
        char *row;
        if ((int)i != shown) {
            char *t = xasprintf("  %s", label);
            row = tui_truncate_to_width(t, inner, NULL);
            free(t);
        } else {
            char *t = xasprintf("%s %s", tui_sym("nav.cursor"), label);
            char *tr = tui_truncate_to_width(t, inner, NULL);
            char *col = S(ch->answer == ANS_DENY ? TUI_TC_ERROR : TUI_TC_ACCENT, tr);
            row = tui_bold(col);
            free(t);
            free(tr);
            free(col);
        }
        strvec_push_own(out, ui_box_row(row, width));
        free(row);
    }
    strvec_push_own(out, ui_box_divider(width));
    char *hint = footer_hint(v, overflows, draft), *dim = S(TUI_TC_DIM, hint);
    strvec_push_own(out, ui_box_row(dim, width));
    free(hint);
    free(dim);
    strvec_push_own(out, ui_box_bottom(width));
    /* the composer beneath the dialog takes the typing: its cursor stays visible */
    tui_component_t *ed = &v->u->editor->base;
    ed->focused = true;
    ed->vt->render(ed, width, out);
    strvec_free(&lines);
    strvec_free(&body);
}

static void request(approval_view_t *v) { tui_request_render(v->u->tui); }

/* answer the request (UI thread) and close the dialog; `v` is freed */
static void finish(approval_view_t *v, int answer) {
    if (v->closed) return;
    v->closed = true;
    pthread_mutex_lock(&g_mu);
    approval_req_t *r = v->req;
    if (r && g_req == r) {
        if (answer == ANS_ONCE) r->answer = APPROVE_ONCE;
        else if (answer == ANS_SESSION) r->answer = APPROVE_SESSION;
        else if (answer >= 0) {
            r->answer = APPROVE_GRANT;
            r->grant = answer;
            r->always = v->remember_always;
        } else r->answer = APPROVE_DENY;
        r->done = true;
        g_req = NULL;
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
    ui_t *u = v->u;
    if (g_view == v) g_view = NULL;
    ui_signals_approval_resolved();
    ui_close_selector(u); /* destroys v */
    tui_set_focus(u->tui, &u->editor->base);
    tui_request_render(u->tui);
}

/* the remember toggle flips the grants' lifetime in place; every other choice answers */
static void take(approval_view_t *v, int answer) {
    if (answer != ANS_REMEMBER) {
        finish(v, answer);
        return;
    }
    v->remember_always = !v->remember_always;
    build_choices(v);
    request(v);
}

static bool armed(const approval_view_t *v) { return mono_ms() >= v->armed_at; }

/* choose: the remember toggle and Deny answer at once, approvals only once armed */
static void choose(approval_view_t *v, int answer) {
    if (answer == ANS_REMEMBER || answer == ANS_DENY || armed(v)) take(v, answer);
}

/* the messages queued as steering from `before` on deny the call and are delivered first */
static void deny_with_steering(approval_view_t *v, size_t before, size_t after) {
    agent_t *ag = v->u->app->agent;
    agent_prioritize_steering(ag, before);
    pthread_mutex_lock(&g_mu);
    g_ndenying = 0;
    for (size_t i = 0; i < after - before && g_ndenying < ARRAY_LEN(g_denying); i++)
        g_denying[g_ndenying++] = agent_steering_at(ag, i);
    pthread_mutex_unlock(&g_mu);
    finish(v, ANS_DENY);
}

/* a key for the composer: a message it queues as steering denies the call */
static void edit_draft(approval_view_t *v, const tui_key_t *k) {
    agent_t *ag = v->u->app->agent;
    size_t before = agent_steering_count(ag);
    tui_editor_handle_key(v->u->editor, k);
    size_t after = agent_steering_count(ag);
    request(v);
    if (after > before) deny_with_steering(v, before, after);
    else v->steered = after;
}

static bool is_button(int answer) { return answer == ANS_ONCE || answer == ANS_DENY; }

/* The place of choice `i` in the order the arrows follow: natively the rows of the list, then the Approve button, then Deny,
 * else as listed. */
static int order_of(const approval_view_t *v, int i) {
    int n = (int)v->choices.n, at = 0, answer = v->choices.v[i].answer;
    if (!tui_native_rendering()) return i;
    if (answer == ANS_DENY) return n - 1;
    if (answer == ANS_ONCE) return n - 2;
    for (int k = 0; k < i; k++) at += !is_button(v->choices.v[k].answer);
    return at;
}

static void move_choice(approval_view_t *v, int delta) {
    int n = (int)v->choices.n, to = ((order_of(v, v->choice) + delta) % n + n) % n;
    for (int i = 0; i < n; i++)
        if (order_of(v, i) == to) {
            v->choice = i;
            break;
        }
    v->navigated = true;
    request(v);
}

static void select_answer(approval_view_t *v, int answer) {
    for (size_t i = 0; i < v->choices.n; i++)
        if (v->choices.v[i].answer == answer) v->choice = (int)i;
}

static void toggle_full(approval_view_t *v) {
    if (!v->has_full) return;
    v->expanded = !v->expanded;
    v->scroll = 0;
    request(v);
}

static bool approval_key(tui_component_t *c, const tui_key_t *k) {
    approval_view_t *v = (approval_view_t *)c;
    if (v->closed) return true;
    if (tui_kb(k, "app.approval.approve")) {
        if (armed(v)) finish(v, ANS_ONCE);
        return true;
    }
    if (v->has_full && tui_kb(k, "app.tools.expand")) {
        toggle_full(v);
        return true;
    }
    bool draft = drafting(v);
    /* the composer's clear key (Ctrl+C, also a cancel key) clears a draft before it denies */
    if (draft && tui_kb(k, "app.clear")) {
        tui_editor_set_text(v->u->editor, "");
        ui_attach_clear(v->u);
        request(v);
        return true;
    }
    if (tui_kb(k, "tui.select.cancel")) {
        finish(v, ANS_DENY);
        return true;
    }
    if (draft) {
        /* select up/down still reach the choices: a draft must not trap the highlight on Deny (strict keeps the
         * arrows as the draft's) */
        if (!v->strict) {
            int step = tui_kb(k, "tui.select.up") ? -1 : tui_kb(k, "tui.select.down") ? 1 : 0;
            if (step) {
                move_choice(v, step);
                return true;
            }
        }
        bool submit = tui_kb(k, "tui.input.submit");
        /* a navigated highlight off Deny confirms that choice; on Deny, Enter steers with the draft */
        int answer = v->choices.v[shown_choice(v, true)].answer;
        if (submit && !v->strict && answer != ANS_DENY) {
            choose(v, answer);
            return true;
        }
        /* strict: Enter never sends the draft, which would deny this call */
        if (!(v->strict && submit)) edit_draft(v, k);
        return true;
    }
    int page = MAX(1, v->body_rows - 1);
    if (v->strict && (tui_kb(k, "tui.select.confirm") || tui_kb(k, "tui.input.submit"))) return true;
    if (!v->strict && tui_kb(k, "tui.select.up")) move_choice(v, -1);
    else if (!v->strict && tui_kb(k, "tui.select.down")) move_choice(v, 1);
    else if (tui_kb(k, "tui.select.pageUp")) {
        v->scroll = MAX(0, v->scroll - page);
        v->scrolls++, v->scroll_by = "page-up";
        request(v);
    } else if (tui_kb(k, "tui.select.pageDown")) {
        v->scroll += page;
        v->scrolls++, v->scroll_by = "page-down";
        request(v);
    } else if (tui_native_rendering() && !v->strict && is_button(v->choices.v[v->choice].answer) &&
               (tui_key_matches(k, "left") || tui_key_matches(k, "right"))) { /* between the two buttons, Approve on the right */
        select_answer(v, tui_key_matches(k, "left") ? ANS_DENY : ANS_ONCE);
        v->navigated = true;
        request(v);
    } else if (tui_kb(k, "tui.select.confirm")) {
        if (armed(v)) take(v, v->choices.v[v->choice].answer);
    } else if (!tui_kb(k, "tui.input.submit")) { /* Enter never reaches an empty composer */
        edit_draft(v, k);
    }
    return true;
}

/* ---------- the dialog in a Tern terminal (panels/approval-dialog.tsx) ---------- */

/* a compound command's segment: `  \xe2\x9c\x93 cmd (allowed: ...)`, `  ? cmd (requires approval)`; as spans, NULL: another line */
static json_t *segment_spans(const char *line) {
    static const char MET[] = "\xe2\x9c\x93";
    size_t pad = strspn(line, " \t");
    const char *mark = line + pad;
    bool met = str_starts(mark, MET);
    if (!met && *mark != '?') return NULL;
    const char *rest = mark + (met ? sizeof MET - 1 : 1);
    if (*rest != ' ') return NULL;
    rest++;
    json_t *spans = json_arr();
    if (pad) {
        char *lead = xstrndup(line, pad);
        msg_span(spans, lead, NULL);
        free(lead);
    }
    msg_span(spans, met ? MET : "?", met ? "success" : "warning");
    msg_span(spans, " ", NULL);
    if (met) return msg_span(spans, rest, "dim");
    const char *why = NULL;
    for (const char *p = rest; (p = strstr(p, " (")); p++) why = p;
    if (!why || why == rest) return msg_span(spans, rest, "accent strong");
    char *cmd = xstrndup(rest, (size_t)(why - rest));
    msg_span(spans, cmd, "accent strong");
    free(cmd);
    return msg_span(spans, why, "warning");
}

/* a line of the call: a leading `Label:` of up to 31 characters is dim */
static json_t *code_spans(const char *line) {
    json_t *spans = segment_spans(line);
    if (spans) return spans;
    size_t n = 0;
    if (isalpha((unsigned char)*line))
        for (n = 1; n <= 30 && (isalnum((unsigned char)line[n]) || line[n] == '_' || line[n] == ' ' || line[n] == '-');) n++;
    if (!n || line[n] != ':' || (line[n + 1] && !isspace((unsigned char)line[n + 1]))) return msg_span(NULL, line, NULL);
    char *label = xstrndup(line, n + 1);
    spans = msg_span(NULL, label, "dim");
    free(label);
    return line[n + 1] ? msg_span(spans, line + n + 1, NULL) : spans;
}

static bool same_lines(const strvec_t *a, const strvec_t *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->v[i], b->v[i])) return false;
    return true;
}

static tui_node_t *details_box(approval_view_t *v, tui_node_t *term) {
    tui_node_t *list = msg_node(term, "list", "details-scroll", "omp.approval.code"), *col = msg_node(list, "col", "details", "omp.approval.details");
    json_t *max = json_obj();
    json_set_int(max, "lines", DETAIL_ROWS);
    tui_node_set(list, "max", max);
    if (v->scrolls) tui_node_set_scroll(col, (tui_scroll_req_t){v->scroll_by, v->scrolls});
    return col;
}

/* the call as a small terminal: its icon and name, where it comes from as comments, and the command or its details */
static void call_node(approval_view_t *v, tui_node_t *parent) {
    static const char TOOL_TITLE[] = "Allow tool: ";
    const char *tool = str_starts(v->title, TOOL_TITLE) ? v->title + sizeof TOOL_TITLE - 1 : NULL;
    tui_node_t *term = msg_node(parent, "col", "term", "omp.approval.term"), *bar = msg_node(term, "row", "bar", "omp.approval.bar");
    tui_node_set_str(bar, "align", "center");
    tui_node_set_str(bar, "gap", "sm");
    if (tool) { /* `tool.webSearch` of web_search */
        sb_t name = SB_INIT;
        sb_append(&name, "tool.");
        for (const char *p = tool; *p; p++) {
            if (*p == '_' && (isalnum((unsigned char)p[1]) || p[1] == '_')) sb_putc(&name, (char)toupper((unsigned char)*++p));
            else sb_putc(&name, *p);
        }
        msg_icon(bar, "icon", "omp.approval.icon", sb_cstr(&name));
        sb_free(&name);
    }
    tui_node_t *title = msg_text(bar, "title", "omp.approval.title", tool ? tool : v->title);
    tui_node_set_int(title, "grow", 1);
    tui_node_set_str(title, "truncate", "end");
    if (!v->shell && v->has_full && !same_lines(&v->full, &v->summary)) {
        const char *key = dock_key("app.tools.expand", "ctrl+o");
        char *tip = dock_tooltip(v->expanded ? "Summarize this call" : "Show every detail of this call", key);
        ov_button(bar, "expand", v->expanded ? "Show less" : "Show all", &(ov_button_t){.title = tip, .keycap = key});
        free(tip);
    }
    size_t notes = 0;
    sb_t b = SB_INIT;
    for (; notes < v->summary.n; notes++) {
        const char *line = v->summary.v[notes];
        if (!str_starts(line, "Origin: ") && !str_starts(line, "Reason: ")) break;
        sb_appendf(&b, "%s# %s", notes ? "\n" : "", line);
    }
    if (notes) tui_node_set_str(msg_text(term, "notes", "omp.approval.notes", sb_cstr(&b)), "wrap", "word");
    sb_free(&b);

    char key[24];
    if (v->shell) {
        tui_node_t *col = details_box(v, term), *cmd = msg_node(col, "row", "cmd", "omp.approval.cmd");
        tui_node_set_str(cmd, "align", "start");
        tui_node_set_str(cmd, "gap", "sm");
        msg_text(cmd, "ps1", "omp.approval.ps1", "$");
        tui_node_t *shell = msg_text(cmd, "shell", "omp.approval.shell", v->shell);
        tui_node_set_str(shell, "wrap", "word");
        tui_node_set_int(shell, "grow", 1);
        const strvec_t *from = v->has_full ? &v->full : &v->summary;
        for (size_t i = 0, n = 0; i < from->n; i++) {
            json_t *spans = segment_spans(from->v[i]);
            if (!spans) continue;
            snprintf(key, sizeof key, "segment%zu", n++);
            tui_node_set_str(msg_spans(col, key, "omp.approval.segment", spans), "wrap", "word");
        }
        return;
    }
    const strvec_t *from = v->expanded && v->has_full ? &v->full : &v->summary;
    if (from->n <= notes) return;
    tui_node_t *col = details_box(v, term);
    for (size_t i = notes; i < from->n; i++) {
        snprintf(key, sizeof key, "%zu", i - notes);
        tui_node_set_str(msg_spans(col, key, NULL, code_spans(from->v[i])), "wrap", "word");
    }
}

static const char *choice_id(int answer) { return answer == ANS_REMEMBER ? "remember" : answer == ANS_SESSION ? "session" : answer == 0 ? "grant0" : "grant1"; }

static bool approval_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    approval_view_t *v = ud;
    int answer = ANS_DENY;
    if (v->closed || hook_card_focus(v->u, ev)) return true;
    if (ev->type == TUI_EV_ACTION && str_eq(ev->act, "expand")) {
        ui_focus_editor_area(v->u); /* back to the dialog, should the composer have the keys */
        toggle_full(v);
        return true;
    }
    if (ev->type == TUI_EV_ACTION && str_eq(ev->act, "approve")) answer = ANS_ONCE;
    else if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        size_t i = 0;
        while (i < v->choices.n && (is_button(v->choices.v[i].answer) || !str_eq(ev->item, choice_id(v->choices.v[i].answer)))) i++;
        if (i == v->choices.n) return true;
        answer = v->choices.v[i].answer;
    } else if (ev->type != TUI_EV_ACTION || !str_eq(ev->act, "deny")) return false;
    ui_focus_editor_area(v->u);
    choose(v, answer);
    return true;
}

/* a message the composer sent by itself, while it had the keys */
static void check_steered(void *ud) {
    approval_view_t *v = g_view;
    size_t now = v && v == ud && !v->closed ? agent_steering_count(v->u->app->agent) : 0;
    if (v && v == ud && now > v->steered) deny_with_steering(v, v->steered, now);
}

static tui_node_t *approval_describe(tui_component_t *c) {
    approval_view_t *v = (approval_view_t *)c;
    if (!tui_native_rendering() || v->closed) return NULL;
    size_t queued = agent_steering_count(v->u->app->agent);
    if (queued > v->steered) tui_post(v->u->tui, check_steered, v);
    else v->steered = queued;
    tui_node_t *root = msg_node(NULL, "col", NULL, "omp.approval");
    tui_node_set_str(root, "gap", "md");
    ov_handle(root, c, approval_event);
    call_node(v, root);

    bool draft = drafting(v);
    int current = v->choices.v[shown_choice(v, draft)].answer;
    if (v->choices.n > 2) {
        tui_node_t *list = msg_node(root, "list", "choices", "omp.approval.choices");
        if (!is_button(current)) tui_node_set_str(list, "selected", choice_id(current));
        for (size_t i = 0; i < v->choices.n; i++) {
            const choice_t *ch = &v->choices.v[i];
            if (is_button(ch->answer)) continue;
            json_t *label;
            if (ch->answer == ANS_REMEMBER) {
                char *mark = xasprintf("%s ", tui_sym(v->remember_always ? "checkbox.checked" : "checkbox.unchecked"));
                label = msg_span(msg_span(NULL, mark, v->remember_always ? "accent" : "dim"), "Remember across sessions", NULL);
                free(mark);
            } else label = msg_span(NULL, ch->label, NULL);
            tui_node_set(msg_node(list, "item", choice_id(ch->answer), "omp.approval.choice"), "label", label);
        }
    }

    tui_node_t *actions = msg_node(root, "row", "actions", "omp.actions");
    tui_node_set_str(actions, "align", "center");
    tui_node_set_str(actions, "gap", "sm");
    tui_node_set_str(msg_text(actions, "hint", "omp.approval.hint", draft && !v->navigated && !v->strict ? "Enter denies and sends your message" : ""),
                     "truncate", "end");
    tui_node_set_int(msg_node(actions, "spacer", NULL, NULL), "grow", 1);
    const char *deny = dock_key("tui.select.cancel", "escape"), *approve = dock_key("app.approval.approve", "ctrl+enter");
    char *deny_tip = dock_tooltip("Deny this call", deny), *approve_tip = dock_tooltip("Approve this call", approve);
    ov_button(actions, "deny", "Deny", &(ov_button_t){.title = deny_tip, .tone = current == ANS_DENY ? "error" : NULL, .keycap = deny});
    ov_button(actions, "approve", v->ngrants ? "Approve Once" : "Approve",
              &(ov_button_t){.title = approve_tip, .tone = current == ANS_ONCE ? "accent" : NULL, .keycap = approve});
    free(deny_tip), free(approve_tip);
    return root;
}

static void approval_destroy(tui_component_t *c) {
    approval_view_t *v = (approval_view_t *)c;
    if (v->hold) ui_signals_release_blocked(v->hold);
    v->hold = 0;
    if (g_view == v) g_view = NULL;
    if (!v->closed) { /* closed from outside (another selector replaced it): the call is denied */
        pthread_mutex_lock(&g_mu);
        if (v->req && g_req == v->req) {
            v->req->answer = APPROVE_DENY;
            v->req->done = true;
            g_req = NULL;
            pthread_cond_broadcast(&g_cv);
        }
        pthread_mutex_unlock(&g_mu);
    }
    v->u->editor->base.focused = false;
    free(v->title);
    free(v->shell);
    strvec_free(&v->summary);
    strvec_free(&v->full);
    free(v->session_label);
    for (size_t i = 0; i < v->ngrants; i++) {
        free(v->grant_label[i]);
        free(v->grant_always[i]);
    }
    for (size_t i = 0; i < v->choices.n; i++) free(v->choices.v[i].label);
    vec_free(&v->choices);
    free(v);
}

static const tui_component_vt APPROVAL_VT = {"approval-dialog", approval_render, approval_key, NULL, approval_destroy};

/* UI thread: mount the dialog for the current request */
static void show_request(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&g_mu);
    approval_req_t *r = g_req;
    if (!r || g_closed) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    approval_view_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &APPROVAL_VT);
    v->base.describe = approval_describe;
    v->u = u;
    v->req = r;
    const approval_prompt_t *p = r->prompt;
    strvec_t lines = {0};
    display_lines(p->compact, &lines);
    v->title = xstrdup(lines.n ? lines.v[0] : "");
    prompt_details(&lines, &v->summary);
    strvec_free(&lines);
    if (p->full) {
        strvec_t fl = {0};
        display_lines(p->full, &fl);
        prompt_details(&fl, &v->full);
        strvec_free(&fl);
        v->has_full = true;
    }
    if (p->shell) v->shell = tui_replace_tabs(p->shell);
    if (p->session) v->session_label = xstrdup(p->session);
    for (size_t i = 0; i < p->ngrants && i < 2; i++) {
        v->grant_label[i] = xstrdup(p->grants[i].label);
        v->grant_always[i] = xstrdup(p->grants[i].always_label);
        v->ngrants++;
    }
    char *id = r->tool_call_id ? xstrdup(r->tool_call_id) : NULL, *tool = xstrdup(r->tool_name ? r->tool_name : ""),
         *status = r->status ? xstrdup(r->status) : NULL, *compact = xstrdup(p->compact ? p->compact : "");
    pthread_mutex_unlock(&g_mu);
    build_choices(v);
    for (size_t i = 0; i < v->choices.n; i++)
        if (v->choices.v[i].answer == ANS_ONCE) v->choice = (int)i;
    v->armed_at = mono_ms() + APPROVE_ARM_MS;
    v->strict = str_eq(settings_str("tools.approvalKeys", "default"), "strict");
    v->steered = agent_steering_count(u->app->agent);
    g_view = v;
    v->base.box = "approval";
    ui_show_selector(u, &v->base, &v->base);
    v->hold = ui_signals_hold_blocked("permission", compact);
    ui_signals_approval_requested(id, tool, status);
    free(compact);
    free(id);
    free(tool);
    free(status);
}

/* UI thread: the run was aborted while the dialog waited */
static void cancel_request(void *ud) {
    approval_req_t *r = ud;
    pthread_mutex_lock(&g_mu);
    bool current = g_req == r;
    pthread_mutex_unlock(&g_mu);
    if (!current) return;
    if (g_view && g_view->req == r) finish(g_view, ANS_DENY);
    else {
        pthread_mutex_lock(&g_mu);
        if (g_req == r) {
            r->answer = APPROVE_DENY;
            r->done = true;
            g_req = NULL;
            pthread_cond_broadcast(&g_cv);
        }
        pthread_mutex_unlock(&g_mu);
    }
}

static bool denied_by_steer(agent_t *ag) {
    for (size_t i = 0; i < g_ndenying; i++)
        if (g_denying[i] && agent_steering_has(ag, g_denying[i])) return true;
    g_ndenying = 0;
    return false;
}

/* tool thread: requestApproval through the dialog */
static int ui_approve(void *ud, const char *tool_call_id, const char *parent_call_id, const char *tool_name,
                      const char *status, const approval_prompt_t *prompt, int *grant, bool *always,
                      volatile sig_atomic_t *cancel) {
    ui_t *u = ud;
    pthread_mutex_lock(&g_serial);
    pthread_mutex_lock(&g_mu);
    /* a message that denied an earlier call in this batch also denies the approvals queued behind it */
    if (g_closed || denied_by_steer(u->app->agent)) {
        pthread_mutex_unlock(&g_mu);
        pthread_mutex_unlock(&g_serial);
        return APPROVE_DENY;
    }
    approval_req_t r = {tool_call_id, tool_name, status, prompt, false, APPROVE_DENY, 0, false, false};
    g_req = &r;
    pthread_mutex_unlock(&g_mu);
    tui_post(u->tui, show_request, u);
    pthread_mutex_lock(&g_mu);
    while (!r.done) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
        if (!r.done && cancel && *cancel && !r.cancel_posted) {
            r.cancel_posted = true;
            pthread_mutex_unlock(&g_mu);
            tui_post(u->tui, cancel_request, &r);
            pthread_mutex_lock(&g_mu);
        }
    }
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_serial);
    *grant = r.grant;
    *always = r.always;
    return r.answer;
}

void ui_approval_install(ui_t *u) {
    pthread_mutex_lock(&g_mu);
    g_closed = false;
    pthread_mutex_unlock(&g_mu);
    u->app->env->ui.approve = ui_approve;
}

void ui_approval_shutdown(ui_t *u) {
    pthread_mutex_lock(&g_mu);
    g_closed = true;
    if (g_req) {
        g_req->answer = APPROVE_DENY;
        g_req->done = true;
        g_req = NULL;
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
    if (u && u->app && u->app->env) u->app->env->ui.approve = NULL;
}
