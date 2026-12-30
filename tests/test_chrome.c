/* test_chrome.c - screen chrome regression checks against captured omp output.
 *
 * The fixtures under tests/fixtures/chrome/ are `tmux capture-pane -e` captures of omp v19.4.0
 * (tests/tui/compare.sh with its work dir at $TMPDIR/cmp/work, 120 columns, titanium theme, truecolor, unicode
 * glyphs, mock model "Mock One" with a 100K window). Each test renders the same rows through omc's welcome,
 * working/idle row, editor top gap and band composer, then compares cell by cell: glyph,
 * foreground, background and attributes. The wordmark rows only compare the logo cells (omc
 * draws `omc` and its own version where omp draws `omp v19.4.0`). */
#include "coding/app.h"
#include "coding/reqtrace.h"
#include "config/settings.h"
#include "core/fs.h"
#include "session/session.h"
#include "tui/color.h"
#include "tui/symbols.h"
#include "tui/termcaps.h"
#include "ui/dock/dock.h"
#include "ui/messages/messages.h"
#include "ui/ui.h"

#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
            fprintf(stderr, __VA_ARGS__);                                      \
            fputc('\n', stderr);                                               \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* ---------- SGR cell model ---------- */

typedef struct {
    char ch[16];
    char fg[24], bg[24];
    int attr; /* 1 bold 2 dim 4 italic 8 underline 16 inverse */
} cell_t;

typedef VEC(cell_t) cells_t;

static void apply_sgr(const char *params, cell_t *st) {
    int v[32], n = 0;
    const char *p = params;
    while (*p && n < 32) {
        v[n++] = atoi(p);
        while (*p && *p != ';' && *p != ':') p++;
        if (*p) p++;
    }
    if (!n) v[n++] = 0;
    for (int i = 0; i < n; i++) {
        int c = v[i];
        if (c == 0) st->fg[0] = st->bg[0] = 0, st->attr = 0;
        else if (c == 1) st->attr |= 1;
        else if (c == 2) st->attr |= 2;
        else if (c == 3) st->attr |= 4;
        else if (c == 4) st->attr |= 8;
        else if (c == 7) st->attr |= 16;
        else if (c == 22) st->attr &= ~3;
        else if (c == 23) st->attr &= ~4;
        else if (c == 24) st->attr &= ~8;
        else if (c == 27) st->attr &= ~16;
        else if (c == 39) st->fg[0] = 0;
        else if (c == 49) st->bg[0] = 0;
        else if ((c == 38 || c == 48) && i + 1 < n) {
            char *dst = c == 38 ? st->fg : st->bg;
            if (v[i + 1] == 2 && i + 4 < n) snprintf(dst, 24, "%d,%d,%d", v[i + 2], v[i + 3], v[i + 4]), i += 4;
            else if (v[i + 1] == 5 && i + 2 < n) snprintf(dst, 24, "p%d", v[i + 2]), i += 2;
        } else if ((c >= 30 && c <= 37) || (c >= 90 && c <= 97)) snprintf(st->fg, 24, "b%d", c);
        else if ((c >= 40 && c <= 47) || (c >= 100 && c <= 107)) snprintf(st->bg, 24, "b%d", c);
    }
}

static void to_cells(const char *s, cells_t *out) {
    cell_t st = {0};
    size_t len = strlen(s), i = 0;
    while (i < len) {
        if (s[i] == 0x1b) {
            if (s[i + 1] == '[') {
                size_t j = i + 2;
                while (j < len && !(s[j] >= 0x40 && s[j] <= 0x7e)) j++;
                if (j < len && s[j] == 'm') {
                    char *params = xstrndup(s + i + 2, j - i - 2);
                    apply_sgr(params, &st);
                    free(params);
                }
                i = j + 1;
            } else { /* OSC / APC: skip to BEL or ST */
                size_t j = i + 2;
                while (j < len && s[j] != 0x07 && !(s[j] == 0x1b && s[j + 1] == '\\')) j++;
                i = j < len && s[j] == 0x07 ? j + 1 : j + 2;
            }
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        int w = tui_cp_width(cp);
        if (w == 0 && out->n) { /* combining / variation selector: joins the previous cell */
            cell_t *prev = &out->v[out->n - 1];
            size_t pl = strlen(prev->ch);
            if (pl + (size_t)k < sizeof prev->ch) memcpy(prev->ch + pl, s + i, (size_t)k), prev->ch[pl + k] = 0;
        } else if (w > 0) {
            cell_t c = st;
            memcpy(c.ch, s + i, (size_t)k);
            c.ch[k] = 0;
            vec_push(out, c);
            for (int x = 1; x < w; x++) {
                cell_t pad = st;
                strcpy(pad.ch, "");
                vec_push(out, pad);
            }
        }
        i += (size_t)k;
    }
    /* trailing blanks with no background are not drawn */
    while (out->n && !strcmp(out->v[out->n - 1].ch, " ") && !out->v[out->n - 1].bg[0] && !(out->v[out->n - 1].attr & 24)) out->n--;
}

static bool cell_eq(const cell_t *a, const cell_t *b) {
    if (strcmp(a->ch, b->ch)) return false;
    if (strcmp(a->bg, b->bg) || (a->attr & 24) != (b->attr & 24)) return false;
    if (!strcmp(a->ch, " ") || !a->ch[0]) return true; /* a blank's foreground is invisible */
    return !strcmp(a->fg, b->fg) && a->attr == b->attr;
}

/* compare row `got` against `want`, the first `limit` cells (-1 = all) */
static void compare_row(const char *name, int row, const char *want, const char *got, int limit) {
    cells_t a = {0}, b = {0};
    to_cells(want, &a);
    to_cells(got, &b);
    size_t na = limit >= 0 ? MIN(a.n, (size_t)limit) : a.n, nb = limit >= 0 ? MIN(b.n, (size_t)limit) : b.n;
    if (limit >= 0) { /* a cut row may end inside trailing blanks on one side: pad with blanks */
        cell_t blank = {.ch = " "};
        while (a.n < (size_t)limit && na < nb) {
            vec_push(&a, blank);
            na++;
        }
        while (b.n < (size_t)limit && nb < na) {
            vec_push(&b, blank);
            nb++;
        }
    }
    if (na != nb) {
        char *pw = tui_strip_ansi(want), *pg = tui_strip_ansi(got);
        CHECK(false, "%s row %d: %zu cells, want %zu\n  want |%s|\n  got  |%s|", name, row, nb, na, pw, pg);
        free(pw), free(pg);
    } else {
        for (size_t i = 0; i < na; i++) {
            if (!cell_eq(&a.v[i], &b.v[i])) {
                char *pg = tui_strip_ansi(got);
                CHECK(false, "%s row %d col %zu: '%s' fg=%s bg=%s attr=%d, want '%s' fg=%s bg=%s attr=%d\n  got |%s|", name, row, i,
                      b.v[i].ch, b.v[i].fg, b.v[i].bg, b.v[i].attr, a.v[i].ch, a.v[i].fg, a.v[i].bg, a.v[i].attr, pg);
                free(pg);
                break;
            }
        }
    }
    vec_free(&a);
    vec_free(&b);
}

static void load_fixture(const char *name, strvec_t *lines) {
    char *path = xasprintf("tests/fixtures/chrome/%s", name);
    char *d = fs_read(path, NULL);
    if (!d) {
        fprintf(stderr, "missing fixture %s\n", path);
        exit(1);
    }
    for (char *p = d, *nl; *p; p = nl + 1) {
        nl = strchr(p, '\n');
        if (!nl) {
            strvec_push(lines, p);
            break;
        }
        strvec_push_own(lines, xstrndup(p, (size_t)(nl - p)));
    }
    while (lines->n && !*lines->v[lines->n - 1]) free(lines->v[--lines->n]); /* tmux's blank screen rows */
    free(d);
    free(path);
}

static void strip_marker(strvec_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        char *r = str_replace(v->v[i], TUI_CURSOR_MARKER, "");
        free(v->v[i]);
        v->v[i] = r;
    }
}

