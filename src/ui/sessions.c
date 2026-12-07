/* sessions.c - /resume session selector (port of omp overlays/session-selector.ts, styles/pickers/sessions.ts):
 * fullscreen "Resume Session (current folder)" panel with a search field, compact session rows (title, badges, age
 * and size trailing; a search passage under it; project headings in the all-projects scope), pinned
 * sessions first (📌, <agent>/session-pins.json, Alt+K / Alt+Shift+K), Delete/Backspace-on-empty
 * deletes after a "Delete session?" confirmation, F2 renames in a "Rename Session" panel, Tab
 * toggles all projects, Enter resumes, Esc cancels. */
#include "ui/overlays.h"
#include "ui/ui.h"

#include "core/fs.h"
#include "tui/fuzzy.h"

#include <ctype.h>

#include <math.h>
#include <strings.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

enum { ST_UNKNOWN, ST_COMPLETE, ST_INTERRUPTED, ST_ABORTED, ST_ERROR, ST_PENDING };

typedef struct {
    tui_component_t base;
    ui_t *u;
    session_list_t all;
    int *status;  /* per `all` entry */
    bool *forked; /* header parentSession */
    VEC(size_t) vis;
    size_t sel;
    char *query;
    bool all_projects;
    strvec_t pins; /* pinned session ids */
    int mode;      /* 0 list, 1 delete confirmation, 2 rename */
    int choice;    /* delete dialog: 0 Yes, 1 No */
    sb_t rename;
    char *error;
    bool fake_cursor;
    uint64_t gen;      /* the listing a running full scan belongs to */
    strvec_t deleted;  /* paths deleted here: a listing scanned before the delete must not bring them back */
    json_t *renamed;   /* path -> title renamed here: a listing scanned before the rename must not revert them */
    long scroll_start; /* window start kept across renders (edge-triggered scrolling); -1 = seed centered */
    char *scroll_key;  /* the list the kept window start belongs to (title, query, grouping) */
    int first_group;   /* the heading kept in view above the window start */
    strvec_t tokens;   /* the query's search tokens (lowercased, whitespace-split) */
    char **headings;   /* per `vis` entry: the project heading drawn above it (all projects), NULL = none */
    size_t nheadings;
} sess_view_t;

static sess_view_t *g_sess_view; /* the open picker; a full scan finishing after it closed finds no view */
static uint64_t g_sess_gen;

/* ---------- pins (session-pins.json: a tab-indented JSON array of ids) ---------- */

static void pins_load(sess_view_t *v) {
    for (size_t i = 0; i < v->pins.n; i++) free(v->pins.v[i]);
    v->pins.n = 0;
    char *p = omc_agent_path("session-pins.json");
    size_t n = 0;
    char *d = fs_read_limit(p, 1 << 20, &n, NULL);
    json_t *j = d ? json_parse(d, n, NULL) : NULL;
    json_t *x;
    json_arr_foreach(json_is_arr(j) ? j : NULL, i, x) if (json_is_str(x)) strvec_push(&v->pins, json_sv(x));
    json_free(j);
    free(d);
    free(p);
}

static bool is_pinned(const sess_view_t *v, const char *id) { return id && strvec_contains(&v->pins, id); }

static char *pins_save(sess_view_t *v) {
    char *p = omc_agent_path("session-pins.json");
    sb_t b = SB_INIT;
    if (!v->pins.n) sb_append(&b, "[]");
    else {
        sb_append(&b, "[\n");
        for (size_t i = 0; i < v->pins.n; i++) {
            json_t *s = json_str(v->pins.v[i]);
            char *q = json_dump(s, 0);
            sb_appendf(&b, "\t%s%s\n", q, i + 1 < v->pins.n ? "," : "");
            free(q);
            json_free(s);
        }
        sb_append(&b, "]");
    }
    char *err = fs_write_atomic(p, b.s, b.len, 0600) != 0 ? xasprintf("Failed to save session pins: %s", strerror(errno)) : NULL;
    sb_free(&b);
    free(p);
    return err;
}

/* ---------- lifecycle status from the file tail (session-listing.ts deriveSessionStatus) ---------- */

static int status_of_message(const json_t *m) {
    const char *role = json_get_str(m, "role");
    if (str_eq(role, "assistant")) {
        const char *sr = json_get_str(m, "stopReason");
        if (str_eq(sr, "error")) return ST_ERROR;
        if (str_eq(sr, "aborted")) return ST_ABORTED;
        if (str_eq(sr, "length")) return ST_INTERRUPTED;
        json_t *b;
        json_arr_foreach(json_get_arr(m, "content"), i, b) if (str_eq(json_get_str(b, "type"), "toolCall")) return ST_INTERRUPTED;
        return ST_COMPLETE;
    }
    if (str_eq(role, "toolResult")) return ST_INTERRUPTED;
    if (str_eq(role, "user")) return ST_PENDING;
    return ST_UNKNOWN;
}

static void scan_session(const char *path, int *status, bool *forked) {
    *status = ST_UNKNOWN;
    *forked = false;
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return;
    char head[8192];
    size_t hn = fread(head, 1, sizeof head - 1, f);
    head[hn] = 0;
    strvec_t hl = str_split_lines(head, hn);
    for (size_t i = 0; i < hl.n && i < 3; i++) {
        json_t *e = json_parse_str(hl.v[i]);
        if (str_eq(json_get_str(e, "type"), "session") && json_get_str(e, "parentSession")) *forked = true;
        json_free(e);
    }
    strvec_free(&hl);
    const long TAIL = 256 * 1024;
    fseek(f, 0, SEEK_END);
    long size = ftell(f), off = size > TAIL ? size - TAIL : 0;
    fseek(f, off, SEEK_SET);
    char *buf = xmalloc((size_t)(size - off) + 1);
    size_t n = fread(buf, 1, (size_t)(size - off), f);
    buf[n] = 0;
    fclose(f);
    strvec_t lines = str_split_lines(buf, n);
    for (size_t i = lines.n; i-- > 0;) {
        if (lines.v[i][0] != '{') continue;
        json_t *e = json_parse_str(lines.v[i]);
        if (!e) continue;
        if (str_eq(json_get_str(e, "type"), "message") && json_get(e, "message")) {
            *status = status_of_message(json_get(e, "message"));
            json_free(e);
            break;
        }
        json_free(e);
    }
    strvec_free(&lines);
    free(buf);
}

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

/* systemDateLocale: the BCP 47 tag of LC_ALL, then LC_TIME, then LANG ("de_DE.UTF-8" -> "de-DE"); "" for C/POSIX or
 * unset (the runtime default, en-US) */
