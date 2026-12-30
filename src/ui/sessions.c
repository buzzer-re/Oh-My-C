/* sessions.c - /resume session selector (port of omp overlays/session-selector.ts, styles/pickers/sessions.ts):
 * fullscreen "Resume Session (current folder)" panel with a search field, compact session rows (title, badges, age
 * and size trailing; a detail line under it: the session's folder across projects, then any search passage), pinned
 * sessions first (📌, <agent>/session-pins.json, Alt+K / Alt+Shift+K), Delete/Backspace-on-empty
 * deletes after a "Delete session?" confirmation, F2 renames in a "Rename Session" panel, Tab
 * toggles all projects, Enter resumes, Esc cancels. Outside a search, automatic forks (rewind, edit, retry) fold into
 * one row per family; Alt+E unfolds the selected family into its conversation tree (omp dbafb047bc, 31c194f115). A Tern terminal
 * draws the same state as a picker (overlays/session_selector.c). */
#include "ui/sessions.h"
#include "ui/signals.h"

#include "core/fs.h"

#include <ctype.h>

#include <math.h>
#include <strings.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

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
bool sess_pinned(const sess_view_t *v, size_t i) { return is_pinned(v, v->all.v[i].id); }

const session_info_t *sess_selected(const sess_view_t *v) { return v->sel < v->vis.n ? &v->all.v[v->vis.v[v->sel]] : NULL; }
size_t sess_family(const sess_view_t *v, size_t i) { return i < v->fam.n ? v->fam.root[i] : SESS_NONE; }

size_t sess_index_of(const sess_view_t *v, const char *path) {
    for (size_t i = 0; path && i < v->all.n; i++)
        if (str_eq(v->all.v[i].path, path)) return i;
    return SESS_NONE;
}

size_t sess_asked(const sess_view_t *v) {
    for (size_t i = 0; v->asked && i < v->all.n; i++)
        if (str_eq(v->all.v[i].path, v->asked) && str_eq(v->all.v[i].link, v->asked_link)) return i;
    return SESS_NONE;
}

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

/* deriveSessionTail: the lifecycle status from the last message in the tail window, the `provider/model` of the
 * newest assistant reply there (one without an identity leaves it unknown: nothing older stands in), and the last
 * prompt with the text of its reply (one-line excerpts; a pending prompt has no reply) */
static void scan_session(const char *path, smeta_t *m) {
    memset(m, 0, sizeof *m);
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return;
    const long TAIL = 256 * 1024;
    fseek(f, 0, SEEK_END);
    long size = ftell(f), off = size > TAIL ? size - TAIL : 0;
    fseek(f, off, SEEK_SET);
    char *buf = xmalloc((size_t)(size - off) + 1);
    size_t n = fread(buf, 1, (size_t)(size - off), f);
    buf[n] = 0;
    fclose(f);
    strvec_t lines = str_split_lines(buf, n);
    bool status_found = false, model_found = false;
    for (size_t i = lines.n; i-- > 0;) {
        const char *l = lines.v[i];
        if (l[0] != '{') continue;
        /* past the newest reply only the last prompt (and a text reply, when the newest had none) is wanted */
        if (model_found && !strstr(l, "\"role\":\"user\"") && (m->last_reply || !strstr(l, "\"role\":\"assistant\"")))
            continue;
        json_t *e = json_parse_str(l);
        const json_t *msg = str_eq(json_get_str(e, "type"), "message") ? json_get_obj(e, "message") : NULL;
        const char *role = json_get_str(msg, "role");
        bool stop = false;
        if (msg && !status_found) {
            m->status = status_of_message(msg);
            status_found = true;
        }
        if (msg && str_eq(role, "user")) {
            if (!m->last_prompt) m->last_prompt = ct_excerpt(json_get(msg, "content"));
            stop = m->last_prompt && model_found;
        } else if (msg && str_eq(role, "assistant")) {
            if (!m->last_prompt && !m->last_reply) m->last_reply = ct_excerpt(json_get(msg, "content"));
            if (!model_found) {
                model_found = true;
                const char *prov = json_get_str(msg, "provider"), *model = json_get_str(msg, "model");
                if (prov && *prov && model && *model) { /* controls and line breaks out of the label */
                    char *pm = xasprintf("%s/%s", prov, model);
                    json_t *label = json_str(pm);
                    m->model = ct_excerpt(label);
                    json_free(label);
                    free(pm);
                }
                stop = m->last_prompt != NULL;
            }
        }
        json_free(e);
        if (stop) break;
    }
    strvec_free(&lines);
    free(buf);
}

/* the title changed, or the row goes */
static void meta_forget(smeta_t *m) {
    free(m->haystack);
    tui_fuzzy_text_free(m->fuzzy);
    m->haystack = NULL;
    m->fuzzy = NULL;
}

static void meta_clear(smeta_t *m) {
    meta_forget(m);
    free(m->model), free(m->last_prompt), free(m->last_reply), free(m->text);
    memset(m, 0, sizeof *m);
}