/* ---------- fixture world ---------- */

static ai_model_t g_model;

static ui_t *make_ui(const char *cwd) {
    app_t *a = xcalloc(1, sizeof *a);
    a->agent = agent_new();
    a->session = session_in_memory(cwd);
    a->cwd = xstrdup(cwd);
    g_model.provider = "mock";
    g_model.id = "mock-1";
    g_model.name = "Mock One";
    g_model.context_window = 100000;
    a->model = &g_model;
    a->thinking = EFFORT_MEDIUM;
    ui_t *u = xcalloc(1, sizeof *u);
    g_ui = u;
    u->app = a;
    int pfd[2];
    if (pipe(pfd) != 0) exit(1);
    u->tui = tui_new(tui_term_new(-1, pfd[1]));
    u->editor = tui_editor_new();
    ui_chrome_setup(u);
    tui_set_focus(u->tui, &u->editor->base);
    return u;
}

/* header + working/idle row + gap + composer, as run_interactive_mode lays them out */
static void render_screen(ui_t *u, tui_component_t *welcome, int width, strvec_t *out) {
    if (welcome) {
        strvec_push(out, "");
        tui_component_render(welcome, width, out);
        strvec_push(out, "");
    }
    tui_component_t *row = ui_status_row_new(u);
    tui_component_t *gap = ui_editor_gap_new(u);
    tui_component_render(row, width, out);
    tui_component_render(gap, width, out);
    tui_component_render(&u->editor->base, width, out);
    strip_marker(out);
    tui_component_destroy(row);
    tui_component_destroy(gap);
}

static void test_band_welcome(ui_t *u) {
    strvec_t want = {0}, got = {0};
    load_fixture("band120.omp.ansi", &want);
    tui_component_t *w = ui_welcome_new();
    ui_welcome_set_tip(w, "Use /tan to fork the current conversation into a background agent");
    /* a fresh session: system prompt + tools estimated at 4.1 chars/token; omp's default request shows 10% (40000 chars
     * land the label where omp's does; omc's own request is smaller: it leaves out the browser, commit, dsm, peers
     * and in-process builtins it doesn't implement) */
    char *sys = xmalloc(40001);
    memset(sys, 'x', 40000);
    sys[40000] = 0;
    agent_set_system_prompt(u->app->agent, sys);
    free(sys);
    render_screen(u, w, 120, &got);
    CHECK(got.n == want.n, "band120: %zu rows, want %zu", got.n, want.n);
    for (size_t i = 0; i < MIN(got.n, want.n); i++)
        compare_row("band120", (int)i, want.v[i], got.v[i], i >= 2 && i <= 5 ? 56 /* logo, not the wordmark */ : -1);
    /* the wordmark keeps omp's half-block style and bold text color */
    CHECK(strstr(got.v[2], "\x1b[1m") && strstr(got.v[2], "\xe2\x96\x84\xe2\x96\x80\xe2\x96\x80\xe2\x96\x84"), "wordmark row");
    tui_component_destroy(w);
    strvec_free(&want);
    strvec_free(&got);
}

static void test_titled(ui_t *u) {
    strvec_t want = {0}, got = {0};
    load_fixture("titled120.omp.ansi", &want);
    free(u->app->session->title);
    u->app->session->title = xstrdup("\xf0\x9f\xa7\xaa PARK: Fix flaky park tests");
    json_push(u->app->agent->messages,
              json_parse_str("{\"role\":\"assistant\",\"stopReason\":\"stop\",\"timestamp\":2,\"content\":[],"
                             "\"usage\":{\"input\":100,\"output\":20,\"cacheRead\":0,\"cacheWrite\":0}}"));
    json_push(u->app->agent->messages, json_parse_str("{\"role\":\"user\",\"content\":\"x\"}"));
    render_screen(u, NULL, 120, &got);
    CHECK(got.n == want.n, "titled120: %zu rows, want %zu", got.n, want.n);
    for (size_t i = 0; i < MIN(got.n, want.n); i++) compare_row("titled120", (int)i, want.v[i], got.v[i], -1);
    strvec_free(&want);
    strvec_free(&got);
}