const char *ui_system_date_locale(void) {
    static char tag[48];
    static bool done;
    if (done) return tag;
    done = true;
    const char *raw = NULL;
    const char *names[] = {"LC_ALL", "LC_TIME", "LANG"};
    for (size_t i = 0; i < 3 && !raw; i++) {
        const char *e = getenv(names[i]);
        if (e && *e) raw = e;
    }
    if (!raw) return tag;
    size_t n = strcspn(raw, ".@");
    if (n >= sizeof tag) n = sizeof tag - 1;
    memcpy(tag, raw, n);
    tag[n] = 0;
    for (char *p = tag; *p; p++)
        if (*p == '_') *p = '-';
    if (!strcmp(tag, "C") || !strcmp(tag, "POSIX")) tag[0] = 0;
    return tag;
}

/* toLocaleDateString(locale): CLDR's numeric year-month-day pattern for the common locales (d/M: day/month, dd/MM
 * zero-padded, y the full year); an unknown locale falls back to its language, then to en-US */
static const struct {
    const char *tag, *pat;
} DATE_PATTERNS[] = {
    {"en", "M/d/y"},        {"en-GB", "dd/MM/y"},   {"en-AU", "dd/MM/y"},  {"en-NZ", "dd/MM/y"},
    {"en-IE", "d/M/y"},     {"en-IN", "d/M/y"},     {"en-SG", "d/M/y"},    {"en-CA", "y-MM-dd"},
    {"en-ZA", "y/MM/dd"},   {"de", "d.M.y"},        {"de-CH", "d.M.y"},    {"fr", "dd/MM/y"},
    {"fr-CA", "y-MM-dd"},   {"fr-CH", "dd.MM.y"},   {"es", "d/M/y"},       {"it", "d/M/y"},
    {"pt", "dd/MM/y"},      {"nl", "d-M-y"},        {"ru", "dd.MM.y"},     {"uk", "dd.MM.y"},
    {"pl", "d.MM.y"},       {"cs", "d. M. y"},      {"sk", "d. M. y"},     {"sv", "y-MM-dd"},
    {"da", "d.M.y"},        {"nb", "d.M.y"},        {"no", "d.M.y"},       {"fi", "d.M.y"},
    {"tr", "dd.MM.y"},      {"ja", "y/M/d"},        {"zh", "y/M/d"},       {"ko", "y. M. d."},
    {"hu", "y. MM. dd."},   {"ro", "dd.MM.y"},      {"el", "d/M/y"},       {"he", "d.M.y"},
    {"id", "d/M/y"},        {"vi", "d/M/y"},        {"lt", "y-MM-dd"},     {"et", "d.M.y"},
    {"lv", "dd.MM.y."},     {"hr", "dd. MM. y."},   {"sl", "d. M. y"},     {"bg", "d.MM.y \xd0\xb3."},
};