static void meta_free(smeta_t *m, size_t n) {
    for (size_t i = 0; m && i < n; i++) meta_clear(&m[i]);
    free(m);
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

static const char *haystack(sess_view_t *v, size_t i) {
    smeta_t *m = &v->meta[i];
    if (m->haystack) return m->haystack;
    const session_info_t *e = &v->all.v[i];
    char *t = xasprintf("%s %s %s %s %s %s", e->id ? e->id : "", e->title ? e->title : "", e->cwd ? e->cwd : "",
                        m->text ? m->text : e->first_message ? e->first_message : "", m->model ? m->model : "", e->path ? e->path : "");
    m->haystack = lower_dup(t);
    free(t);
    return m->haystack;
}

/* the title, cwd and head of the first message (FUZZY_HEAD_CHARS) */
static char *fuzzy_text(const session_info_t *e) {
    const char *first = e->first_message ? e->first_message : "";
    char *head = xstrndup(first, MIN(strlen(first), (size_t)240));
    char *t = xasprintf("%s %s %s", e->title ? e->title : "", e->cwd ? e->cwd : "", head);
    free(head);
    return t;
}

typedef struct {
    size_t i;
    double score;
    int64_t mtime;
} guess_t;

static int cmp_guess(const void *a, const void *b) {
    const guess_t *x = a, *y = b;
    if (x->score != y->score) return x->score < y->score ? -1 : 1;
    if (x->mtime != y->mtime) return x->mtime > y->mtime ? -1 : 1;
    return (x->i > y->i) - (x->i < y->i);
}

/* fuzzyMatches: every word has to match and none only by scattered letters; best first, then newest first. Appends to `out`. */
static void guesses(sess_view_t *v, const sess_rows_t *misses, sess_rows_t *out) {
    VEC(guess_t) found = {0};
    VEC(tui_fuzzy_query_t *) words = {0};
    for (size_t w = 0; w < v->tokens.n; w++) vec_push(&words, tui_fuzzy_query_new(v->tokens.v[w]));
    for (size_t k = 0; k < misses->n; k++) {
        size_t i = misses->v[k];
        smeta_t *m = &v->meta[i];
        if (!m->fuzzy) {
            char *t = fuzzy_text(&v->all.v[i]);
            m->fuzzy = tui_fuzzy_text_new(t);
            free(t);
        }
        guess_t g = {i, 0, v->all.v[i].mtime_ms};
        double worst = -INFINITY, score;
        size_t w = 0;
        for (; w < words.n && tui_fuzzy_query_match_text(words.v[w], m->fuzzy, &score); w++) g.score += score, worst = MAX(worst, score);
        if (w == words.n && worst < -20) vec_push(&found, g); /* MIN_PURE_FUZZY_TOKEN_SCORE */
    }
    if (found.n) xqsort(found.v, found.n, sizeof *found.v, cmp_guess);
    for (size_t k = 0; k < found.n; k++) vec_push(out, found.v[k].i);
    for (size_t w = 0; w < words.n; w++) tui_fuzzy_query_free(words.v[w]);
    vec_free(&words);
    vec_free(&found);
}

/* SessionSearch (omp 96c2c95b6c): literal token matches over the session's text in three recency tiers (exact title,
 * title, other text), then fuzzy matches of the rest; pinned sessions first. omc's rows carry no full message text or
 * prompt-history excerpts, so the text is the id, title, cwd, first message and path. In a Tern terminal the fuzzy ones come
 * once typing pauses (`fuzzy`), as in omp. */
static void refilter(sess_view_t *v, bool fuzzy) {
    v->vis.n = 0;
    strvec_free(&v->tokens);
    char *lq = lower_dup(ui_input_value(&v->search));
    for (char *w = strtok(lq, " \t\r\n"); w; w = strtok(NULL, " \t\r\n")) strvec_push(&v->tokens, w);
    free(lq);
    size_t n = v->all.n;
    sess_rows_t ranked = {0};
    if (!v->tokens.n) {
        for (size_t i = 0; i < n; i++) vec_push(&ranked, i);
    } else {
        char *phrase = strvec_join(&v->tokens, " ");
        sess_rows_t exact = {0}, titles = {0}, literal = {0}, misses = {0};
        for (size_t i = 0; i < n; i++) {
            const session_info_t *e = &v->all.v[i];
            if (!has_all_tokens(haystack(v, i), &v->tokens)) {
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
        if (tui_native_rendering()) {
            if (fuzzy) guesses(v, &misses, &ranked);
        } else {
            char **texts = xcalloc(misses.n ? misses.n : 1, sizeof *texts);
            for (size_t k = 0; k < misses.n; k++) texts[k] = fuzzy_text(&v->all.v[misses.v[k]]);
            size_t *idx = xmalloc((misses.n ? misses.n : 1) * sizeof *idx);
            size_t m = misses.n ? tui_fuzzy_rank(ui_input_value(&v->search), (const char *const *)texts, misses.n, idx) : 0;
            for (size_t k = 0; k < m; k++) vec_push(&ranked, misses.v[idx[k]]);
            for (size_t k = 0; k < misses.n; k++) free(texts[k]);
            free(texts), free(idx);
        }
        free(phrase);
        vec_free(&exact);
        vec_free(&titles);
        vec_free(&literal);
        vec_free(&misses);
    }
    for (int pass = 0; pass < 2; pass++) /* pinnedFirst, each group in rank order */
        for (size_t i = 0; i < ranked.n; i++)
            if (sess_pinned(v, ranked.v[i]) == (pass == 0)) vec_push(&v->vis, ranked.v[i]);
    vec_free(&ranked);
    /* the unsearched list folds its automatic-fork families; a search lists every session on its own */
    if (v->tokens.n) {
        families_free(&v->fam);
    } else {
        families_fold(v, &v->vis, &v->open, true, &v->fam);
        v->vis.n = 0;
        for (size_t i = 0; i < v->fam.rows.n; i++) vec_push(&v->vis, v->fam.rows.v[i]);
    }
    v->sel = 0;
    sess_native_listed(v);
}

void sess_refilter(sess_view_t *v) { refilter(v, v->fuzzy); }

/* takes `list` and its per-row meta as the view's rows */
static void sess_set_rows(sess_view_t *v, session_list_t list, smeta_t *meta) {
    meta_free(v->meta, v->all.n);
    session_list_free(&v->all);
    if (v->switch_mode) { /* the open session and this folder's own sessions have nothing to switch */
        const char *cur = v->u->app->session ? v->u->app->session->file : NULL;
        size_t w = 0;
        for (size_t i = 0; i < list.n; i++) {
            char *d = path_dirname(list.v[i].path);
            bool drop = str_eq(list.v[i].path, cur) || str_eq(d, v->here_dir);
            free(d);
            if (drop) {
                meta_clear(&meta[i]);
                continue;
            }
            if (w != i) {
                session_info_t t = list.v[w];
                list.v[w] = list.v[i];
                list.v[i] = t;
                meta[w] = meta[i];
                memset(&meta[i], 0, sizeof meta[i]);
            }
            w++;
        }
        while (list.n > w) session_list_remove(&list, list.n - 1);
    }
    v->all = list;
    v->meta = meta;
}

#define PREFIX_BYTES 4096 /* SESSION_LIST_PREFIX_BYTES */

/* allMessagesText: what both sides said in the first bytes of the file */
static char *head_text(const char *path) {
    char head[PREFIX_BYTES + 1];
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    size_t n = fread(head, 1, PREFIX_BYTES, f);
    fclose(f);
    head[n] = 0;
    sb_t b = SB_INIT;
    for (char *line = head, *nl; (nl = strchr(line, '\n')); line = nl + 1) {
        *nl = 0;
        if (!strstr(line, "\"role\":\"user\"") && !strstr(line, "\"role\":\"assistant\"") && !strstr(line, "\"role\": \"")) continue;
        json_t *e = json_parse_str(line);
        const json_t *msg = str_eq(json_get_str(e, "type"), "message") ? json_get_obj(e, "message") : NULL;
        const char *role = json_get_str(msg, "role");
        char *t = str_eq(role, "user") || str_eq(role, "assistant") ? ct_text(json_get(msg, "content")) : NULL;
        if (t && *t) sb_appendf(&b, "%s%s", b.len ? " " : "", t);
        free(t);
        json_free(e);
    }
    return b.len ? sb_detach(&b) : NULL;
}

/* the full listing: prompts, status and untitled sessions (runs off the UI thread once rows are up); `texts`: with what the
 * search of a Tern terminal reads */
static void sess_scan(bool all_projects, const char *dir, bool texts, session_list_t *list, smeta_t **meta) {
    memset(list, 0, sizeof *list);
    if (all_projects) session_list_store(dir, false, list);
    else session_list(dir, list);
    *meta = xcalloc(list->n + 1, sizeof **meta);
    for (size_t i = 0; i < list->n; i++) {
        scan_session(list->v[i].path, &(*meta)[i]);
        if (texts) (*meta)[i].text = head_text(list->v[i].path);
    }
}

typedef struct {
    ui_t *u;
    uint64_t gen;
    bool all_projects, texts;
    char *dir;
    session_list_t list;
    smeta_t *meta;
} sess_job_t;

static void sess_job_free(sess_job_t *j) {
    meta_free(j->meta, j->list.n);
    session_list_free(&j->list);
    free(j->dir);
    free(j);
}

/* deletes and renames made here since `l` was read */
static void apply_edits(const sess_view_t *v, session_list_t *l, smeta_t *meta) {
    size_t w = 0;
    for (size_t i = 0; i < l->n; i++) {
        if (strvec_contains(&v->deleted, l->v[i].path)) continue;
        const char *title = json_get_str(v->renamed, l->v[i].path);
        if (title) {
            free(l->v[i].title);
            l->v[i].title = xstrdup(title);
            meta_forget(&meta[i]);
        }
        if (w != i) {
            meta_clear(&meta[w]); /* a dropped row's */
            meta[w] = meta[i];
            memset(&meta[i], 0, sizeof meta[i]);
        }
        session_info_t tmp = l->v[w];
        l->v[w] = l->v[i];
        l->v[i] = tmp;
        w++;
    }
    for (size_t i = w; i < l->n; i++) meta_clear(&meta[i]);
    while (l->n > w) session_list_remove(l, l->n - 1);
}

/* refreshSessions: swap in the complete listing, keeping the query, the selected session, and deletes and renames made
 * meanwhile; rows arriving above the cursor never move it onto another session */
static void sess_complete(void *p) {
    sess_job_t *j = p;
    sess_view_t *v = g_sess_view;
    if (v && v->other.loaded && v->other.gen == j->gen && v->gen != j->gen) { /* the scope was switched meanwhile */
        meta_free(v->other.meta, v->other.all.n);
        session_list_free(&v->other.all);
        v->other.all = j->list;
        v->other.meta = j->meta;
        memset(&j->list, 0, sizeof j->list);
        j->meta = NULL;
    }
    if (!v || v->gen != j->gen) {
        sess_job_free(j);
        return;
    }
    char *selected = v->vis.n && v->sel < v->vis.n ? xstrdup(v->all.v[v->vis.v[v->sel]].path) : NULL;
    const char *current = v->u->app->session ? v->u->app->session->file : NULL;
    bool listed = sess_index_of(v, current) != SESS_NONE;
    apply_edits(v, &j->list, j->meta);
    sess_set_rows(v, j->list, j->meta);
    memset(&j->list, 0, sizeof j->list);
    j->meta = NULL;
    sess_job_free(j);
    sess_refilter(v);
    if (v->mode && sess_asked(v) == SESS_NONE) v->mode = 0; /* it is gone */
    for (size_t i = 0; selected && !v->best && i < v->vis.n; i++) {
        if (str_eq(v->all.v[v->vis.v[i]].path, selected)) {
            v->sel = i;
            break;
        }
    }
    free(selected);
    /* a session without a title comes with this listing only: as the current one it is where the picker opens */
    if (v->native && !listed && !v->picked && !v->mode && !v->tokens.n && sess_index_of(v, current) != SESS_NONE) sess_native_open(v);
    tui_request_render(v->u->tui);
}

static void *sess_scan_main(void *p) {
    sess_job_t *j = p;
    sess_scan(j->all_projects, j->dir, j->texts, &j->list, &j->meta);
    tui_post(j->u->tui, sess_complete, j);
    return NULL;
}

/* two passes (listSessionsForPicker): rows from the session headers show at once, and the full scan replaces them when it
 * finishes. Preliminary rows are never empty while the full scan has sessions: with nothing titled, the listing waits for
 * the scan. */
static void sess_load(sess_view_t *v) {
    /* `dir`: of the folder, or the store of all projects; both follow `--session-dir` */
    const char *own = v->u->app->opts.session_dir;
    char *dir = v->all_projects ? session_store_of(own) : own ? xstrdup(own) : session_dir_for_cwd(v->u->app->cwd);
    v->scroll_start = -1;
    v->gen = ++g_sess_gen;
    session_list_t titled;
    memset(&titled, 0, sizeof titled);
    if (v->all_projects) session_list_store(dir, true, &titled);
    else session_list_titled(dir, &titled);
    bool started = false;
    if (titled.n) {
        sess_job_t *j = xcalloc(1, sizeof *j);
        j->u = v->u;
        j->gen = v->gen;
        j->all_projects = v->all_projects;
        j->texts = tui_native_rendering();
        j->dir = dir ? xstrdup(dir) : NULL;
        pthread_t th;
        started = pthread_create(&th, NULL, sess_scan_main, j) == 0;
        if (started) pthread_detach(th);
        else sess_job_free(j);
    }
    if (started) {
        sess_set_rows(v, titled, xcalloc(titled.n + 1, sizeof *v->meta));
    } else {
        session_list_free(&titled);
        session_list_t list;
        smeta_t *meta;
        sess_scan(v->all_projects, dir, tui_native_rendering(), &list, &meta);
        sess_set_rows(v, list, meta);
    }
    free(dir);
    sess_refilter(v);
}

/* sessionLabel: the title, else the first message on one line, else the id */
char *sess_label(const session_info_t *s) {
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

/* tokenHits: every occurrence of every token, sorted and merged */
static void token_hits(const char *text, const strvec_t *tokens, sess_hits_t *out) {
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
static char *highlight(const char *text, const sess_hits_t *hits, int base) {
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
static char *mark(const char *text, int room, const sess_hits_t *hits, int base) {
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

/* where the first of the query's words is in `src`; false: none is */
static bool first_hit(const char *src, const strvec_t *tokens, long *from, long *to) {
    char *lower = lower_dup(src);
    *from = -1;
    for (size_t t = 0; t < tokens->n; t++) {
        const char *at = strstr(lower, tokens->v[t]);
        if (at && (*from < 0 || at - lower < *from)) *from = at - lower, *to = *from + (long)strlen(tokens->v[t]);
    }
    free(lower);
    return *from >= 0;
}

/* passageFor: what was said around the first literal hit */
char *sess_passage(const sess_view_t *v, size_t i, const char *label, sess_hits_t *hits) {
    const char *first = v->all.v[i].first_message, *text0 = v->meta[i].text;
    hits->n = 0;
    const char *q = ui_input_value(&v->search), *src = text0 ? text0 : first;
    if (!v->tokens.n || (strlen(q) == 1 && (unsigned char)q[0] < 0x80) || !src) return NULL;
    long hs = -1, he = 0;
    bool leads = first && str_starts(src, first);
    if (!first_hit(src, &v->tokens, &hs, &he)) {
        if (!first || leads || !first_hit(src = first, &v->tokens, &hs, &he)) return NULL;
        leads = true;
    }
    if (leads && src != first) { /* the first message and what follows it are passages of their own */
        long boundary = (long)strlen(first);
        if (hs >= boundary) src += boundary, hs -= boundary, he -= boundary;
        else if (he <= boundary) src = first;
    }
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
    for (size_t k = from; k < to; k++) {
        unsigned char c = (unsigned char)src[k];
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
    sess_hits_t title_hits, detail_hits;
    char *heading, *heading_detail; /* an unfolded family's first row: the family's row as it reads folded */
    const fleaf_t *leaf;            /* its conversation-tree row (borrowed): the splits drawn above it */
    const ct_shape_t *shape;        /* its place in the family's graph (borrowed), NULL none */
} srow_t;

static void srow_free(srow_t *r) {
    free(r->label), free(r->detail), free(r->heading), free(r->heading_detail);
    vec_free(&r->title_hits);
    vec_free(&r->detail_hits);
}

/* familyPassage: a folded family's detail, how many branches it holds and when its newest moved */
char *sess_family_passage(const sess_view_t *v, size_t s, size_t hidden) {
    size_t root = sess_family(v, s), newest = root == SESS_NONE || v->fam.newest[root] == SESS_NONE ? s : v->fam.newest[root];
    char age[16];
    ui_picker_age(v->all.v[newest].mtime_ms, age, sizeof age);
    if (!strcmp(age, "now")) return xasprintf("%zu branches \xc2\xb7 latest just now", hidden + 1);
    return xasprintf("%zu branches \xc2\xb7 latest %s ago", hidden + 1, age);
}

/* exchangePassage: a fork's or family member's last prompt and the start of its reply, the detail line outside a
 * search (its title repeats its parent's; sibling branches differ there). A retry asks its parent's last prompt
 * again, so only its reply tells them apart: it leads alone. */
bool sess_exchange(const sess_view_t *v, size_t s, const char **prompt, const char **reply) {
    const smeta_t *m = &v->meta[s];
    const session_info_t *e = &v->all.v[s];
    if (!m->last_prompt || (!e->parent && sess_family(v, s) == SESS_NONE)) return false;
    const char *parent_prompt = NULL;
    for (size_t i = 0; e->parent && i < v->all.n && !parent_prompt; i++)
        if (str_eq(v->all.v[i].path, e->parent) || str_eq(v->all.v[i].id, e->parent)) parent_prompt = v->meta[i].last_prompt;
    *reply = m->last_reply;
    *prompt = m->last_reply && str_eq(parent_prompt, m->last_prompt) ? NULL : m->last_prompt;
    return true;
}

static char *exchange_passage(const sess_view_t *v, size_t s) {
    const char *prompt, *reply;
    if (!sess_exchange(v, s, &prompt, &reply)) return NULL;
    if (!prompt) return xasprintf("\xe2\x86\x92 %s", reply);
    return reply ? xasprintf("%s \xe2\x86\x92 %s", prompt, reply) : xstrdup(prompt);
}

/* describe: across projects the detail names the session's folder (its recorded cwd, else the folder holding a legacy
 * transcript), then ` · ` and the passage (the search's, else a tree leaf's detail, a folded family's branches, a
 * fork's last exchange), its hits moved along. An unfolded family's member goes by its branch in the family's
 * conversation tree, its first row carrying the family's heading. */
static void srow_make(const sess_view_t *v, size_t i, srow_t *r) {
    memset(r, 0, sizeof *r);
    size_t si = v->vis.v[i];
    const session_info_t *s = &v->all.v[si];
    r->leaf = si < v->fam.n ? v->fam.leaf[si] : NULL;
    r->shape = si < v->fam.n && v->fam.shape[si].cells ? &v->fam.shape[si] : NULL;
    r->label = r->leaf ? tui_replace_tabs(r->leaf->name) : sess_label(s);
    token_hits(r->label, &v->tokens, &r->title_hits);
    r->detail = sess_passage(v, si, r->label, &r->detail_hits);
    size_t hidden = si < v->fam.n ? v->fam.folded[si] : 0;
    if (!r->detail) {
        if (r->leaf) r->detail = r->leaf->detail ? xstrdup(r->leaf->detail) : NULL;
        else if (hidden) r->detail = sess_family_passage(v, si, hidden);
        else r->detail = exchange_passage(v, si);
    }
    if (si < v->fam.n && v->fam.first[si]) {
        size_t root = v->fam.root[si];
        char *l = sess_label(&v->all.v[root]);
        r->heading = tui_replace_tabs(l);
        free(l);
        r->heading_detail = sess_family_passage(v, si, v->fam.count[root] - 1);
    }
    if (!v->all_projects && !s->link) return;
    char *raw = s->cwd && *s->cwd ? xstrdup(s->cwd) : path_dirname(s->path ? s->path : ""), *shown = path_display(raw, NULL);
    /* a session this folder lists through /switch-folder names the folder it lives in */
    char *folder = s->link && !v->all_projects ? xasprintf("linked from %s", shown) : xstrdup(shown);
    free(shown);
    free(raw);
    if (r->detail) {
        char *d = xasprintf("%s \xc2\xb7 %s", folder, r->detail);
        int shift = (int)strlen(d) - (int)strlen(r->detail);
        for (size_t k = 0; k < r->detail_hits.n; k++) r->detail_hits.v[k] += shift;
        free(r->detail);
        free(folder);
        r->detail = d;
    } else r->detail = folder;
}

/* the line counts of what is drawn above a row, top to bottom: its family heading, then each split it leads out of */
static size_t context_groups(const srow_t *r, bool details, int *groups) {
    size_t n = 0;
    if (r->heading) groups[n++] = 1 + details;
    for (size_t k = 0; r->leaf && k < r->leaf->splits.n; k++) groups[n++] = 1 + (details && r->leaf->splits.v[k].detail);
    return n;
}

/* keptGroups: how many groups stay above the selected row when only `room` lines are left, whole groups dropped from
 * the top */
static size_t kept_groups(const int *groups, size_t n, int room) {
    int lines = 0;
    for (size_t k = 0; k < n; k++) lines += groups[k];
    size_t drop = 0;
    while (lines > room && drop < n) lines -= groups[drop++];
    return n - drop;
}

/* a row's height: its own lines and the context drawn above it (for the selection, what fits beside it) */
static int row_height(const srow_t *r, bool details, bool selected, int budget) {
    int own = 1 + (details && r->detail), *groups = xmalloc((2 + (r->leaf ? r->leaf->splits.n : 0)) * sizeof *groups);
    size_t n = context_groups(r, details, groups), from = selected ? n - kept_groups(groups, n, budget - own) : 0;
    for (size_t k = from; k < n; k++) own += groups[k];
    free(groups);
    return own;
}

/* listRows of styles/pickers/sessions.ts (omp 96c2c95b6c): compact titles with a trailing age and size, and a detail
 * line (the folder across projects, the search passage) */
static void sess_list_lines(sess_view_t *v, int width, int budget, strvec_t *out) {
    /* after a delete omp's search Input loses the terminal cursor and paints its own cell */
    char *in = v->fake_cursor ? xasprintf("> %s\x1b[7m \x1b[27m", ui_input_value(&v->search))
                              : xasprintf("> %s" TUI_CURSOR_MARKER, ui_input_value(&v->search));
    strvec_push_own(out, in);
    strvec_push(out, "");
    if (!v->vis.n) {
        char *m;
        if (*ui_input_value(&v->search) || v->all_projects) {
            m = S(TUI_TC_MUTED, "No matching sessions");
        } else {
            char *k = tui_key_hint("tab");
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
    bool details = budget >= 2;
    srow_t *rows_cache = xcalloc(n, sizeof *rows_cache);
    bool *made = xcalloc(n, sizeof *made);
#define AT(i) (made[i] ? &rows_cache[i] : (srow_make(v, (i), &rows_cache[i]), made[i] = true, &rows_cache[i]))
#define HEIGHT(i) row_height(AT(i), details, (i) == v->sel, budget)
    /* sessionWindow: whole sessions around the selection; a fresh list centres it, later the window moves only as far
     * as the selection needs */
    char *key = xasprintf("%d\x1f%s", v->all_projects, ui_input_value(&v->search));
    bool keep = v->scroll_key && !strcmp(v->scroll_key, key) && v->scroll_start >= 0;
    size_t sel = v->sel, start = sel, end = sel + 1;
    int used = HEIGHT(sel);
    size_t stop = keep ? MIN((size_t)v->scroll_start, sel) : 0;
    int limit = keep ? budget : (budget + used) / 2;
    while (start > stop && used + HEIGHT(start - 1) <= limit) used += HEIGHT(start - 1), start--;
    while (end < n && used + HEIGHT(end) <= budget) used += HEIGHT(end), end++;
    while (start > 0 && used + HEIGHT(start - 1) <= budget) used += HEIGHT(start - 1), start--;
    v->scroll_start = (long)start;
    free(v->scroll_key);
    v->scroll_key = key;
    bool overflow = start > 0 || end < n;
    int rw = MAX(0, width - (overflow ? 1 : 0));
    int gutter = 2;
    const char *cur_path = v->u->app->session ? v->u->app->session->file : NULL;
    strvec_t rows = {0};
    /* an unfolded family wider than half the row shows the lanes around the selected row's node, those off either side
     * behind a `…` column (omp 8cca4056af) */
    int lanes = 0, focus = 0;
    for (size_t i = start; i < end; i++) {
        srow_t *r = AT(i);
        if (r->shape) lanes = MAX(lanes, MAX(r->shape->ncells, r->shape->nbelow));
        for (size_t k = 0; r->leaf && k < r->leaf->splits.n; k++)
            lanes = MAX(lanes, MAX(r->leaf->splits.v[k].shape.ncells, r->leaf->splits.v[k].shape.nbelow));
    }
    if (lanes > 0 && AT(sel)->shape)
        for (int k = 0; k < AT(sel)->shape->ncells; k++)
            if (AT(sel)->shape->cells[k] == CT_NODE) {
                focus = k;
                break;
            }
    ct_window_t lanes_window = ct_term_lane_window(lanes, focus, rw - gutter - 4 - MAX(24, rw / 2));
    for (size_t i = start; i < end; i++) {
        const session_info_t *s = &v->all.v[v->vis.v[i]];
        srow_t *r = AT(i);
        /* the family heading and the splits the row leads out of, drawn above it, one group each */
        int groups[64];
        size_t ng = 0;
        strvec_t context = {0};
        if (r->heading) {
            char *t = tui_truncate_to_width(r->heading, rw - gutter, "\xe2\x80\xa6"), *b = tui_bold(t);
            strvec_push_own(&context, xasprintf("  %s", b));
            free(t), free(b);
            if (details) {
                char *d = tui_truncate_to_width(r->heading_detail, rw - gutter, "\xe2\x80\xa6"), *dd = S(TUI_TC_DIM, d);
                strvec_push_own(&context, xasprintf("  %s", dd));
                free(d), free(dd);
            }
            groups[ng++] = (int)context.n;
        }
        for (size_t k = 0; r->leaf && k < r->leaf->splits.n && ng < ARRAY_LEN(groups); k++) {
            const fsplit_t *sp = &r->leaf->splits.v[k];
            size_t before = context.n;
            char *guide = ct_graph_row(sp->shape.cells, sp->shape.ncells, false, true, &lanes_window);
            char *lab = tui_truncate_to_width(sp->label, rw - 4 - tui_visible_width(guide), "\xe2\x80\xa6");
            strvec_push_own(&context, xasprintf("    %s%s", guide, lab));
            free(guide), free(lab);
            if (details && sp->detail) {
                char *below = ct_lane_guide(&sp->shape, &lanes_window);
                char *d = tui_truncate_to_width(sp->detail, rw - 4 - tui_visible_width(below), "\xe2\x80\xa6"), *dd = S(TUI_TC_DIM, d);
                strvec_push_own(&context, xasprintf("    %s%s", below, dd));
                free(below), free(d), free(dd);
            }
            groups[ng++] = (int)(context.n - before);
        }
        int own = 1 + (details && r->detail);
        size_t kept = i == sel ? kept_groups(groups, ng, budget - own) : ng, skip = 0;
        for (size_t k = 0; k < ng - kept; k++) skip += (size_t)groups[k];
        for (size_t k = skip; k < context.n; k++) strvec_push(&rows, context.v[k]);
        strvec_free(&context);
        /* a family's tree sits indented under its heading */
        const char *indent = r->shape ? "  " : "";
        bool current = cur_path && s->path && !strcmp(cur_path, s->path);
        char *guide = r->shape ? ct_graph_row(r->shape->cells, r->shape->ncells, current, false, &lanes_window) : xstrdup("");
        char *detail_guide = r->shape ? ct_lane_guide(r->shape, &lanes_window) : xstrdup("");
        char *cursym = xasprintf("%s ", tui_sym("nav.cursor"));
        char *lead0 = i == sel ? S(TUI_TC_ACCENT, cursym) : xstrdup("  "), *lead = xasprintf("%s%s", lead0, indent);
        free(cursym), free(lead0);
        char *pinc = is_pinned(v, s->id) ? S(TUI_TC_ACCENT, tui_sym("icon.pin")) : NULL;
        char *pin = pinc ? xasprintf("%s ", pinc) : xstrdup("");
        free(pinc);
        sb_t badges = SB_INIT;
        if (current) {
            char *c = S(TUI_TC_ACCENT, "current");
            sb_appendf(&badges, " %s", c);
            free(c);
        }
        const smeta_t *sm = &v->meta[v->vis.v[i]];
        /* what made the session a fork of its parent; a folded family's row stands for the family, not the fork */
        size_t si = v->vis.v[i];
        if (s->parent && !(si < v->fam.n && v->fam.folded[si])) {
            const char *how = !s->fork_trigger ? "fork" : str_eq(s->fork_trigger, "btw") ? "/btw" : s->fork_trigger;
            char *t2 = xasprintf("%s %s", tui_sym("icon.branch"), how), *c = S(TUI_TC_DIM, t2);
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
        int stv = sm->status;
        if (stv > ST_COMPLETE) {
            char *t2 = xasprintf("%s %s", tui_sym(STATUS[stv].sym), STATUS[stv].label), *c = S(STATUS[stv].slot, t2);
            sb_appendf(&badges, " %s", c);
            free(c), free(t2);
        }
        struct stat st;
        int64_t size = s->path && stat(s->path, &st) == 0 ? (int64_t)st.st_size : 0;
        char age[16];
        ui_picker_age(s->mtime_ms, age, sizeof age);
        char *bytes = fmt_bytes(size), *meta = xasprintf("%s  %s", age, bytes);
        /* the model joins the trailing metadata only with what the title can spare beyond a readable minimum
         * (MIN_TITLE_BESIDE_MODEL: 24 columns, omp f48f83a7b7); it truncates on its own. 3 = the space before the trail
         * and the model's separator */
        bool fits = tui_visible_width(meta) + gutter + 8 <= rw;
        int model_room = rw - gutter - tui_visible_width(pin) - tui_visible_width(sb_cstr(&badges)) - 24 -
                         tui_visible_width(meta) - 3;
        if (fits && sm->model && model_room > 3) {
            char *mt = tui_truncate_to_width(sm->model, model_room, "\xe2\x80\xa6"), *with = xasprintf("%s  %s", meta, mt);
            free(mt);
            free(meta);
            meta = with;
        }
        const char *trail = fits ? meta : bytes;
        bool facts = tui_visible_width(trail) + gutter + 4 <= rw;
        int main_w = rw - (facts ? tui_visible_width(trail) + 1 : 0);
        int title_w = MAX(4, main_w - gutter - (int)strlen(indent) - tui_visible_width(guide) - tui_visible_width(pin) -
                                 tui_visible_width(sb_cstr(&badges)));
        char *tm = mark(r->label, title_w, &r->title_hits, 0), *title = tui_bold(tm);
        char *main_row = xasprintf("%s%s%s%s%s", lead, guide, pin, title, sb_cstr(&badges));
        if (facts) {
            char *tr = tui_truncate_to_width(main_row, main_w, ""), *pad = tui_pad_to_width(tr, main_w), *dt = S(TUI_TC_DIM, trail);
            strvec_push_own(&rows, xasprintf("%s %s", pad, dt));
            free(tr), free(pad), free(dt);
        } else strvec_push_own(&rows, tui_truncate_to_width(main_row, rw, "\xe2\x80\xa6"));
        if (details && r->detail) {
            char *d = mark(r->detail, rw - gutter - (int)strlen(indent) - tui_visible_width(detail_guide), &r->detail_hits,
                           TUI_TC_DIM);
            strvec_push_own(&rows, xasprintf("  %s%s%s", indent, detail_guide, d));
            free(d);
        }
        free(tm), free(title), free(main_row), free(meta), free(bytes), free(lead), free(pin), free(guide), free(detail_guide);
        sb_free(&badges);
    }
    for (size_t i = 0; i < n; i++)
        if (made[i]) srow_free(&rows_cache[i]);
    free(rows_cache), free(made);
#undef AT
#undef HEIGHT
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
    const session_info_t *s = &v->all.v[sess_asked(v)];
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
    char *ud = tui_key_hint("up"), *dd = tui_key_hint("down"), *e = tui_key_hint("enter"), *esc = tui_key_hint("escape");
    char *h = xasprintf("%s/%s navigate  %s select  %s cancel", ud, dd, e, esc);
    strvec_push_own(&body, S(TUI_TC_DIM, h));
    strvec_push(&body, "");
    strvec_push_own(out, ui_box_top(width, s->link ? "Remove session from this folder?" : "Delete session?"));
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
    const char *t = ui_input_value(&v->rename);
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
    char *title = v->switch_mode ? xstrdup("Switch Session Folder (all projects)")
                                 : xasprintf("Resume Session (%s)", v->all_projects ? "all projects" : "current folder");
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
    char *e = tui_key_hint("enter"), *tab = tui_key_hint("tab"), *esc = tui_key_hint("escape");
    char *dk = ui_editor_keys("app.session.delete"), *f2 = tui_key_hint("f2");
    char *del = *dk ? xasprintf("%s delete \xc2\xb7 ", dk) : xstrdup("");
    const session_info_t *cur = v->vis.n ? &v->all.v[v->vis.v[v->sel]] : NULL;
    bool unpin = cur && is_pinned(v, cur->id);
    char *pk = ui_editor_key(unpin ? "app.session.unpin" : "app.session.pin");
    /* the family toggle when the selected session is in one */
    size_t root = cur ? sess_family(v, v->vis.v[v->sel]) : SESS_NONE;
    char *fk = root != SESS_NONE ? ui_editor_key("app.session.family") : xstrdup("");
    char *fam = *fk ? xasprintf(" \xc2\xb7 %s %s", fk, strvec_contains(&v->open, v->all.v[root].path) ? "fold forks" : "show forks")
                    : xstrdup("");
    char *scope = v->switch_mode ? xstrdup("") : xasprintf(" \xc2\xb7 %s %s", tab, v->all_projects ? "current folder" : "all projects");
    char *hint = xasprintf("[%s%s rename \xc2\xb7 %s %s%s \xc2\xb7 %s %s%s \xc2\xb7 %s cancel]", del, f2, pk,
                           unpin ? "unpin" : "pin", fam, e, v->switch_mode ? "switch here" : "select", scope, esc);
    free(scope);
    free(dk);
    free(del);
    free(f2);
    free(pk);
    free(fk);
    free(fam);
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
    sess_native_free(v);
    tui_overlay_hide(u->tui, &v->base);
    tui_alt_screen(u->tui, false);
    /* a prompt that asked for the keys while the page was open has them now */
    if (!tui_focus(u->tui) || tui_focus(u->tui) == &u->editor->base) ui_focus_editor_area(u);
    tui_component_destroy(&v->base);
}

void sess_pick(sess_view_t *v, const char *session) {
    char *path = xstrdup(session);
    ui_t *u = v->u;
    bool sw = v->switch_mode;
    sess_close(v);
    ix_startup_picker_closed(u, true);
    if (sw) ui_switch_folder_pick(u, path);
    else ui_resume_session(u, path);
    free(path);
}

void sess_cancel(sess_view_t *v) {
    ui_t *u = v->u;
    sess_close(v);
    ix_startup_picker_closed(u, false); /* `omc --resume` with no session chosen quits */
}

static void ask(sess_view_t *v, int mode) {
    const session_info_t *s = sess_selected(v);
    free(v->asked), free(v->asked_link);
    v->asked = xstrdup(s->path);
    v->asked_link = s->link ? xstrdup(s->link) : NULL;
    v->mode = mode;
}

void sess_ask_delete(sess_view_t *v) {
    ask(v, 1);
    v->choice = 0;
}

void sess_delete(sess_view_t *v) {
    size_t row = sess_asked(v);
    if (row == SESS_NONE) return;
    const session_info_t *s = &v->all.v[row];
    char *path = xstrdup(s->path), *link = s->link ? xstrdup(s->link) : NULL;
    ui_t *u = v->u;
    const char *cur = u->app->session ? u->app->session->file : NULL;
    /* a linked row's delete removes only this folder's link: the session stays in its own folder */
    if (!link && cur && !strcmp(cur, path)) { /* #detachActiveSessionBeforeDeletion: move to a fresh session */
        app_new_session(u->app);
        ui_signals_session_new();
        tui_container_clear(u->chat);
    }
    if (unlink(link ? link : path) != 0 && errno != ENOENT) {
        free(v->error);
        v->error = xasprintf(link ? "Failed to remove the link: %s" : "Failed to delete session: %s", strerror(errno));
    } else {
        if (!link && str_ends(path, ".jsonl")) {
            char *art = xstrndup(path, strlen(path) - 6);
            fs_rm_rf(art);
            free(art);
        }
        size_t keep = v->sel;
        strvec_push(&v->deleted, path);
        session_list_remove(&v->all, row);
        meta_clear(&v->meta[row]);
        memmove(&v->meta[row], &v->meta[row + 1], (v->all.n - row) * sizeof v->meta[0]);
        sess_refilter(v);
        if (v->vis.n) v->sel = MIN(keep, v->vis.n - 1);
    }
    free(path);
    free(link);
}

void sess_ask_rename(sess_view_t *v) {
    const session_info_t *s = sess_selected(v);
    ui_input_set(&v->rename, s->title ? s->title : "");
    ask(v, 2);
}

void sess_rename(sess_view_t *v) {
    char *title = str_trim(ui_input_value(&v->rename));
    size_t row = sess_asked(v);
    v->mode = 0;
    if (!*title || row == SESS_NONE) { /* empty submit: cancel */
        free(title);
        return;
    }
    const session_info_t *s = &v->all.v[row];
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
        session_info_t *e = &v->all.v[row];
        free(e->title);
        e->title = xstrdup(title);
        if (!v->renamed) v->renamed = json_obj();
        json_set_str(v->renamed, e->path, title);
        meta_forget(&v->meta[row]);
        sess_native_listed(v);
    }
    free(title);
}

void sess_set_pinned(sess_view_t *v, bool pin) {
    const session_info_t *s = sess_selected(v);
    if (!s || !s->id || pin == is_pinned(v, s->id)) return;
    char *id = xstrdup(s->id);
    pins_load(v);
    if (pin) {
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

/* toggleFamily (app.session.family): unfolds the selected session's family into its tree in the list, or folds it
 * back onto its newest session; the cursor stays on the session while it is still listed, else lands on the row the
 * family folded onto */
void sess_toggle_family(sess_view_t *v) {
    size_t s = v->vis.v[v->sel], root = sess_family(v, s);
    if (root == SESS_NONE) return;
    char *path = xstrdup(v->all.v[s].path), *root_path = xstrdup(v->all.v[root].path);
    bool was_open = false;
    for (size_t i = 0; i < v->open.n && !was_open; i++)
        if (str_eq(v->open.v[i], root_path)) {
            free(v->open.v[i]);
            memmove(&v->open.v[i], &v->open.v[i + 1], (v->open.n - i - 1) * sizeof *v->open.v);
            v->open.n--;
            was_open = true;
        }
    if (!was_open) strvec_push(&v->open, root_path);
    sess_refilter(v);
    ssize_t at = -1, folded = -1;
    for (size_t i = 0; i < v->vis.n; i++) {
        size_t x = v->vis.v[i];
        if (at < 0 && str_eq(v->all.v[x].path, path)) at = (ssize_t)i;
        if (folded < 0 && v->fam.folded[x] && str_eq(v->all.v[v->fam.root[x]].path, root_path)) folded = (ssize_t)i;
    }
    if (at >= 0) v->sel = (size_t)at;
    else if (folded >= 0) v->sel = (size_t)folded;
    free(path), free(root_path);
}

void sess_toggle_scope(sess_view_t *v) {
    v->all_projects = !v->all_projects;
    if (tui_native_rendering()) {
        sess_listing_t to = v->other;
        v->other = (sess_listing_t){v->all, v->meta, v->gen, true};
        memset(&v->all, 0, sizeof v->all);
        v->meta = NULL;
        if (to.loaded) {
            v->all = to.all;
            v->meta = to.meta;
            v->gen = to.gen;
            apply_edits(v, &v->all, v->meta);
            sess_refilter(v);
            return;
        }
    }
    sess_load(v);
}

static bool sess_key(tui_component_t *c, const tui_key_t *k) {
    sess_view_t *v = (sess_view_t *)c;
    if (tui_native_rendering()) return sess_native_key(v, k);
    sess_native_free(v);
    if (v->mode == 1) {
        if (tui_kb(k, "tui.select.up") || tui_kb(k, "tui.select.down")) v->choice = 1 - v->choice;
        else if (tui_kb(k, "tui.select.cancel")) v->mode = 0;
        else if (tui_key_matches(k, "enter")) {
            v->mode = 0;
            free(v->error);
            v->error = NULL;
            if (v->choice == 0) {
                sess_delete(v);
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
            sess_rename(v);
        } else if (tui_kb(k, "tui.editor.deleteCharBackward") || tui_kb(k, "tui.editor.deleteToLineStart") ||
                   (k->kind == TUI_KEY_PASTE && k->text) ||
                   (k->kind == TUI_KEY_CHAR && txt && *txt && !(k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER))))
            ui_input_key(&v->rename, k); /* the caret stays at the end */
        tui_component_request_render(c);
        return true;
    }
    if (tui_kb(k, "tui.select.cancel")) {
        sess_cancel(v);
        return true;
    }
    long n = (long)v->vis.n;
    /* app.session.delete (Backspace or Delete): a bound key that also deletes backward in the search keeps editing a
     * typed query; checked before the search so a binding such as Ctrl+D wins over its forward delete */
    if (n && tui_kb(k, "app.session.delete") &&
        (!*ui_input_value(&v->search) ||
         !(tui_kb(k, "tui.editor.deleteCharBackward") || tui_kb(k, "tui.editor.deleteWordBackward") ||
           tui_kb(k, "tui.editor.deleteToLineStart")))) {
        sess_ask_delete(v);
        tui_component_request_render(c);
        return true;
    }
    if (n && tui_key_matches(k, "f2")) {
        sess_ask_rename(v);
        tui_component_request_render(c);
        return true;
    }
    if (n && (tui_kb(k, "app.session.pin") || tui_kb(k, "app.session.unpin"))) {
        sess_set_pinned(v, tui_kb(k, "app.session.pin"));
        tui_component_request_render(c);
        return true;
    }
    if (n && tui_kb(k, "app.session.family")) {
        sess_toggle_family(v);
        tui_component_request_render(c);
        return true;
    }
    if (tui_kb(k, "tui.select.up") && n) v->sel = (size_t)(((long)v->sel - 1 + n) % n);
    else if (tui_kb(k, "tui.select.down") && n) v->sel = (size_t)(((long)v->sel + 1) % n);
    /* the query keeps Ctrl+A / Ctrl+E for its caret; Home and End move through the results */
    else if (tui_key_matches(k, "home")) v->sel = 0;
    else if (tui_key_matches(k, "end")) v->sel = n ? n - 1 : 0;
    else if (tui_key_matches(k, "tab") && !v->switch_mode) sess_toggle_scope(v);
    else if (tui_key_matches(k, "enter")) {
        if (n) sess_pick(v, sess_selected(v)->path);
        return true;
    } else {
        const char *before = ui_input_value(&v->search);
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
            ui_input_set(&v->search, next);
            free(next);
            sess_refilter(v);
        }
    }
    tui_component_request_render(c);
    return true;
}

static void sess_destroy(tui_component_t *c) {
    sess_view_t *v = (sess_view_t *)c;
    if (g_sess_view == v) g_sess_view = NULL;
    sess_native_free(v);
    strvec_free(&v->deleted);
    free(v->here_dir);
    free(v->asked), free(v->asked_link);
    json_free(v->renamed);
    meta_free(v->meta, v->all.n);
    session_list_free(&v->all);
    meta_free(v->other.meta, v->other.all.n);
    session_list_free(&v->other.all);
    strvec_free(&v->pins);
    ui_input_free(&v->rename);
    free(v->error);
    vec_free(&v->vis);
    ui_input_free(&v->search);
    strvec_free(&v->tokens);
    free(v->scroll_key);
    families_free(&v->fam);
    strvec_free(&v->open);
    family_trees_free(v);
    free(v);
}

static const tui_component_vt SESS_VT = {"session-selector", sess_render, sess_key, NULL, sess_destroy};

static void sess_open(ui_t *u, bool switch_mode) {
    sess_view_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &SESS_VT);
    v->u = u;
    v->switch_mode = switch_mode;
    v->all_projects = switch_mode;
    if (switch_mode) {
        char *d = session_dir_for_cwd(u->app->cwd);
        v->here_dir = path_abs(d, NULL);
        free(d);
    }
    v->base.describe = sess_describe;
    v->base.focus_node = sess_focus;
    v->standalone = ix_startup_picker();
    pins_load(v);
    g_sess_view = v;
    sess_load(v);
    if (tui_native_rendering()) sess_native_open(v);
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, &v->base, &o);
    tui_overlay_block_under(u->tui, &v->base); /* blockUnderlyingFocus (omp 61384081d3) */
}

void ui_overlay_session(ui_t *u) { sess_open(u, false); }

/* /switch-folder (omc-only): the picker over every project's sessions; Enter links the pick into this folder and opens
 * it (ui_switch_folder_pick in interactive.c) */
void ui_overlay_session_switch(ui_t *u) { sess_open(u, true); }