static void test_pieces(void) {
    char *k = tui_key_hint("shift+tab");
    CHECK(str_eq(k, "\xe2\x87\xa7\xe2\x87\xa5"), "shift+tab hint: %s", k);
    free(k);
    /* a link click happens in the terminal: Cmd in a Mac terminal even when omc runs elsewhere (omc extension) */
    unsetenv("LC_TERMINAL");
    setenv("TERM_PROGRAM", "Monad", 1);
    char *mac = ui_key_hint_terminal("super"), *sup = tui_key_hint("super");
    CHECK(ui_terminal_is_mac() && !str_eq(mac, sup), "Mac terminal click: %s (platform super: %s)", mac, sup);
    free(mac);
    setenv("TERM_PROGRAM", "xterm", 1);
    mac = ui_key_hint_terminal("super");
    CHECK(!ui_terminal_is_mac() && str_eq(mac, sup), "other terminal click: %s", mac);
    free(mac);
    free(sup);
    unsetenv("TERM_PROGRAM");
    k = ui_double_tap_hint("left");
    CHECK(str_eq(k, "\xe2\x86\x90\xe2\x86\x90"), "double tap: %s", k);
    free(k);
    /* a theme's symbols.overrides reach key hints; a blanked key draws nothing and keeps no joiner (omp e37f7d55fe,
     * 6ab7619c87, 7bcde47caf, 6e040cec4f) */
    {
        json_t *ov = json_parse_str("{\"key.esc\":\"ESC!\",\"key.left\":\"\",\"key.shift\":\"\",\"nope\":\"x\"}");
        tui_sym_set_overrides(ov);
        json_free(ov);
        k = tui_key_hint("escape");
        CHECK(str_eq(k, "ESC!"), "overridden esc: %s", k);
        free(k);
        k = tui_key_hint("alt+left");
        CHECK(str_eq(k, ""), "blanked base key: %s", k);
        free(k);
        k = ui_double_tap_hint("left");
        CHECK(str_eq(k, ""), "blanked double tap: %s", k);
        free(k);
        k = tui_key_hint("shift+tab");
        CHECK(str_eq(k, "\xe2\x87\xa5"), "blanked modifier: %s", k);
        free(k);
        CHECK(str_eq(tui_sym("nope"), ""), "unknown override key ignored");
        tui_sym_set_overrides(NULL);
        k = tui_key_hint("escape");
        CHECK(!str_eq(k, "ESC!"), "overrides cleared: %s", k);
        free(k);
    }
    /* session accent: same hue as omp for the same title on titanium */
    uint32_t acc = tui_session_accent("\xf0\x9f\xa7\xaa PARK: Fix flaky park tests", tui_theme());
    CHECK(acc == 0xff9400, "accent %06x", acc);
    /* tip wrapping keeps `Tip:` with the body and drops trailing blanks */
    strvec_t tl = {0};
    ui_welcome_tip_lines("Press {key:shift+tab} to cycle through reasoning effort levels", 72, 0, &tl);
    CHECK(tl.n == 1, "tip lines %zu", tl.n);
    char *plain = tl.n ? tui_strip_ansi(tl.v[0]) : xstrdup("");
    CHECK(str_eq(plain, "Tip: Press \xe2\x87\xa7\xe2\x87\xa5 to cycle through reasoning effort levels"), "tip text: %s", plain);
    free(plain);
    strvec_free(&tl);
}

/* A transcript rebuild (the auto_compaction_end of a compaction, a subagent focus switch) or a superseded retry
 * destroys tool cards that are still in the repaint ticker's list. Every registry must let go of a destroyed card:
 * the user's crashes were the ticker reading a freed card's tool name (strcmp on a dangling pointer) a tick after a
 * remote compaction rebuilt the transcript. Under ASan the timer loop below reports the use-after-free if not. */
static void run_timers_for(ui_t *u, int ms) {
    int64_t end = mono_ms() + ms;
    while (mono_ms() < end) tui_run_once(u->tui, 50);
}

static void test_rebuild_drops_live_cards(ui_t *u) {
    u->chat = ui_transcript_new(false);
    /* a running generic card (an unknown tool such as `exec`: spinner + elapsed clock) and a running bash card */
    msgview_t *exec = toolcard_start(u, "call_exec", "exec", json_parse_str("{\"cmd\":\"ls\"}"));
    hmap_put(&u->tools, "call_exec", exec);
    toolcard_run_track("call_exec", exec);
    msgview_t *bash = toolcard_start(u, "call_bash", "bash", json_parse_str("{\"command\":\"sleep 9\"}"));
    vec_push(&u->synthetic_cards, bash);
    CHECK(toolcard_tracked(exec) && toolcard_tracked(bash), "running cards are tracked");
    ui_chat_rebuild(u); /* the maintenance-end rebuild */
    CHECK(!toolcard_tracked(exec) && !toolcard_tracked(bash), "rebuilt transcript: destroyed cards still tracked");
    CHECK(!hmap_get(&u->tools, "call_exec") && u->synthetic_cards.n == 0, "call-id map / synthetic cards keep a destroyed card");
    run_timers_for(u, 1300); /* the clock ticker runs once a second */
    /* a superseded retry removes its synthetic cards (add_notice "Retrying (…)") while they still tick */
    msgview_t *a = toolcard_start(u, "call_a", "exec", json_obj()), *b = toolcard_start(u, "call_b", "shell", json_obj());
    vec_push(&u->synthetic_cards, a);
    vec_push(&u->synthetic_cards, b);
    size_t before = tui_container_count(u->chat);
    add_notice(u, "warning", "Retrying (1/3) in 2s");
    CHECK(tui_container_count(u->chat) == before - 2, "retry removed %zu of 2 synthetic cards", before - tui_container_count(u->chat));
    CHECK(!toolcard_tracked(a) && !toolcard_tracked(b), "retry: removed cards still tracked");
    run_timers_for(u, 1300);
    ui_working_stop(u);
}

/* a goal card renders with the goal renderer while goal mode is off: omp's registry keeps the inactive goal tool
 * (tools/index.ts isToolAllowed) unless --tools restricts the set or a paused/complete goal record exists */