char *ui_locale_date(const struct tm *tm, const char *locale) {
    const char *pat = NULL;
    char lang[16];
    size_t ln = strcspn(locale, "-");
    snprintf(lang, sizeof lang, "%.*s", (int)MIN(ln, sizeof lang - 1), locale);
    for (int pass = 0; pass < 2 && !pat; pass++)
        for (size_t i = 0; i < ARRAY_LEN(DATE_PATTERNS) && !pat; i++)
            if (!strcasecmp(DATE_PATTERNS[i].tag, pass ? lang : locale)) pat = DATE_PATTERNS[i].pat;
    if (!pat) pat = "M/d/y";
    sb_t b = SB_INIT;
    for (const char *p = pat; *p; p++) {
        if (*p == 'y') sb_appendf(&b, "%d", tm->tm_year + 1900);
        else if (*p == 'M' || *p == 'd') {
            int v = *p == 'M' ? tm->tm_mon + 1 : tm->tm_mday;
            bool pad = p[1] == *p;
            sb_appendf(&b, pad ? "%02d" : "%d", v);
            if (pad) p++;
        } else sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

static char *format_bytes(int64_t n) {
    if (n < 1024) return xasprintf("%lldB", (long long)n);
    if (n < 1024 * 1024) return xasprintf("%.1fKB", n / 1024.0);
    if (n < 1024LL * 1024 * 1024) return xasprintf("%.1fMB", n / (1024.0 * 1024));
    return xasprintf("%.1fGB", n / (1024.0 * 1024 * 1024));
}

static void headings_free(sess_view_t *v) {
    for (size_t i = 0; i < v->nheadings; i++) free(v->headings[i]);
    free(v->headings);
    v->headings = NULL;
    v->nheadings = 0;
}

static char *lower_dup(const char *t) {
    char *l = xstrdup(t ? t : "");
    for (char *p = l; *p; p++) *p = (char)tolower((unsigned char)*p);
    return l;
}

static bool has_all_tokens(const char *lower, const strvec_t *tokens) {
    for (size_t i = 0; i < tokens->n; i++)
        if (!strstr(lower, tokens->v[i])) return false;
    return true;
}

static const sess_view_t *g_cmp_view;
static int cmp_recency(const void *a, const void *b) {
    int64_t x = g_cmp_view->all.v[*(const size_t *)a].mtime_ms, y = g_cmp_view->all.v[*(const size_t *)b].mtime_ms;
    return x < y ? 1 : x > y ? -1 : (*(const size_t *)a > *(const size_t *)b) - (*(const size_t *)a < *(const size_t *)b);
}

/* SessionSearch (omp 96c2c95b6c): literal token matches over the session's text in three recency tiers (exact title,
 * title, other text), then fuzzy matches of the rest; pinned sessions first; in the all-projects scope the list
 * nests under project headings, ordered by each project's first hit (projectSections). omc's rows carry no full
 * message text or prompt-history excerpts, so the text is the id, title, cwd, first message and path. */
static void sess_refilter(sess_view_t *v) {
    v->vis.n = 0;
    headings_free(v);
    strvec_free(&v->tokens);
    char *lq = lower_dup(v->query);
    for (char *w = strtok(lq, " \t\r\n"); w; w = strtok(NULL, " \t\r\n")) strvec_push(&v->tokens, w);
    free(lq);
    size_t n = v->all.n;
    VEC(size_t) ranked = {0};
    if (!v->tokens.n) {
        for (size_t i = 0; i < n; i++) vec_push(&ranked, i);
    } else {
        char *phrase = strvec_join(&v->tokens, " ");
        VEC(size_t) exact = {0}, titles = {0}, literal = {0}, misses = {0};
        for (size_t i = 0; i < n; i++) {
            const session_info_t *e = &v->all.v[i];
            char *t = xasprintf("%s %s %s %s %s", e->id ? e->id : "", e->title ? e->title : "", e->cwd ? e->cwd : "",
                                e->first_message ? e->first_message : "", e->path ? e->path : "");
            char *lt = lower_dup(t);
            free(t);
            bool lit = has_all_tokens(lt, &v->tokens);
            free(lt);
            if (!lit) {
                vec_push(&misses, i);
                continue;
            }
            char *tt = e->title ? str_trim(e->title) : NULL, *tl = tt && *tt ? lower_dup(tt) : NULL;
            if (tl) { /* collapse whitespace runs */
                char *w = tl;
                bool sp = false;
                for (char *r = tl; *r; r++) {
                    if (isspace((unsigned char)*r)) sp = true;
                    else {
                        if (sp && w != tl) *w++ = ' ';
                        sp = false;
                        *w++ = *r;
                    }
                }
                *w = 0;
            }
            if (tl && !strcmp(tl, phrase)) vec_push(&exact, i);
            else if (tl && has_all_tokens(tl, &v->tokens)) vec_push(&titles, i);
            else vec_push(&literal, i);
            free(tt), free(tl);
        }
        g_cmp_view = v;
        if (exact.n) xqsort(exact.v, exact.n, sizeof *exact.v, cmp_recency);
        if (titles.n) xqsort(titles.v, titles.n, sizeof *titles.v, cmp_recency);
        if (literal.n) xqsort(literal.v, literal.n, sizeof *literal.v, cmp_recency);
        for (size_t i = 0; i < exact.n; i++) vec_push(&ranked, exact.v[i]);
        for (size_t i = 0; i < titles.n; i++) vec_push(&ranked, titles.v[i]);
        for (size_t i = 0; i < literal.n; i++) vec_push(&ranked, literal.v[i]);
        /* fuzzy over the misses' title, cwd and first message head (FUZZY_HEAD_CHARS 240) */
        char **texts = xcalloc(misses.n ? misses.n : 1, sizeof *texts);
        for (size_t k = 0; k < misses.n; k++) {
            const session_info_t *e = &v->all.v[misses.v[k]];
            char *head = xstrndup(e->first_message ? e->first_message : "", 240);
            texts[k] = xasprintf("%s %s %s", e->title ? e->title : "", e->cwd ? e->cwd : "", head);
            free(head);
        }
        size_t *idx = xmalloc((misses.n ? misses.n : 1) * sizeof *idx);
        size_t m = misses.n ? tui_fuzzy_rank(v->query, (const char *const *)texts, misses.n, idx) : 0;
        for (size_t k = 0; k < m; k++) vec_push(&ranked, misses.v[idx[k]]);
        for (size_t k = 0; k < misses.n; k++) free(texts[k]);
        free(texts), free(idx), free(phrase);
        vec_free(&exact);
        vec_free(&titles);
        vec_free(&literal);
        vec_free(&misses);
    }
    for (int pass = 0; pass < 2; pass++) /* pinnedFirst, each group in rank order */
        for (size_t i = 0; i < ranked.n; i++)
            if (is_pinned(v, v->all.v[ranked.v[i]].id) == (pass == 0)) vec_push(&v->vis, ranked.v[i]);
    vec_free(&ranked);
    if (v->all_projects && v->vis.n) { /* projectSections: projects in order of their first hit */
        size_t vn = v->vis.n;
        size_t *order = xmalloc(vn * sizeof *order);
        bool *used = xcalloc(vn, sizeof *used);
        v->headings = xcalloc(vn, sizeof *v->headings);
        v->nheadings = vn;
        size_t k = 0;
        for (size_t i = 0; i < vn; i++) {
            if (used[i]) continue;
            const session_info_t *e = &v->all.v[v->vis.v[i]];
            char *folder = e->cwd && *e->cwd ? xstrdup(e->cwd) : path_dirname(e->path ? e->path : "");
            v->headings[k] = path_display(folder, NULL);
            for (size_t j = i; j < vn; j++) {
                if (used[j]) continue;
                const session_info_t *f = &v->all.v[v->vis.v[j]];
                char *fo = f->cwd && *f->cwd ? xstrdup(f->cwd) : path_dirname(f->path ? f->path : "");
                if (!strcmp(fo, folder)) {
                    used[j] = true;
                    order[k++] = v->vis.v[j];
                }
                free(fo);
            }
            free(folder);
        }
        memcpy(v->vis.v, order, vn * sizeof *order);
        free(order), free(used);
    }
    v->sel = 0;
}

/* takes `list` and the per-row arrays as the view's rows */
static void sess_set_rows(sess_view_t *v, session_list_t list, int *status, bool *forked) {
    session_list_free(&v->all);
    v->all = list;
    free(v->status);
    free(v->forked);
    v->status = status;
    v->forked = forked;
}

/* the full listing: prompts, status and untitled sessions (runs off the UI thread once rows are up) */
static void sess_scan(bool all_projects, const char *dir, session_list_t *list, int **status, bool **forked) {
    memset(list, 0, sizeof *list);
    if (all_projects) session_list_all(list);
    else session_list(dir, list);
    *status = xcalloc(list->n + 1, sizeof **status);
    *forked = xcalloc(list->n + 1, sizeof **forked);
    for (size_t i = 0; i < list->n; i++) scan_session(list->v[i].path, &(*status)[i], &(*forked)[i]);
}

typedef struct {
    ui_t *u;
    uint64_t gen;
    bool all_projects;
    char *dir;
    session_list_t list;
    int *status;
    bool *forked;
} sess_job_t;

static void sess_job_free(sess_job_t *j) {
    session_list_free(&j->list);
    free(j->status);
    free(j->forked);
    free(j->dir);
    free(j);
}

/* refreshSessions: swap in the complete listing, keeping the query, the selected session, and deletes and renames made
 * meanwhile; rows arriving above the cursor never move it onto another session */
static void sess_complete(void *p) {
    sess_job_t *j = p;
    sess_view_t *v = g_sess_view;
    if (!v || v->gen != j->gen) {
        sess_job_free(j);
        return;
    }
    char *selected = v->vis.n && v->sel < v->vis.n ? xstrdup(v->all.v[v->vis.v[v->sel]].path) : NULL;
    size_t w = 0;
    for (size_t i = 0; i < j->list.n; i++) {
        if (strvec_contains(&v->deleted, j->list.v[i].path)) continue;
        const char *title = json_get_str(v->renamed, j->list.v[i].path);
        if (title) {
            free(j->list.v[i].title);
            j->list.v[i].title = xstrdup(title);
        }
        j->status[w] = j->status[i];
        j->forked[w] = j->forked[i];
        session_info_t tmp = j->list.v[w];
        j->list.v[w] = j->list.v[i];
        j->list.v[i] = tmp;
        w++;
    }
    while (j->list.n > w) session_list_remove(&j->list, j->list.n - 1);
    sess_set_rows(v, j->list, j->status, j->forked);
    memset(&j->list, 0, sizeof j->list);
    j->status = NULL;
    j->forked = NULL;
    sess_job_free(j);
    sess_refilter(v);
    for (size_t i = 0; selected && i < v->vis.n; i++) {
        if (str_eq(v->all.v[v->vis.v[i]].path, selected)) {
            v->sel = i;
            break;
        }
    }
    free(selected);
    tui_request_render(v->u->tui);
}

static void *sess_scan_main(void *p) {
    sess_job_t *j = p;
    sess_scan(j->all_projects, j->dir, &j->list, &j->status, &j->forked);
    tui_post(j->u->tui, sess_complete, j);
    return NULL;
}

/* two passes (listSessionsForPicker): rows from the session headers show at once, and the full scan replaces them when it
 * finishes. Preliminary rows are never empty while the full scan has sessions: with nothing titled, the listing waits for
 * the scan. */
static void sess_load(sess_view_t *v) {
    char *dir = v->all_projects ? NULL : session_dir_for_cwd(v->u->app->cwd);
    v->scroll_start = -1;
    v->first_group = -1;
    v->gen = ++g_sess_gen;
    session_list_t titled;
    memset(&titled, 0, sizeof titled);
    if (v->all_projects) session_list_all_titled(&titled);
    else session_list_titled(dir, &titled);
    bool started = false;
    if (titled.n) {
        sess_job_t *j = xcalloc(1, sizeof *j);
        j->u = v->u;
        j->gen = v->gen;
        j->all_projects = v->all_projects;
        j->dir = dir ? xstrdup(dir) : NULL;
        pthread_t th;
        started = pthread_create(&th, NULL, sess_scan_main, j) == 0;
        if (started) pthread_detach(th);
        else sess_job_free(j);
    }
    if (started) {
        sess_set_rows(v, titled, xcalloc(titled.n + 1, sizeof *v->status), xcalloc(titled.n + 1, sizeof *v->forked));
    } else {
        session_list_free(&titled);
        session_list_t list;
        int *status;
        bool *forked;
        sess_scan(v->all_projects, dir, &list, &status, &forked);
        sess_set_rows(v, list, status, forked);
    }
    free(dir);
    sess_refilter(v);
}

/* sessionLabel: the title, else the first message on one line, else the id */
static char *session_label(const session_info_t *s) {
    char *tt = s->title ? str_trim(s->title) : NULL;
    const char *src = tt && *tt ? tt : s->first_message ? s->first_message : "";
    sb_t b = SB_INIT; /* sanitizeText + flattenLine */
    bool sp = false;
    for (const char *p = src; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c) || c < 0x20 || c == 0x7f) sp = b.len > 0;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, (char)c);
        }
    }
    free(tt);
    if (!b.len) sb_append(&b, s->id ? s->id : "");
    return sb_detach(&b);
}