static bool goal_card_is_goal(ui_t *u) {
    msgview_t *v = toolcard_start(u, "call_goal", "goal", json_parse_str("{\"op\":\"get\"}"));
    toolcard_result(u, v, "call_goal",
                    json_parse_str("{\"content\":[{\"type\":\"text\",\"text\":\"no goal\"}],"
                                   "\"details\":{\"op\":\"get\",\"goal\":null}}"),
                    false, false);
    strvec_t out = {0};
    tui_component_render(&v->base, 120, &out);
    bool goal = false;
    for (size_t i = 0; i < out.n; i++) {
        char *plain = tui_strip_ansi(out.v[i]);
        if (strstr(plain, "Goal: check")) goal = true;
        free(plain);
    }
    strvec_free(&out);
    toolcard_forget(v);
    tui_component_destroy(&v->base);
    return goal;
}

static void test_goal_card(ui_t *u) {
    u->chat = ui_transcript_new(false);
    CHECK(!agent_find_tool(u->app->agent, "goal"), "goal tool inactive");
    CHECK(goal_card_is_goal(u), "inactive goal tool: goal card");
    strvec_t only = {0};
    strvec_push(&only, "read");
    u->app->opts.tools = &only;
    CHECK(!goal_card_is_goal(u), "--tools without goal: generic card");
    u->app->opts.tools = NULL;
    strvec_free(&only);
}

/* statusLine.segmentOptions.model (display/showProvider/maxLength), the 13-char session id and the auto-thinking
 * indicator on a resolved level (omp segments.ts modelLabel / thinkingPieces) */
static void test_model_segment(ui_t *u) {
    json_t *left = json_parse_str("[\"model\",\"session\"]");
    settings_set_global("statusLine.preset", json_str("custom"));
    settings_set_global("statusLine.leftSegments", left);
    settings_set_global("statusLine.rightSegments", json_parse_str("[]"));
    settings_set_global("statusLine.compactThinkingLevel", json_bool(false));
    struct { const char *opts, *want; } cases[] = {
        {"{}", "Mock One"},
        {"{\"model\":{\"display\":\"id\"}}", "mock-1"},
        {"{\"model\":{\"display\":\"full\"}}", "mock-1 (Mock One)"},
        {"{\"model\":{\"showProvider\":true}}", "mock/Mock One"},
        {"{\"model\":{\"showProvider\":true,\"maxLength\":7}}", "mock/M\xe2\x80\xa6"},
    };
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        settings_set_global("statusLine.segmentOptions", json_parse_str(cases[i].opts));
        char *r = ui_status_render(u, 120, "plain-left");
        char *plain = tui_strip_ansi(r ? r : "");
        CHECK(strstr(plain, cases[i].want), "model label %s: %s", cases[i].opts, plain);
        free(plain), free(r);
    }
    settings_set_global("statusLine.segmentOptions", json_parse_str("{}"));
    u->app->auto_thinking = true;
    u->app->auto_resolved = EFFORT_HIGH;
    g_model.reasoning = true;
    char *r = ui_status_render(u, 120, "plain-left");
    char *plain = tui_strip_ansi(r ? r : "");
    char want[64];
    snprintf(want, sizeof want, "%s high", tui_sym("thinking.autoPending"));
    CHECK(strstr(plain, want), "auto indicator stays on a resolved level: %s", plain);
    const char *sid = session_id(u->app->session);
    char sid13[16];
    snprintf(sid13, sizeof sid13, "%.13s", sid);
    CHECK(strlen(sid) >= 13 && strstr(plain, sid13), "13-char session id: %s", plain);
    free(plain), free(r);
    /* a fork's cost starts from zero, its copy's spend bracketed (omp 7ec130f963) */
    settings_set_global("statusLine.leftSegments", json_parse_str("[\"cost\"]"));
    u->app->total_cost = 3.52;
    json_set(u->app->session->header, "forkBaseline", json_parse_str("{\"own\":3.0,\"subagents\":0.1}"));
    r = ui_status_render(u, 120, "plain-left");
    plain = tui_strip_ansi(r ? r : "");
    CHECK(strstr(plain, "$0.42 [$3.10]") != NULL, "fork cost: %s", plain);
    free(plain), free(r);
    json_del(u->app->session->header, "forkBaseline");
    u->app->total_cost = 0;
    u->app->auto_thinking = false;
    g_model.reasoning = false;
    settings_set_global("statusLine.preset", NULL);
    settings_set_global("statusLine.leftSegments", NULL);
    settings_set_global("statusLine.rightSegments", NULL);
    settings_set_global("statusLine.compactThinkingLevel", NULL);
}

/* display.toolActivity: concise draws each call as its recent-activity row (clock, status, tool, intent) packed
 * against its concise neighbours, a failure's last error line after the summary; Ctrl+O (expand) opens the cards;
 * hidden draws nothing; the toggle cycles detailed → concise → hidden (omp tool-block.tsx, block.ts paintConcise) */
static void test_tool_activity(ui_t *u) {
    u->chat = ui_transcript_new(false);
    msgview_t *a = toolcard_start(u, "c1", "bash", json_parse_str("{\"command\":\"ls\",\"i\":\"Listing: the repo\"}"));
    toolcard_result(u, a, "c1", json_parse_str("{\"content\":[{\"type\":\"text\",\"text\":\"a\\nb\"}],\"details\":{}}"), false, false);
    msgview_t *b = toolcard_start(u, "c2", "grep", json_parse_str("{\"pattern\":\"foo\",\"path\":\"src\"}"));
    toolcard_result(u, b, "c2", json_parse_str("{\"content\":[{\"type\":\"text\",\"text\":\"bad\\nregex parse error\"}]}"), false, true);
    ui_set_tool_activity(u, TOOL_ACTIVITY_CONCISE);
    strvec_t out = {0};
    tui_component_render(&u->chat->base, 100, &out);
    CHECK(out.n == 2, "concise: %zu rows (two packed rows)", out.n);
    char *p0 = out.n > 0 ? tui_strip_ansi(out.v[0]) : xstrdup(""), *p1 = out.n > 1 ? tui_strip_ansi(out.v[1]) : xstrdup("");
    char want0[96], want1[160];
    snprintf(want0, sizeof want0, " %s bash Listing ", tui_sym("status.success"));
    snprintf(want1, sizeof want1, " %s grep foo \xc2\xb7 src \xe2\x80\x94 regex parse error", tui_sym("status.error"));
    CHECK(strlen(p0) > 8 && p0[2] == ':' && p0[5] == ':' && strstr(p0, want0), "concise row: %s", p0);
    CHECK(strstr(p1, want1) != NULL, "concise error row: %s", p1);
    free(p0), free(p1);
    strvec_free(&out);
    u->expand_tools = true; /* Ctrl+O opens the concise rows into their cards */
    tui_component_invalidate(&u->chat->base);
    tui_component_render(&u->chat->base, 100, &out);
    CHECK(out.n > 4, "expanded concise draws the cards (%zu rows)", out.n);
    strvec_free(&out);
    ui_set_tool_activity(u, TOOL_ACTIVITY_HIDDEN);
    tui_component_render(&u->chat->base, 100, &out);
    CHECK(out.n == 0, "hidden: %zu rows", out.n);
    strvec_free(&out);
    ui_toggle_tool_activity(u);
    CHECK(u->tool_activity == TOOL_ACTIVITY_DETAILED && str_eq(settings_str("display.toolActivity", NULL), "detailed"),
          "toggle wraps to detailed");
    ui_toggle_tool_activity(u);
    CHECK(u->tool_activity == TOOL_ACTIVITY_CONCISE, "toggle: concise");
    ui_set_tool_activity(u, TOOL_ACTIVITY_DETAILED);
    settings_set_global("display.toolActivity", NULL);
}

/* the plain rows of a dock slot at `width` */
static strvec_t dock_rows(tui_component_t *c, int width) {
    strvec_t out = {0}, plain = {0};
    tui_component_render(c, width, &out);
    for (size_t i = 0; i < out.n; i++) strvec_push_own(&plain, tui_strip_ansi(out.v[i]));
    strvec_free(&out);
    return plain;
}

/* the dock's looks (ui/styles/dock) where no capture has them: a retry, compactions, the retry hint, a pinned error */
static void test_dock_looks(ui_t *u) {
    tui_component_t *status = ui_status_row_new(u), *progress = dock_progress_new(u), *banner = dock_error_banner_new(u);
    ui_working_retry(u, 2, 10, 7230000, "busy now", 0); /* the wait shows whole minutes */
    strvec_t r = dock_rows(status, 80);
    CHECK(r.n == 2 && !*r.v[0] && strstr(r.v[1], " Retrying (2/10) in 2h \xc2\xb7 busy now (\xe2\x8e\x8b to cancel)"), "retry row: %s", r.n > 1 ? r.v[1] : "");
    CHECK(ui_working_busy(u) && !ui_working_shown(u) && u->dock.occupied, "a retry holds the row");
    strvec_free(&r);
    r = dock_rows(status, 20);
    CHECK(r.n == 2 && tui_visible_width(r.v[1]) == 20 && !strstr(r.v[1], "\xe2\x80\xa6"), "a cut retry row: %s", r.n > 1 ? r.v[1] : "");
    strvec_free(&r);
    ui_working_compaction(u, "Compacting context...", NULL, "soft");
    r = dock_rows(status, 80);
    CHECK(r.n == 2 && strstr(r.v[1], " Compacting context... (\xe2\x8e\x8b to cancel)"), "compaction row: %s", r.n > 1 ? r.v[1] : "");
    strvec_free(&r);
    ui_working_stop(u);
    /* in the background: the row while idle, a progress row docked right beside a turn */
    ui_bg_compaction_start(u, "Compacting context in the background", "handoff");
    r = dock_rows(status, 80);
    CHECK(r.n == 2 && strstr(r.v[1], " Compacting context in the background\xe2\x80\xa6 ("), "background row: %s", r.n > 1 ? r.v[1] : "");
    strvec_free(&r);
    r = dock_rows(progress, 80);
    CHECK(r.n == 0, "no progress row while idle: %zu", r.n);
    strvec_free(&r);
    u->worker_running = true;
    ui_working_start(u);
    r = dock_rows(progress, 80);
    CHECK(r.n == 1 && tui_visible_width(r.v[0]) == 80 && strstr(r.v[0], "  Compacting context in the background (\xe2\x8e\x8b to cancel) "), "progress row: '%s'",
          r.n ? r.v[0] : "");
    strvec_free(&r);
    r = dock_rows(status, 80);
    CHECK(r.n == 2 && strstr(r.v[1], "\xe2\x8e\x8b Working\xe2\x80\xa6"), "the turn keeps its row: %s", r.n > 1 ? r.v[1] : "");
    strvec_free(&r);
    u->worker_running = false;
    ui_bg_compaction_stop(u);
    ui_working_stop(u);
    CHECK(!ui_working_busy(u) && !ui_working_shown(u), "the row is free");
    u->dock.retry_hint = true;
    r = dock_rows(status, 80);
    CHECK(r.n == 2 && str_eq(r.v[1], "  F5 to retry"), "retry hint: '%s'", r.n > 1 ? r.v[1] : "");
    strvec_free(&r);
    u->dock.retry_hint = false;
    r = dock_rows(banner, 40);
    CHECK(r.n == 0, "no error, no banner");
    strvec_free(&r);
    ui_error_banner_show(u, "\x1b[31mfirst\x1b[0m\n2\n3\n4\n5\n6\n");
    r = dock_rows(banner, 60);
    CHECK(r.n == 9 && strstr(r.v[2], "first") && str_eq(r.v[5], "   4") && strstr(r.v[6], "+2 more lines") && strstr(r.v[7], "Dismissed when you send") && str_eq(r.v[1], r.v[8]),
          "banner: %zu rows, '%s'", r.n, r.n > 6 ? r.v[6] : "");
    strvec_free(&r);
    ui_error_banner_clear(u);
    tui_component_destroy(status);
    tui_component_destroy(progress);
    tui_component_destroy(banner);
}