typedef VEC(int) ranges_t; /* [start, end) byte pairs */

/* tokenHits: every occurrence of every token, sorted and merged */
static void token_hits(const char *text, const strvec_t *tokens, ranges_t *out) {
    out->n = 0;
    char *lower = lower_dup(text);
    VEC(int) raw = {0};
    for (size_t t = 0; t < tokens->n; t++) {
        size_t tl = strlen(tokens->v[t]);
        if (!tl) continue;
        for (const char *p = strstr(lower, tokens->v[t]); p; p = strstr(p + tl, tokens->v[t])) {
            vec_push(&raw, (int)(p - lower));
            vec_push(&raw, (int)(p - lower + (long)tl));
        }
    }
    for (size_t i = 0; i + 2 < raw.n + 1 && i < raw.n; i += 2) /* insertion sort by start */
        for (size_t j = i; j >= 2 && raw.v[j] < raw.v[j - 2]; j -= 2) {
            int s0 = raw.v[j], e0 = raw.v[j + 1];
            raw.v[j] = raw.v[j - 2], raw.v[j + 1] = raw.v[j - 1];
            raw.v[j - 2] = s0, raw.v[j - 1] = e0;
        }
    for (size_t i = 0; i < raw.n; i += 2) {
        if (out->n && raw.v[i] <= out->v[out->n - 1]) out->v[out->n - 1] = MAX(out->v[out->n - 1], raw.v[i + 1]);
        else {
            vec_push(out, raw.v[i]);
            vec_push(out, raw.v[i + 1]);
        }
    }
    vec_free(&raw);
    free(lower);
}

/* highlightRanges(text, hits, "accent strong") inside a run drawn with `base` (0 = none) */
static char *highlight(const char *text, const ranges_t *hits, int base) {
    sb_t b = SB_INIT;
    size_t len = strlen(text);
    int pos = 0;
    for (size_t i = 0; i + 1 < hits->n; i += 2) {
        int st = hits->v[i], en = MIN(hits->v[i + 1], (int)len);
        if (st >= (int)len) break;
        if (st > pos) {
            char *seg = xstrndup(text + pos, (size_t)(st - pos)), *c = base ? S(base, seg) : xstrdup(seg);
            sb_append(&b, c);
            free(seg), free(c);
        }
        char *hs = xstrndup(text + MAX(st, pos), (size_t)(en - MAX(st, pos))), *h = S(TUI_TC_ACCENT, hs), *hb = tui_bold(h);
        sb_append(&b, hb);
        free(hs), free(h), free(hb);
        pos = en;
    }
    if (pos < (int)len) {
        char *c = base ? S(base, text + pos) : xstrdup(text + pos);
        sb_append(&b, c);
        free(c);
    }
    return sb_detach(&b);
}

/* mark: narrow sheets still show the hit that explains a result, even when its context gets cut */
static char *mark(const char *text, int room, const ranges_t *hits, int base) {
    char *marked = highlight(text, hits, base);
    if (!hits->n || room < 2) {
        char *r = tui_truncate_to_width(marked, room, "\xe2\x80\xa6");
        free(marked);
        return r;
    }
    int st = tui_visible_width_n(text, (size_t)hits->v[0]), hw = tui_visible_width_n(text + hits->v[0], (size_t)(hits->v[1] - hits->v[0]));
    if (st + hw >= room) {
        int context = MIN(room / 4, MAX(0, room - hw - 1));
        int from = MAX(0, st - context);
        if (from > 0) {
            char *sl = tui_slice_cols(marked, from, room - 1), *r = xasprintf("\xe2\x80\xa6%s", sl);
            free(sl), free(marked);
            return r;
        }
    }
    char *r = tui_truncate_to_width(marked, room, "\xe2\x80\xa6");
    free(marked);
    return r;
}

/* the row's matching passage while searching (passageFor): the first message around the first literal hit, unless it
 * repeats the label; NULL when none */
static char *passage_for(const sess_view_t *v, const session_info_t *s, const char *label, ranges_t *hits) {
    hits->n = 0;
    const char *q = v->query ? v->query : "";
    if (!v->tokens.n || (strlen(q) == 1 && (unsigned char)q[0] < 0x80) || !s->first_message) return NULL;
    const char *src = s->first_message;
    char *lower = lower_dup(src);
    long hs = -1, he = 0;
    for (size_t t = 0; t < v->tokens.n; t++) {
        const char *at = strstr(lower, v->tokens.v[t]);
        if (at && (hs < 0 || at - lower < hs)) hs = at - lower, he = hs + (long)strlen(v->tokens.v[t]);
    }
    free(lower);
    if (hs < 0) return NULL;
    sb_t b = SB_INIT;
    size_t slen = strlen(src);
    size_t from = 0, to = slen;
    if (utf8_strlen(src) > 110) { /* excerptAround(source, hit, 20) */
        from = hs > 20 ? (size_t)hs - 20 : 0;
        to = MIN(slen, (size_t)MIN(he, hs + 100) + 100);
        while (from > 0 && ((unsigned char)src[from] & 0xC0) == 0x80) from--;
        while (to < slen && ((unsigned char)src[to] & 0xC0) == 0x80) to++;
    }
    bool sp = false;
    if (from > 0) sb_append(&b, "\xe2\x80\xa6");
    size_t lead = b.len;
    for (size_t i = from; i < to; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isspace(c) || c < 0x20 || c == 0x7f) sp = b.len > lead;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, (char)c);
        }
    }
    if (to < slen) sb_append(&b, "\xe2\x80\xa6");
    char *text = sb_detach(&b);
    if (!strcmp(text, label)) {
        free(text);
        return NULL;
    }
    token_hits(text, &v->tokens, hits);
    return text;
}

typedef struct {
    char *label, *detail;
    ranges_t title_hits, detail_hits;
} srow_t;

static void srow_free(srow_t *r) {
    free(r->label), free(r->detail);
    vec_free(&r->title_hits);
    vec_free(&r->detail_hits);
}

static void srow_make(const sess_view_t *v, size_t i, srow_t *r) {
    memset(r, 0, sizeof *r);
    const session_info_t *s = &v->all.v[v->vis.v[i]];
    r->label = session_label(s);
    token_hits(r->label, &v->tokens, &r->title_hits);
    r->detail = passage_for(v, s, r->label, &r->detail_hits);
}

static const char *heading_at(const sess_view_t *v, size_t i) { return i < v->nheadings ? v->headings[i] : NULL; }

/* listRows of styles/pickers/sessions.ts (omp 96c2c95b6c): compact titles with a trailing age and size, an optional
 * search passage, and in the all-projects scope the rows nest under their folder headings */