/* a recovered retry's note names why the attempt failed and what recovered it (omp adbbbd1ece) */
/* the todo HUD (ui/dock/todo.tsx): a blank row, TODO, the active stage's tasks on the spine, the next stage's title,
 * the elbow tail; progress paints the spine (rows checked against omp 19.4.0 in tests/tui/compare.sh) */
static void test_todo_hud(ui_t *u) {
    ui_todo_hud_set(u, json_parse_str("[{\"name\":\"Tasks\",\"tasks\":[{\"content\":\"first task\",\"status\":\"completed\"},"
                                      "{\"content\":\"second task\",\"status\":\"pending\"},{\"content\":\"third\",\"status\":\"pending\"}]},"
                                      "{\"name\":\"Review\",\"tasks\":[{\"content\":\"read the diff\",\"status\":\"pending\"}]}]"));
    tui_component_t *h = ui_todo_hud_new(u);
    strvec_t out = {0};
    tui_component_render(h, 120, &out);
    const char *want[] = {"", " TODO", "  \xe2\x94\x9c\xe2\x94\x80 I. Tasks \xc2\xb7 1/3",
                          "  \xe2\x94\x82  \xe2\x94\x9c\xe2\x94\x80 \xe2\x98\x91 first task",
                          "  \xe2\x94\x82  \xe2\x94\x9c\xe2\x94\x80 \xe2\x98\x90 second task",
                          "  \xe2\x94\x82  \xe2\x94\x94\xe2\x94\x80 \xe2\x98\x90 third", "  \xe2\x94\x9c\xe2\x94\x80 II. Review \xc2\xb7 0/1",
                          "  \xe2\x94\x94\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"};
    CHECK(out.n == ARRAY_LEN(want), "todo hud rows %zu", out.n);
    for (size_t i = 0; i < MIN(out.n, ARRAY_LEN(want)); i++) {
        char *p = tui_strip_ansi(out.v[i]);
        CHECK(str_eq(p, want[i]), "todo hud row %zu: '%s'", i, p);
        free(p);
    }
    /* one of four tasks done fills a quarter of the 12-cell path: the first three spine rows accent, the rest dim */
    CHECK(out.n > 5 && strstr(out.v[4], "\x1b[38;2;0;180;255m\xe2\x94\x82") && !strstr(out.v[5], "\x1b[38;2;0;180;255m\xe2\x94\x82"),
          "todo hud progress");
    strvec_free(&out);
    tui_component_destroy(h);
    ui_todo_hud_set(u, NULL);
}

static void test_recovered_note(ui_t *u) {
    u->chat = ui_transcript_new(false);
    msgview_t *e1 = mv_new(MV_ASSISTANT), *e2 = mv_new(MV_ASSISTANT), *ok = mv_new(MV_ASSISTANT);
    e1->msg = json_parse_str("{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"error\",\"errorMessage\":\"503\\tservice busy\"}");
    e2->msg = json_parse_str("{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"error\",\"errorMessage\":\"429 rate limited\"}");
    ok->msg = json_parse_str("{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"stop\",\"provider\":\"mock\",\"model\":\"mock-2\"}");
    add_view(u, e1), add_view(u, e2), add_view(u, ok);
    ui_retry_recovered(u, "error; retried\nswitched model; retried");
    CHECK(e1->retry_note && !strcmp(e1->retry_note, "503 service busy \xe2\x80\x94 error; retried"), "note: %s", e1->retry_note);
    CHECK(e2->retry_note && !strcmp(e2->retry_note, "429 rate limited \xe2\x80\x94 recovered on mock/mock-2"), "model note: %s",
          e2->retry_note);
}

/* a streaming fenced code block's finished lines settle: the hold starts at its last line (omp 5085a0b7e4) */
static void test_fence_settles(ui_t *u) {
    u->chat = ui_transcript_new(false);
    u->chat->base.tui = u->tui;
    msgview_t *v = mv_new(MV_ASSISTANT);
    v->msg = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":"
                            "\"Intro\\n\\n```c\\nint a;\\nint b;\\nint c\"}]}");
    v->streaming = true;
    v->revealed = (size_t)-1;
    add_view(u, v);
    strvec_t out = {0};
    tui_component_render(&u->chat->base, 80, &out);
    int hold = tui_history_hold(u->tui);
    /* Intro, blank, ```c, int a;, int b;, int c, ``` : held from `int c` */
    CHECK(out.n == 7 && hold == 5, "fence hold at row %d of %zu", hold, out.n);
    strvec_free(&out);
    v->streaming = false;
}

/* the rows a reply of these thinking blocks draws, trimmed and joined with `|`, bold as `*` (owned) */
static char *headline_rows(ui_t *u, msgview_t *v, const char *blocks, int width) {
    json_free(v->msg);
    char *msg = xasprintf("{\"role\":\"assistant\",\"content\":[%s]}", blocks);
    v->msg = json_parse_str(msg);
    free(msg);
    v->dirty = true;
    strvec_t out = {0};
    tui_component_render(&v->base, width, &out);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < out.n; i++) {
        char *marked = str_replace(out.v[i], "\x1b[1m", "*"), *plain = tui_strip_ansi(marked);
        char *t = str_replace(plain, "\xc2\xa0", " "), *row = msg_trim(t);
        if (*row || b.len) sb_appendf(&b, "%s%s", b.len ? "|" : "", row);
        free(marked), free(plain), free(t), free(row);
    }
    while (b.len && b.s[b.len - 1] == '|') sb_truncate(&b, b.len - 1);
    strvec_free(&out);
    return sb_detach(&b);
}

/* OpenAI's headline-only reasoning summaries run together as one paragraph, the current one bold with its idle dots
 * (omp b0484daca6) */