static void sess_list_lines(sess_view_t *v, int width, int budget, strvec_t *out) {
    /* after a delete omp's search Input loses the terminal cursor and paints its own cell */
    char *in = v->fake_cursor ? xasprintf("> %s\x1b[7m \x1b[27m", v->query ? v->query : "")
                              : xasprintf("> %s" TUI_CURSOR_MARKER, v->query ? v->query : "");
    strvec_push_own(out, in);
    strvec_push(out, "");
    if (!v->vis.n) {
        char *m;
        if ((v->query && *v->query) || v->all_projects) {
            m = S(TUI_TC_MUTED, "No matching sessions");
        } else {
            char *k = ui_key_hint("tab");
            char *t = xasprintf("No sessions in current folder. Press %s to view all.", k);
            m = S(TUI_TC_MUTED, t);
            free(t);
            free(k);
        }
        strvec_push_own(out, tui_truncate_to_width(m, width, NULL));
        free(m);
        return;
    }
    size_t n = v->vis.n;
    budget = MAX(1, budget);
    bool groups = v->all_projects && budget >= 2;
    bool details = budget >= (groups ? 3 : 2);
    srow_t *rows_cache = xcalloc(n, sizeof *rows_cache);
    bool *made = xcalloc(n, sizeof *made);
#define AT(i) (made[i] ? &rows_cache[i] : (srow_make(v, (i), &rows_cache[i]), made[i] = true, &rows_cache[i]))
#define HEIGHT(i) (1 + (details && AT(i)->detail ? 1 : 0) + (groups && heading_at(v, (i)) ? 1 : 0))
#define STICKY(i) (groups && !heading_at(v, (i)) ? 1 : 0)
    /* sessionWindow: whole sessions around the selection; a fresh list centres it, later the window moves only as far
     * as the selection needs */
    char *key = xasprintf("%d\x1f%s\x1f%d", v->all_projects, v->query ? v->query : "", groups);
    bool keep = v->scroll_key && !strcmp(v->scroll_key, key) && v->scroll_start >= 0;
    size_t sel = v->sel, start = sel, end = sel + 1;
    int used = HEIGHT(sel);
    size_t stop = keep ? MIN((size_t)v->scroll_start, sel) : 0;
    int limit = keep ? budget : (budget + used + STICKY(start)) / 2;
    while (start > stop && used + HEIGHT(start - 1) + STICKY(start - 1) <= limit) used += HEIGHT(start - 1), start--;
    while (end < n && used + HEIGHT(end) + STICKY(start) <= budget) used += HEIGHT(end), end++;
    while (start > 0 && used + HEIGHT(start - 1) + STICKY(start - 1) <= budget) used += HEIGHT(start - 1), start--;
    /* keep the project name in view when its first sessions scroll off */
    size_t first_group = start;
    if (groups)
        while (first_group > 0 && !heading_at(v, first_group)) {
            if (keep && v->first_group >= 0 && first_group >= (size_t)v->first_group && first_group <= (size_t)v->scroll_start) {
                first_group = (size_t)v->first_group;
                break;
            }
            first_group--;
        }
    v->scroll_start = (long)start;
    v->first_group = (int)first_group;
    free(v->scroll_key);
    v->scroll_key = key;
    bool overflow = start > 0 || end < n;
    int rw = MAX(0, width - (overflow ? 1 : 0));
    const char *indent = groups ? "  " : "";
    int gutter = (int)strlen(indent) + 2;
    const char *cur_path = v->u->app->session ? v->u->app->session->file : NULL;
    strvec_t rows = {0};
    for (size_t i = start; i < end; i++) {
        const char *group = groups ? heading_at(v, i == start ? first_group : i) : NULL;
        if (group) {
            char *g = tui_truncate_to_width(group, rw, "\xe2\x80\xa6"), *gm = S(TUI_TC_MUTED, g), *gb = tui_bold(gm);
            strvec_push_own(&rows, gb);
            free(g), free(gm);
        }
        const session_info_t *s = &v->all.v[v->vis.v[i]];
        srow_t *r = AT(i);
        char *cursym = xasprintf("%s ", tui_sym("nav.cursor"));
        char *lead = i == sel ? S(TUI_TC_ACCENT, cursym) : xstrdup("  ");
        free(cursym);
        char *pinc = is_pinned(v, s->id) ? S(TUI_TC_ACCENT, tui_sym("icon.pin")) : NULL;
        char *pin = pinc ? xasprintf("%s ", pinc) : xstrdup("");
        free(pinc);
        sb_t badges = SB_INIT;
        if (cur_path && s->path && !strcmp(cur_path, s->path)) {
            char *c = S(TUI_TC_ACCENT, "current");
            sb_appendf(&badges, " %s", c);
            free(c);
        }
        if (v->forked[v->vis.v[i]]) {
            char *t2 = xasprintf("%s fork", tui_sym("icon.branch")), *c = S(TUI_TC_DIM, t2);
            sb_appendf(&badges, " %s", c);
            free(c), free(t2);
        }
        static const struct {
            int slot;
            const char *sym, *label;
        } STATUS[] = {{0, NULL, NULL},
                      {0, NULL, NULL}, /* a finished session shows no status */
                      {TUI_TC_WARNING, "status.warning", "interrupted"},
                      {TUI_TC_MUTED, "status.aborted", "aborted"},
                      {TUI_TC_ERROR, "status.error", "error"},
                      {TUI_TC_ACCENT, "status.pending", "pending"}};
        int stv = v->status[v->vis.v[i]];
        if (stv > ST_COMPLETE) {
            char *t2 = xasprintf("%s %s", tui_sym(STATUS[stv].sym), STATUS[stv].label), *c = S(STATUS[stv].slot, t2);
            sb_appendf(&badges, " %s", c);
            free(c), free(t2);
        }
        struct stat st;
        int64_t size = s->path && stat(s->path, &st) == 0 ? (int64_t)st.st_size : 0;
        char age[16];
        ui_picker_age(s->mtime_ms, age, sizeof age);
        char *bytes = format_bytes(size), *meta = xasprintf("%s  %s", age, bytes);
        const char *trail = tui_visible_width(meta) + gutter + 8 <= rw ? meta : bytes;
        bool facts = tui_visible_width(trail) + gutter + 4 <= rw;
        int main_w = rw - (facts ? tui_visible_width(trail) + 1 : 0);
        int title_w = MAX(4, main_w - gutter - tui_visible_width(pin) - tui_visible_width(sb_cstr(&badges)));
        char *tm = mark(r->label, title_w, &r->title_hits, 0), *title = tui_bold(tm);
        char *main_row = xasprintf("%s%s%s%s%s", indent, lead, pin, title, sb_cstr(&badges));
        if (facts) {
            char *tr = tui_truncate_to_width(main_row, main_w, ""), *pad = tui_pad_to_width(tr, main_w), *dt = S(TUI_TC_DIM, trail);
            strvec_push_own(&rows, xasprintf("%s %s", pad, dt));
            free(tr), free(pad), free(dt);
        } else strvec_push_own(&rows, tui_truncate_to_width(main_row, rw, "\xe2\x80\xa6"));
        if (details && r->detail) {
            char *d = mark(r->detail, rw - gutter, &r->detail_hits, TUI_TC_DIM);
            strvec_push_own(&rows, xasprintf("%s  %s", indent, d));
            free(d);
        }
        free(tm), free(title), free(main_row), free(meta), free(bytes), free(lead), free(pin);
        sb_free(&badges);
    }
    for (size_t i = 0; i < n; i++)
        if (made[i]) srow_free(&rows_cache[i]);
    free(rows_cache), free(made);
#undef AT
#undef HEIGHT
#undef STICKY
    if (!overflow) {
        for (size_t r = 0; r < rows.n; r++) strvec_push(out, rows.v[r]);
        strvec_free(&rows);
        return;
    }
    /* scrollColumn: a thumb proportional to the visible session count */
    int h = (int)rows.n, shown = (int)(end - start);
    int size = MAX(1, (h * shown) / (int)n), travel = h - size;
    int top = (int)lround((double)start / (double)(n - (size_t)shown) * travel);
    for (int r = 0; r < h; r++) {
        char *fit = ui_fit_line(rows.v[r], rw);
        bool thumb = r >= top && r < top + size;
        char *b = S(thumb ? TUI_TC_ACCENT : TUI_TC_MUTED, thumb ? "\xe2\x96\x88" : "\xe2\x94\x82");
        strvec_push_own(out, xasprintf("%s%s", fit, b));
        free(fit);
        free(b);
    }
    strvec_free(&rows);
}