static void test_headline_thinking(ui_t *u) {
#define THINK(t) "{\"type\":\"thinking\",\"thinking\":\"" t "\"}"
#define SAID ",{\"type\":\"text\",\"text\":\"Answer\"}"
    static const struct {
        const char *blocks, *want;
    } CASES[] = {
        {THINK("**Locating v1.0.7 support**\\n\\n**Reviewing QUIC semantics.**\\n\\n<!-- -->") "," THINK("**Checking `ReadHandshake` states**") SAID,
         "Locating v1.0.7 support... Reviewing QUIC semantics... Checking ReadHandshake states...||Answer"},
        {THINK("**1. Reading files**\\n\\n**Checking tests**"), "1. Reading files... Checking tests..."},
        {THINK("**# Heading fix**\\n\\n**Checking tests**"), "# Heading fix... Checking tests..."},
        {THINK("**- Dashes**\\n\\n**Checking tests**"), "- Dashes... Checking tests..."},
        {THINK("**> Quotes**"), "> Quotes..."},
        {THINK("**<div> layout**"), "<div> layout..."},
        {THINK("**2) Second**"), "2) Second..."},
        {THINK("**Reading files**") "," THINK("**Weighing options**\\n\\nThe cache is cold."), "Reading files...||*Weighing options||The cache is cold."},
        {THINK("**Reading files**") "," THINK("**Note** that the cache is cold."), "Reading files...||*Note that the cache is cold."},
    };
    msgview_t *v = mv_new(MV_ASSISTANT);
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        char *got = headline_rows(u, v, CASES[i].blocks, 100);
        CHECK(str_eq(got, CASES[i].want), "settled headlines %zu: %s", i, got);
        free(got);
    }
    v->streaming = true;
    v->revealed = (size_t)-1;
    /* typed in place at every cut */
    const char *second = "**Checking tests**";
    for (size_t end = 1; end <= strlen(second); end++) {
        char *blocks = xasprintf(THINK("**Reading files**") "," THINK("%.*s"), (int)end, second), *got = headline_rows(u, v, blocks, 100);
        char *typed = xstrndup(second + MIN(end, 2), end - MIN(end, 2));
        while (*typed && (typed[strlen(typed) - 1] == '*' || typed[strlen(typed) - 1] == ' ')) typed[strlen(typed) - 1] = 0;
        char *want = *typed ? xasprintf("Reading files... *%s", typed) : xstrdup("*Reading files");
        CHECK(str_eq(got, want), "cut at %zu: %s", end, got);
        free(blocks), free(got), free(typed), free(want);
    }
    /* the dots start a third of the mean gap after a title, and the measured gap paces the next ones */
    msg_live_free(v);
    static const struct {
        const char *blocks;
        int ms;
        const char *want;
    } BEATS[] = {
        {THINK("**One**"), 0, "*One"},     {THINK("**One**"), 740, "*One."},
        {THINK("**One**"), 740, "*One.."}, {THINK("**One**"), 740, "*One..."},
        {THINK("**One**"), 740, "*One."},  {THINK("**One**\\n\\n**Two**"), 80, "One... *Two"},
        {THINK("**One**\\n\\n**Two**"), 840, "One... *Two"}, {THINK("**One**\\n\\n**Two**"), 60, "One... *Two."},
    };
    for (size_t i = 0; i < ARRAY_LEN(BEATS); i++) {
        if (v->live) v->live->pace.since -= BEATS[i].ms;
        char *got = headline_rows(u, v, BEATS[i].blocks, 100);
        CHECK(str_eq(got, BEATS[i].want), "beat %zu: %s", i, got);
        free(got);
    }
    CHECK(v->base.vt && v->live->pace.on, "a live headline animates");
    /* a title whose body waits to be revealed is not a headline */
    v->revealed = strlen("**Reading files****Checking tests**");
    char *got = headline_rows(u, v, THINK("**Reading files**") "," THINK("**Checking tests**\\n\\nThey fail."), 100);
    CHECK(str_eq(got, "Reading files...||*Checking tests"), "a title with a hidden body: %s", got);
    free(got);
    v->revealed = (size_t)-1;
    v->streaming = false;
    got = headline_rows(u, v, THINK("**One**\\n\\n**Two**"), 100);
    CHECK(str_eq(got, "One... Two..."), "settled: %s", got);
    free(got);
    tui_component_destroy(&v->base);
#undef THINK
#undef SAID
}

/* a stalled reply's connection line is not a finished block of the reply: the table being written above it stays
 * held (omp: the stable head is the reply's settled Markdown) */
static void test_connection_line_holds(ui_t *u) {
    settings_set_global("display.requestStatusDelaySeconds", json_num(0));
    u->chat = ui_transcript_new(false);
    u->chat->base.tui = u->tui;
    msgview_t *v = mv_new(MV_ASSISTANT);
    v->msg = json_parse_str("{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":"
                            "\"Intro\\n\\n| a | b |\\n|---|---|\\n| 1 | 2 |\"}]}");
    v->streaming = true;
    v->revealed = (size_t)-1;
    ai_model_t m = {.id = "mock-1", .provider = "mock", .base_url = "http://127.0.0.1:9/v1"};
    reqmon_t *mon = reqmon_new();
    v->trace = reqtrace_ref(reqmon_begin(mon, &m));
    ai_provider_retry_t r = {.at = now_ms(), .attempt = 1, .max_attempts = 3, .status = 529, .reason = "Overloaded", .delay_ms = 60000};
    reqtrace_observer(v->trace)->on_retry(reqtrace_observer(v->trace)->ud, &r);
    add_view(u, v);
    tui_render_now(u->tui); /* a frame starts with no hold */
    strvec_t out = {0};
    tui_component_render(&u->chat->base, 80, &out);
    /* Intro, blank, the table's 5 rows, blank, the connection line: held from the table */
    CHECK(out.n == 9 && v->req_shown && tui_history_hold(u->tui) == 2, "hold at row %d of %zu", tui_history_hold(u->tui),
          out.n);
    strvec_free(&out);
    v->streaming = false;
    reqmon_free(mon);
    settings_set_global("display.requestStatusDelaySeconds", NULL);
}

/* a sent prompt's attached images draw under the bubble where the terminal draws images; without an image protocol the
 * bubble stays alone (omp ef7537bba6) */
static void test_user_images(void) {
#define PNG "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg=="
    json_t *att = json_parse_str("[{\"image\":{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"" PNG "\"}}]");
    msgview_t *v = mv_new(MV_USER);
    v->text = xstrdup("look [Image #1, 1x1]");
    v->images = ui_user_images(att);
    json_free(att);
    CHECK(v->images && json_len(v->images) == 1 && str_eq(json_get_str(json_at(v->images, 0), "data"), PNG), "images");
    tui_set_image_protocol(TUI_IMG_NONE);
    strvec_t plain = {0}, shown = {0};
    tui_component_render(&v->base, 80, &plain);
    tui_set_image_protocol(TUI_IMG_ITERM2);
    tui_component_invalidate(&v->base);
    tui_component_render(&v->base, 80, &shown);
    bool image = false;
    for (size_t i = plain.n; i < shown.n; i++) image |= strstr(shown.v[i], "\x1b]1337;File=") != NULL;
    CHECK(shown.n > plain.n + 1 && !*shown.v[plain.n] && image, "image rows %zu after %zu", shown.n, plain.n);
    tui_set_image_protocol(TUI_IMG_NONE);
    strvec_free(&plain);
    strvec_free(&shown);
    tui_component_destroy(&v->base);
#undef PNG
}

/* the punctuation in a chip's label is not Markdown (omp 5dba8b5998) */
static void test_chip_labels(void) {
    msgview_t *v = mv_new(MV_USER);
    v->text = xstrdup("see git://branch/__init__ and *this*");
    strvec_t out = {0};
    tui_component_render(&v->base, 80, &out);
    bool whole = false, styled = false;
    for (size_t i = 0; i < out.n; i++) {
        char *p = tui_strip_ansi(out.v[i]);
        whole |= strstr(p, "__init__ and this") != NULL;
        free(p);
        styled |= strstr(out.v[i], tui_bg_seq(tui_theme(), TUI_TC_CUSTOM_MESSAGE_BG)) != NULL;
    }
    CHECK(whole && styled, "chip label: %s", out.n > 1 ? out.v[1] : "");
    strvec_free(&out);
    tui_component_destroy(&v->base);
}

static bool links_to(const char *dir, const char *text, const char *want) {
    char *base = msg_file_url(dir), *got = msg_resolve_links(xstrdup(text), dir), *expect = str_replace(want, "file://$", base);
    bool same = str_eq(got, expect);
    if (!same) fprintf(stderr, "  links: %s\n  want:  %s\n", got, expect);
    free(base), free(got), free(expect);
    return same;
}

/* what a Tern terminal gets of a message's text: links to files that are there, styles without colors, statuses by kind */
static void test_native_text(const char *dir) {
    char *file = path_join(dir, "a b.c");
    fs_write(file, "x", 1);
    CHECK(links_to(dir, "[a](a%20b.c) and [b](<a b.c>)", "[a](file://$/a%20b.c) and [b](<file://$/a%20b.c>)"), "a file");
    CHECK(links_to(dir, "[a](a%20b.c:12:3) [q](a%20b.c#L4)", "[a](file://$/a%20b.c) [q](file://$/a%20b.c#L4)"), "a position goes, a fragment stays");
    const char *kept = "[a](gone.c) ![i](a%20b.c) [u](https://x.y/a) \\[e\\](#x) `[c](a%20b.c)`\n\n```\n[f](a%20b.c)\n```\n[open](a%20";
    CHECK(links_to(dir, kept, kept), "changed what it should not");
    CHECK(links_to(dir, "~~~\n[f](a%20b.c)\n~~~\n[t](a%20b.c)", "~~~\n[f](a%20b.c)\n~~~\n[t](file://$/a%20b.c)"), "after a fence");
    free(file);

    json_t *spans = msg_ansi_spans("a \x1b[1;38;2;1;2;4mbo\x1b[39mld\x1b[22m \x1b]8;;http://x\x07" "c\x1b[0m\x1b[3m\x1b[4md");
    CHECK(json_len(spans) >= 3 && str_eq(json_get_str(json_at(spans, 1), "t"), "bold") && str_eq(json_get_str(json_at(spans, 1), "s"), "strong"),
          "the 4 of a color is no underline, and a color ends no span");
    CHECK(str_eq(json_get_str(json_at(spans, json_len(spans) - 1), "s"), "em underline"), "the last span");
    json_free(spans);

    CHECK(ui_status_delivery("state", "a\nb") == UI_DELIVER_TERMINAL && ui_status_delivery("receipt", "Copied") == UI_DELIVER_SUCCESS &&
          ui_status_delivery("hint", "x") == UI_DELIVER_INFO && ui_status_delivery("hint", "a\nb") == UI_DELIVER_INLINE &&
          ui_status_delivery("info", "x") == UI_DELIVER_INLINE, "deliveries");
}

int main(void) {
    char *dir = fs_mktempdir("omc-chrome");
    setenv("OMC_CODING_AGENT_DIR", dir, 1);
    setenv("TMPDIR", "/tmp", 1);
    setenv("COLORTERM", "truecolor", 1);
    const char *cwd = "/tmp/cmp/work"; /* a scratch dir under TMPDIR: the status line shows `cmp/work` */
    settings_init(dir, NULL);
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    ui_t *u = make_ui(cwd);
    test_pieces();
    /* the harness's mock model reasons (no `reasoning: false` in models.yml) at omp's default high level: ◒ before the
     * name, the composer outline in the thinkingHigh color */
    g_model.reasoning = true;
    u->app->thinking = EFFORT_HIGH;
    test_band_welcome(u);
    test_titled(u);
    g_model.reasoning = false;
    u->app->thinking = EFFORT_MEDIUM;
    test_rebuild_drops_live_cards(u);
    test_goal_card(u);
    test_model_segment(u);
    test_tool_activity(u);
    test_recovered_note(u);
    test_todo_hud(u);
    test_dock_looks(u);
    test_headline_thinking(u);
    test_fence_settles(u);
    test_connection_line_holds(u);
    test_user_images();
    test_chip_labels();
    test_native_text(dir);
    fs_rm_rf(dir);
    free(dir);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