/* HookSelectorComponent("Delete session?\n<name>", ["Yes", "No"]) in the list's place */
static void delete_dialog_lines(sess_view_t *v, int width, strvec_t *out) {
    const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
    char *name;
    if (s->title && *s->title) name = xstrdup(s->title);
    else if (s->first_message && *s->first_message) {
        name = xstrdup(s->first_message);
        size_t cut = 0, cps = 0;
        while (name[cut] && cps < 40) {
            cut++;
            while (name[cut] && ((unsigned char)name[cut] & 0xC0) == 0x80) cut++;
            cps++;
        }
        name[cut] = 0;
    } else name = xstrdup(s->id ? s->id : "");
    int inner = MAX(1, width - 4);
    strvec_t body = {0};
    strvec_push(&body, "");
    char *nm = S(TUI_TC_ACCENT, name);
    ui_push_text(&body, nm, inner);
    free(nm);
    strvec_push(&body, "");
    static const char *const OPTS[2] = {"Yes", "No"};
    for (int i = 0; i < 2; i++) {
        if (i == v->choice) {
            char *c = xasprintf("%s %s", tui_sym("nav.cursor"), OPTS[i]), *ca = S(TUI_TC_ACCENT, c);
            char *row = xasprintf(" %s", ca), *pad = tui_pad_to_width(row, inner);
            strvec_push_own(&body, tui_bgs(NULL, TUI_TC_SELECTED_BG, pad));
            free(c);
            free(ca);
            free(row);
            free(pad);
        } else strvec_push_own(&body, xasprintf("   %s", OPTS[i]));
    }
    strvec_push(&body, "");
    char *ud = ui_key_hint("up"), *dd = ui_key_hint("down"), *e = ui_key_hint("enter"), *esc = ui_key_hint("escape");
    char *h = xasprintf("%s/%s navigate  %s select  %s cancel", ud, dd, e, esc);
    strvec_push_own(&body, S(TUI_TC_DIM, h));
    strvec_push(&body, "");
    strvec_push_own(out, ui_box_top(width, "Delete session?"));
    for (size_t i = 0; i < body.n; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    strvec_push_own(out, ui_box_bottom(width));
    strvec_free(&body);
    free(h);
    free(ud);
    free(dd);
    free(e);
    free(esc);
    free(name);
}

/* OverlayPanel("Rename Session") hosting the "Rename session" TextFormField */
static void rename_dialog_lines(sess_view_t *v, int width, strvec_t *out) {
    int inner = MAX(1, width - 4);
    strvec_push_own(out, ui_box_top(width, "Rename Session"));
    char *l = S(TUI_TC_ACCENT, "Rename session"), *lb = tui_bold(l);
    strvec_push_own(out, ui_box_row(lb, width));
    strvec_push_own(out, ui_box_row("", width));
    /* Input: "> " prompt, text, inverse cursor cell, scrolled to keep the cursor visible */
    const char *t = sb_cstr(&v->rename);
    int avail = MAX(1, inner - 2);
    int tw = tui_visible_width(t);
    char *vis = tw + 1 > avail ? tui_slice_cols(t, tw + 1 - avail, avail) : xstrdup(t);
    char *line = xasprintf("> %s\x1b[7m \x1b[27m", vis);
    strvec_push_own(out, ui_box_row(line, width));
    strvec_push_own(out, ui_box_row("", width));
    strvec_push_own(out, ui_box_bottom(width));
    free(line);
    free(vis);
    free(l);
    free(lb);
}

static void sess_render(tui_component_t *c, int width, strvec_t *out) {
    sess_view_t *v = (sess_view_t *)c;
    int rows = MAX(8, tui_term(v->u->tui)->rows);
    int inner = MAX(1, width - 4);
    char *title = xasprintf("Resume Session (%s)", v->all_projects ? "all projects" : "current folder");
    strvec_t lines = {0};
    strvec_push_own(&lines, ui_box_top(width, title));
    free(title);
    strvec_push_own(&lines, ui_box_row("", width));
    strvec_t body = {0};
    if (v->error) { /* #showError: an error line and a spacer above the content */
        char *t = tui_replace_tabs(v->error), *e = xasprintf("Error: %s", t), *es = S(TUI_TC_ERROR, e);
        ui_push_text(&body, es, inner);
        strvec_push(&body, "");
        free(t);
        free(e);
        free(es);
    }
    if (v->mode == 1) delete_dialog_lines(v, inner, &body);
    else if (v->mode == 2) rename_dialog_lines(v, inner, &body);
    /* list budget: terminal rows - top - spacer - search/blank - footer(4) */
    else sess_list_lines(v, inner, rows - 1 - 1 - 2 - 4 - (int)body.n, &body);
    for (size_t i = 0; i < body.n; i++) strvec_push_own(&lines, ui_box_row(body.v[i], width));
    strvec_free(&body);
    int target = rows - 4;
    while ((int)lines.n > target) free(lines.v[--lines.n]);
    while ((int)lines.n < target) strvec_push_own(&lines, ui_box_row("", width));
    char *e = ui_key_hint("enter"), *tab = ui_key_hint("tab"), *esc = ui_key_hint("escape");
    char *dk = ui_editor_keys("app.session.delete"), *f2 = ui_key_hint("f2");
    char *del = *dk ? xasprintf("%s delete \xc2\xb7 ", dk) : xstrdup("");
    const session_info_t *cur = v->vis.n ? &v->all.v[v->vis.v[v->sel]] : NULL;
    bool unpin = cur && is_pinned(v, cur->id);
    char *pk = ui_editor_key(unpin ? "app.session.unpin" : "app.session.pin");
    char *hint = xasprintf("[%s%s rename \xc2\xb7 %s %s \xc2\xb7 %s select \xc2\xb7 %s %s \xc2\xb7 %s cancel]", del, f2, pk,
                           unpin ? "unpin" : "pin", e, tab, v->all_projects ? "current folder" : "all projects", esc);
    free(dk);
    free(del);
    free(f2);
    free(pk);
    char *hm = S(TUI_TC_MUTED, hint);
    strvec_push_own(&lines, ui_box_row("", width));
    strvec_push_own(&lines, ui_box_row(hm, width));
    strvec_push_own(&lines, ui_box_row("", width));
    strvec_push_own(&lines, ui_box_bottom(width));
    free(hm);
    free(hint);
    free(e);
    free(tab);
    free(esc);
    for (size_t i = 0; i < lines.n; i++) strvec_push(out, lines.v[i]);
    strvec_free(&lines);
}

static void sess_close(sess_view_t *v) {
    ui_t *u = v->u;
    tui_overlay_hide(u->tui, &v->base);
    tui_alt_screen(u->tui, false);
    /* a prompt that asked for the keys while the page was open has them now */
    if (!tui_focus(u->tui) || tui_focus(u->tui) == &u->editor->base) ui_focus_editor_area(u);
    tui_component_destroy(&v->base);
}

static void delete_selected(sess_view_t *v) {
    const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
    char *path = xstrdup(s->path);
    ui_t *u = v->u;
    const char *cur = u->app->session ? u->app->session->file : NULL;
    if (cur && !strcmp(cur, path)) { /* #detachActiveSessionBeforeDeletion: move to a fresh session */
        app_new_session(u->app);
        tui_container_clear(u->chat);
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        free(v->error);
        v->error = xasprintf("Failed to delete session: %s", strerror(errno));
    } else {
        if (str_ends(path, ".jsonl")) {
            char *art = xstrndup(path, strlen(path) - 6);
            fs_rm_rf(art);
            free(art);
        }
        size_t keep = v->sel;
        strvec_push(&v->deleted, path);
        size_t row = v->vis.v[v->sel];
        session_list_remove(&v->all, row);
        memmove(&v->status[row], &v->status[row + 1], (v->all.n - row) * sizeof v->status[0]);
        memmove(&v->forked[row], &v->forked[row + 1], (v->all.n - row) * sizeof v->forked[0]);
        sess_refilter(v);
        if (v->vis.n) v->sel = MIN(keep, v->vis.n - 1);
    }
    free(path);
}

static void rename_selected(sess_view_t *v) {
    char *title = str_trim(sb_cstr(&v->rename));
    v->mode = 0;
    if (!*title) { /* empty submit: cancel */
        free(title);
        return;
    }
    const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
    ui_t *u = v->u;
    const char *cur = u->app->session ? u->app->session->file : NULL;
    bool ok = false;
    if (cur && !strcmp(cur, s->path)) {
        session_set_title(u->app->session, title, "user");
        ok = true;
    } else {
        char *err = NULL;
        session_t *ss = session_open(s->path, &err);
        if (ss) {
            session_set_title(ss, title, "user");
            session_free(ss);
            ok = true;
        }
        free(err);
    }
    if (!ok) {
        free(v->error);
        v->error = xstrdup("Failed to rename session: it is currently in use or no longer available");
    } else {
        session_info_t *e = &v->all.v[v->vis.v[v->sel]];
        free(e->title);
        e->title = xstrdup(title);
        if (!v->renamed) v->renamed = json_obj();
        json_set_str(v->renamed, e->path, title);
    }
    free(title);
}

static bool sess_key(tui_component_t *c, const tui_key_t *k) {
    sess_view_t *v = (sess_view_t *)c;
    if (v->mode == 1) {
        if (tui_kb(k, "tui.select.up") || tui_kb(k, "tui.select.down")) v->choice = 1 - v->choice;
        else if (tui_kb(k, "tui.select.cancel")) v->mode = 0;
        else if (tui_key_matches(k, "enter")) {
            v->mode = 0;
            free(v->error);
            v->error = NULL;
            if (v->choice == 0) {
                delete_selected(v);
                v->fake_cursor = true;
            }
        }
        tui_component_request_render(c);
        return true;
    }
    if (v->mode == 2) {
        const char *txt = tui_key_text(k);
        if (tui_kb(k, "tui.select.cancel")) v->mode = 0;
        else if (tui_key_matches(k, "enter")) {
            free(v->error);
            v->error = NULL;
            rename_selected(v);
        } else if (tui_kb(k, "tui.editor.deleteCharBackward")) {
            size_t i = v->rename.len;
            while (i > 0 && ((unsigned char)v->rename.s[--i] & 0xC0) == 0x80) {
            }
            sb_truncate(&v->rename, i);
        } else if (tui_kb(k, "tui.editor.deleteToLineStart")) sb_clear(&v->rename);
        else if (k->kind == TUI_KEY_PASTE && k->text) sb_append(&v->rename, k->text);
        else if (k->kind == TUI_KEY_CHAR && txt && *txt && !(k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER)))
            sb_append(&v->rename, txt);
        tui_component_request_render(c);
        return true;
    }
    if (tui_kb(k, "tui.select.cancel")) {
        ui_t *u = v->u;
        sess_close(v);
        ix_startup_picker_closed(u, false); /* `omc --resume` with no session chosen quits */
        return true;
    }
    long n = (long)v->vis.n;
    /* app.session.delete (Backspace or Delete): a bound key that also deletes backward in the search keeps editing a
     * typed query; checked before the search so a binding such as Ctrl+D wins over its forward delete */
    if (n && tui_kb(k, "app.session.delete") &&
        (!(v->query && *v->query) ||
         !(tui_kb(k, "tui.editor.deleteCharBackward") || tui_kb(k, "tui.editor.deleteWordBackward") ||
           tui_kb(k, "tui.editor.deleteToLineStart")))) {
        v->mode = 1;
        v->choice = 0;
        tui_component_request_render(c);
        return true;
    }
    if (n && tui_key_matches(k, "f2")) {
        const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
        sb_clear(&v->rename);
        sb_append(&v->rename, s->title ? s->title : "");
        v->mode = 2;
        tui_component_request_render(c);
        return true;
    }
    if (n && (tui_kb(k, "app.session.pin") || tui_kb(k, "app.session.unpin"))) {
        const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
        bool want = tui_kb(k, "app.session.pin");
        if (s->id && want != is_pinned(v, s->id)) {
            char *id = xstrdup(s->id);
            pins_load(v);
            if (want) {
                if (!strvec_contains(&v->pins, id)) strvec_push(&v->pins, id);
            } else {
                for (size_t i = 0; i < v->pins.n; i++)
                    if (!strcmp(v->pins.v[i], id)) {
                        free(v->pins.v[i]);
                        memmove(&v->pins.v[i], &v->pins.v[i + 1], (v->pins.n - i - 1) * sizeof *v->pins.v);
                        v->pins.n--;
                        break;
                    }
            }
            free(v->error);
            v->error = pins_save(v);
            session_pins_sync(); /* applySessionPin */
            sess_refilter(v);
            for (size_t i = 0; i < v->vis.n; i++) /* the cursor follows the session */
                if (str_eq(v->all.v[v->vis.v[i]].id, id)) v->sel = i;
            free(id);
        }
        tui_component_request_render(c);
        return true;
    }
    if (tui_kb(k, "tui.select.up") && n) v->sel = (size_t)(((long)v->sel - 1 + n) % n);
    else if (tui_kb(k, "tui.select.down") && n) v->sel = (size_t)(((long)v->sel + 1) % n);
    else if (tui_key_matches(k, "tab")) {
        v->all_projects = !v->all_projects;
        sess_load(v);
    } else if (tui_key_matches(k, "enter")) {
        if (!n) return true;
        char *path = xstrdup(v->all.v[v->vis.v[v->sel]].path);
        ui_t *u = v->u;
        sess_close(v);
        ix_startup_picker_closed(u, true);
        ui_resume_session(u, path);
        free(path);
        return true;
    } else {
        const char *before = v->query ? v->query : "";
        const char *txt = tui_key_text(k);
        char *next = NULL;
        if (k->kind == TUI_KEY_CHAR && txt && *txt) next = xasprintf("%s%s", before, txt);
        else if (tui_kb(k, "tui.editor.deleteCharBackward") && *before) {
            size_t i = strlen(before) - 1;
            while (i > 0 && ((unsigned char)before[i] & 0xC0) == 0x80) i--;
            next = xstrndup(before, i);
        } else if (tui_kb(k, "tui.editor.deleteToLineStart")) next = xstrdup("");
        if (next) {
            if (strcmp(next, before)) v->scroll_start = -1;
            free(v->query);
            v->query = next;
            sess_refilter(v);
        }
    }
    tui_component_request_render(c);
    return true;
}

static void sess_destroy(tui_component_t *c) {
    sess_view_t *v = (sess_view_t *)c;
    if (g_sess_view == v) g_sess_view = NULL;
    strvec_free(&v->deleted);
    json_free(v->renamed);
    session_list_free(&v->all);
    free(v->status);
    free(v->forked);
    strvec_free(&v->pins);
    sb_free(&v->rename);
    free(v->error);
    vec_free(&v->vis);
    free(v->query);
    headings_free(v);
    strvec_free(&v->tokens);
    free(v->scroll_key);
    free(v);
}

static const tui_component_vt SESS_VT = {"session-selector", sess_render, sess_key, NULL, sess_destroy};

void ui_overlay_session(ui_t *u) {
    sess_view_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &SESS_VT);
    v->u = u;
    pins_load(v);
    g_sess_view = v;
    sess_load(v);
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, &v->base, &o);
    tui_overlay_block_under(u->tui, &v->base); /* blockUnderlyingFocus (omp 61384081d3) */
}
