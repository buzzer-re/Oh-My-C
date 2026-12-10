/* sessions.c - /resume session selector (port of omp overlays/session-selector.ts, styles/pickers/sessions.ts):
 * fullscreen "Resume Session (current folder)" panel with a search field, compact session rows (title, badges, age
 * and size trailing; a detail line under it: the session's folder across projects, then any search passage), pinned
 * sessions first (📌, <agent>/session-pins.json, Alt+K / Alt+Shift+K), Delete/Backspace-on-empty
 * deletes after a "Delete session?" confirmation, F2 renames in a "Rename Session" panel, Tab
 * toggles all projects, Enter resumes, Esc cancels. Outside a search, automatic forks (rewind, edit, retry) fold into
 * one row per family; Alt+E unfolds the selected family into its conversation tree (omp dbafb047bc, 31c194f115). */
#include "ui/convtree.h"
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

/* per listed session, from its file's tail: lifecycle status, the newest reply's `provider/model`, and the last prompt
 * with the text it got back (each owned, NULL unknown) */
typedef struct {
    int status;
    char *model;
    char *last_prompt, *last_reply;
} smeta_t;

/* a split row of an unfolded family's conversation tree, drawn above the leaf row it leads into */
typedef struct {
    ct_shape_t shape;
    char *label, *detail;
} fsplit_t;

/* a leaf row of an unfolded family's conversation tree: its name, detail and the splits drawn above it */
typedef struct {
    char *name, *detail;
    VEC(fsplit_t) splits;
} fleaf_t;

/* the conversation tree of an unfolded family, read from its members' files (`key`: their paths) */
typedef struct {
    char *root, *key;
    ct_node_t *tree;
} ftree_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    session_list_t all;
    smeta_t *meta; /* per `all` entry */
    VEC(size_t) vis;
    size_t sel;
    char *query;
    bool all_projects;
    bool switch_mode; /* /switch-folder: all projects, minus this folder's own sessions; Enter links and opens */
    char *here_dir;   /* switch mode: this folder's session dir */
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
    char *scroll_key;  /* the list the kept window start belongs to (title, query) */
    strvec_t tokens;   /* the query's search tokens (lowercased, whitespace-split) */
    /* automatic-fork families (foldSessionFamilies), for the unsearched list; arrays per `all` entry */
    strvec_t open;         /* root paths of the families unfolded into their trees */
    VEC(ftree_t) trees;    /* the unfolded families' conversation trees */
    size_t fam_n;          /* entries the arrays below hold (0: the list is not folded) */
    size_t *fam_root;      /* the family's root (NONE: in no family of two or more) */
    size_t *fam_folded;    /* members a folded family's row stands for besides itself */
    ct_shape_t *fam_shape; /* its place in an unfolded family's graph (cells NULL: none) */
    fleaf_t **fam_leaf;    /* its row of an unfolded family's conversation tree (NULL: none) */
    bool *fam_first;       /* the first row of an unfolded family, which carries the family's heading */
    size_t *fam_count;     /* by root: the family's members */
    size_t *fam_newest;    /* by root: its most recently modified member */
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

static void meta_clear(smeta_t *m) {
    free(m->model), free(m->last_prompt), free(m->last_reply);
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

static char *format_bytes(int64_t n) {
    if (n < 1024) return xasprintf("%lldB", (long long)n);
    if (n < 1024 * 1024) return xasprintf("%.1fKB", n / 1024.0);
    if (n < 1024LL * 1024 * 1024) return xasprintf("%.1fMB", n / (1024.0 * 1024));
    return xasprintf("%.1fGB", n / (1024.0 * 1024 * 1024));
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

/* ---------- automatic-fork families (session-families.ts foldSessionFamilies) ---------- */

#define FNONE ((size_t)-1)

static void fleaf_free(fleaf_t *l) {
    if (!l) return;
    free(l->name), free(l->detail);
    for (size_t i = 0; i < l->splits.n; i++) {
        ct_shape_free(&l->splits.v[i].shape);
        free(l->splits.v[i].label), free(l->splits.v[i].detail);
    }
    vec_free(&l->splits);
    free(l);
}

static void fam_clear(sess_view_t *v) {
    for (size_t i = 0; i < v->fam_n; i++) {
        ct_shape_free(&v->fam_shape[i]);
        fleaf_free(v->fam_leaf[i]);
    }
    free(v->fam_root), free(v->fam_folded), free(v->fam_shape), free(v->fam_leaf), free(v->fam_first);
    free(v->fam_count), free(v->fam_newest);
    v->fam_root = v->fam_folded = v->fam_count = v->fam_newest = NULL;
    v->fam_shape = NULL;
    v->fam_leaf = NULL;
    v->fam_first = NULL;
    v->fam_n = 0;
}

/* the session's family root, FNONE when the list is not folded or it is in no family */
static size_t fam_root_of(const sess_view_t *v, size_t i) { return i < v->fam_n ? v->fam_root[i] : FNONE; }

static size_t index_of(const hmap_t *m, const char *key) {
    void *x = key ? hmap_get(m, key) : NULL;
    return x ? (size_t)(uintptr_t)x - 1 : FNONE;
}

typedef struct {
    sess_view_t *v;
    hmap_t by_path, by_id;
    VEC(size_t) * kids; /* per `all` entry: its forks, oldest first */
    bool *placed;
    VEC(size_t) rows;
    const char *current;
} fold_t;

static size_t fold_kids(void *ud, size_t node, const size_t **kids) {
    fold_t *f = ud;
    *kids = f->kids[node].v;
    return f->kids[node].n;
}

static const sess_view_t *g_fold_view;
static int cmp_created(const void *a, const void *b) {
    const session_info_t *x = &g_fold_view->all.v[*(const size_t *)a], *y = &g_fold_view->all.v[*(const size_t *)b];
    int64_t cx = x->created_ms ? x->created_ms : x->mtime_ms, cy = y->created_ms ? y->created_ms : y->mtime_ms;
    return cx < cy ? -1 : cx > cy;
}

/* the copies of a leaf rank the current session first, then the most recently modified */
static int cmp_rank(const void *a, const void *b) {
    const session_info_t *x = &g_fold_view->all.v[*(const size_t *)a], *y = &g_fold_view->all.v[*(const size_t *)b];
    const char *cur = g_fold_view->u->app->session ? g_fold_view->u->app->session->file : NULL;
    bool cx = cur && str_eq(x->path, cur), cy = cur && str_eq(y->path, cur);
    if (cx != cy) return cx ? -1 : 1;
    return x->mtime_ms > y->mtime_ms ? -1 : x->mtime_ms < y->mtime_ms;
}

static void fam_place_sessions(fold_t *f, size_t root) {
    sess_view_t *v = f->v;
    size_t n = v->all.n;
    ct_shape_t *shapes = xcalloc(n, sizeof *shapes);
    ct_order_t order = {0};
    ct_layout(n, root, fold_kids, f, &order, shapes);
    for (size_t o = 0; o < order.n; o++) {
        size_t s = order.v[o];
        if (f->placed[s]) continue;
        f->placed[s] = true;
        vec_push(&f->rows, s);
        v->fam_shape[s] = shapes[s];
        memset(&shapes[s], 0, sizeof shapes[s]);
    }
    for (size_t i = 0; i < n; i++) ct_shape_free(&shapes[i]);
    free(shapes);
    vec_free(&order);
}

static void collect_keys(const ct_node_t *n, strvec_t *out) {
    if (!n->split)
        for (size_t i = 0; i < n->keys.n; i++) strvec_push(out, n->keys.v[i]);
    for (size_t i = 0; i < n->kids.n; i++) collect_keys(n->kids.v[i], out);
}

/* placeTree: the family's rows from its conversation tree, each leaf the newest of the sessions ending there (the
 * current one standing for its copies, a pinned copy keeping a row of its own); false when the tree misses a member */
static bool fam_place_tree(fold_t *f, const ct_node_t *tree, const size_t *family, size_t nfam) {
    sess_view_t *v = f->v;
    strvec_t covered = {0};
    collect_keys(tree, &covered);
    bool all = true;
    for (size_t i = 0; i < nfam && all; i++) all = strvec_contains(&covered, v->all.v[family[i]].path);
    strvec_free(&covered);
    if (!all) return false;
    ct_rows_t rows = {0};
    ct_rows(tree, false, &rows);
    fleaf_t pending = {0};
    for (size_t r = 0; r < rows.n; r++) {
        ct_row_t *row = &rows.v[r];
        if (row->split) {
            fsplit_t sp = {row->shape, row->label, row->detail};
            memset(&row->shape, 0, sizeof row->shape);
            row->label = row->detail = NULL;
            vec_push(&pending.splits, sp);
            continue;
        }
        VEC(size_t) present = {0};
        for (size_t k = 0; k < row->keys.n; k++) {
            size_t s = index_of(&f->by_path, row->keys.v[k]);
            if (s != FNONE && !f->placed[s]) vec_push(&present, s);
        }
        g_fold_view = v;
        if (present.n) xqsort(present.v, present.n, sizeof *present.v, cmp_rank);
        size_t shown = FNONE;
        for (size_t k = 0; k < present.n && shown == FNONE; k++)
            if (!is_pinned(v, v->all.v[present.v[k]].id)) shown = present.v[k];
        if (shown == FNONE && present.n) shown = present.v[0];
        if (shown == FNONE) { /* its splits lead into the next leaf shown */
            vec_free(&present);
            continue;
        }
        size_t copies = 0;
        for (size_t k = 0; k < present.n; k++) {
            f->placed[present.v[k]] = true;
            copies += present.v[k] == shown || !is_pinned(v, v->all.v[present.v[k]].id);
        }
        const ct_node_t *self = row->node;
        const ct_node_t *const *sibs = row->parent ? (const ct_node_t *const *)row->parent->kids.v : &self;
        size_t nsib = row->parent ? row->parent->kids.n : 1;
        fleaf_t *leaf = xcalloc(1, sizeof *leaf);
        ct_leaf_text(row->node, sibs, nsib, copies, &leaf->name, &leaf->detail);
        leaf->splits = pending.splits;
        memset(&pending, 0, sizeof pending);
        vec_push(&f->rows, shown);
        ct_shape_copy(&v->fam_shape[shown], &row->shape);
        v->fam_leaf[shown] = leaf;
        for (size_t k = 0; k < present.n; k++) { /* pinned copies keep rows of their own, on the same node */
            size_t s = present.v[k];
            if (s == shown || !is_pinned(v, v->all.v[s].id)) continue;
            fleaf_t *pl = xcalloc(1, sizeof *pl);
            ct_leaf_text(row->node, sibs, nsib, 1, &pl->name, &pl->detail);
            vec_push(&f->rows, s);
            ct_shape_copy(&v->fam_shape[s], &row->shape);
            v->fam_leaf[s] = pl;
        }
        vec_free(&present);
    }
    for (size_t i = 0; i < pending.splits.n; i++) {
        ct_shape_free(&pending.splits.v[i].shape);
        free(pending.splits.v[i].label), free(pending.splits.v[i].detail);
    }
    vec_free(&pending.splits);
    ct_rows_free(&rows);
    return true;
}

/* readFamilyTree: the family's conversation tree from each member's current path, keyed by its file (root first, then
 * oldest first), read again only when its members change; NULL when none can be read */
static const ct_node_t *fam_tree(sess_view_t *v, size_t root, const size_t *family, size_t nfam) {
    size_t *order = xmalloc((nfam ? nfam : 1) * sizeof *order);
    size_t k = 0;
    order[k++] = root;
    for (size_t i = 0; i < nfam; i++)
        if (family[i] != root) order[k++] = family[i];
    g_fold_view = v;
    if (k > 2) xqsort(order + 1, k - 1, sizeof *order, cmp_created);
    sb_t key = SB_INIT;
    for (size_t i = 0; i < k; i++) sb_appendf(&key, "%s\x1f", v->all.v[order[i]].path);
    const char *rp = v->all.v[root].path;
    ftree_t *t = NULL;
    for (size_t i = 0; i < v->trees.n && !t; i++)
        if (str_eq(v->trees.v[i].root, rp)) t = &v->trees.v[i];
    if (t && str_eq(t->key, sb_cstr(&key))) {
        sb_free(&key);
        free(order);
        return t->tree;
    }
    ct_paths_t paths = {0};
    for (size_t i = 0; i < k; i++) { /* a session that cannot be read is left out */
        char *err = NULL;
        session_t *s = session_open(v->all.v[order[i]].path, &err);
        free(err);
        if (!s) continue;
        json_t *path = session_path_to(s, s->leaf_id);
        ct_path_push(&paths, v->all.v[order[i]].path, path);
        json_free(path);
        session_free(s);
    }
    if (!t) {
        ftree_t nt = {xstrdup(rp), NULL, NULL};
        vec_push(&v->trees, nt);
        t = &v->trees.v[v->trees.n - 1];
    }
    free(t->key);
    ct_node_free(t->tree);
    t->key = sb_detach(&key);
    t->tree = ct_build(&paths);
    ct_paths_free(&paths);
    free(order);
    return t->tree;
}

/* whether a fork that recorded no trigger folds into its parent: it still goes by its parent's name (title, else first
 * prompt), so it reads as the same conversation, whichever way it was made; one renamed since stands on its own */
static bool looks_automatic(const session_info_t *s, const session_info_t *p) {
    const char *a = s->title ? s->title : s->first_message, *b = p->title ? p->title : p->first_message;
    return a && b ? !strcmp(a, b) : a == b;
}

/* foldSessionFamilies over v->vis (recency order, pinned first): automatic forks (rewind, edit, retry, and unrecorded
 * ones that look automatic) join their parents' families. A folded family shows one row in its newest member's place
 * (the current session when it is a member); an unfolded one (its root in v->open) its conversation tree there, or,
 * until that covers every member, its fork tree, root first, each session's forks oldest first. Pinned sessions never
 * fold away. v->vis becomes the rows. */
static void fam_fold(sess_view_t *v) {
    fam_clear(v);
    size_t n = v->all.n;
    v->fam_n = n;
    v->fam_root = xmalloc((n ? n : 1) * sizeof *v->fam_root);
    v->fam_folded = xcalloc(n ? n : 1, sizeof *v->fam_folded);
    v->fam_shape = xcalloc(n ? n : 1, sizeof *v->fam_shape);
    v->fam_leaf = xcalloc(n ? n : 1, sizeof *v->fam_leaf);
    v->fam_first = xcalloc(n ? n : 1, sizeof *v->fam_first);
    v->fam_count = xcalloc(n ? n : 1, sizeof *v->fam_count);
    v->fam_newest = xmalloc((n ? n : 1) * sizeof *v->fam_newest);
    fold_t f = {v, {0}, {0}, xcalloc(n ? n : 1, sizeof *f.kids), xcalloc(n ? n : 1, sizeof *f.placed), {0},
                v->u->app->session ? v->u->app->session->file : NULL};
    hmap_init(&f.by_path);
    hmap_init(&f.by_id);
    size_t *parent = xmalloc((n ? n : 1) * sizeof *parent);
    for (size_t i = 0; i < n; i++) {
        v->fam_root[i] = v->fam_newest[i] = parent[i] = FNONE;
        if (v->all.v[i].path) hmap_put(&f.by_path, v->all.v[i].path, (void *)(uintptr_t)(i + 1));
        if (v->all.v[i].id) hmap_put(&f.by_id, v->all.v[i].id, (void *)(uintptr_t)(i + 1));
    }
    /* nest under the session it branches off in the conversation, else (unrecorded, or not listed) the one it was
     * made from */
    for (size_t k = 0; k < v->vis.n; k++) {
        size_t s = v->vis.v[k];
        const session_info_t *e = &v->all.v[s];
        if (!e->parent || (e->fork_trigger && !session_fork_trigger_automatic(e->fork_trigger))) continue;
        size_t p = index_of(&f.by_id, e->branch_of);
        if (p == FNONE) p = index_of(&f.by_path, e->parent);
        if (p == FNONE) p = index_of(&f.by_id, e->parent);
        if (p == FNONE || p == s || (!e->fork_trigger && !looks_automatic(e, &v->all.v[p]))) continue;
        parent[s] = p;
        vec_push(&f.kids[p], s);
    }
    VEC(size_t) *members = xcalloc(n ? n : 1, sizeof *members);
    for (size_t k = 0; k < v->vis.n; k++) {
        size_t s = v->vis.v[k];
        if (parent[s] == FNONE && !f.kids[s].n) continue;
        size_t root = s;
        for (size_t up = parent[root], guard = 0; up != FNONE && up != s && guard <= n; up = parent[root], guard++)
            root = up;
        v->fam_root[s] = root;
        vec_push(&members[root], s);
        v->fam_count[root]++;
        size_t nw = v->fam_newest[root];
        if (nw == FNONE || v->all.v[s].mtime_ms > v->all.v[nw].mtime_ms) v->fam_newest[root] = s;
    }
    g_fold_view = v;
    for (size_t i = 0; i < n; i++)
        if (f.kids[i].n > 1) xqsort(f.kids[i].v, f.kids[i].n, sizeof *f.kids[i].v, cmp_created);
    /* oldest first, but the fork the line goes on along leads (omp 8cca4056af, see ct_layout): the one leading to the
     * current session, else the largest (the newest of equals), so abandoned forks, not the line past them, take side
     * lanes */
    {
        size_t *size = xcalloc(n ? n : 1, sizeof *size); /* sessions at and under each (a fork cycle counts once) */
        VEC(size_t) stack = {0}, order = {0};
        for (size_t i = 0; i < n; i++) {
            if (parent[i] != FNONE || size[i]) continue;
            vec_push(&stack, i);
            while (stack.n) {
                size_t x = stack.v[--stack.n];
                if (size[x]) continue;
                size[x] = 1;
                vec_push(&order, x);
                for (size_t c = 0; c < f.kids[x].n; c++) vec_push(&stack, f.kids[x].v[c]);
            }
        }
        for (size_t o = order.n; o-- > 0;)
            for (size_t c = 0; c < f.kids[order.v[o]].n; c++) size[order.v[o]] += size[f.kids[order.v[o]].v[c]];
        bool *on_current = xcalloc(n ? n : 1, sizeof *on_current);
        size_t cur = f.current ? index_of(&f.by_path, f.current) : FNONE;
        for (size_t at = cur, guard = 0; at != FNONE && !on_current[at] && guard <= n; at = parent[at], guard++) on_current[at] = true;
        for (size_t i = 0; i < n; i++) {
            size_t *fk = f.kids[i].v, nk = f.kids[i].n, main = FNONE;
            if (nk < 2) continue;
            for (size_t k = 0; k < nk && main == FNONE; k++)
                if (on_current[fk[k]]) main = k;
            if (main == FNONE) {
                main = 0;
                for (size_t k = 1; k < nk; k++)
                    if (size[fk[k]] >= size[fk[main]]) main = k;
            }
            size_t m = fk[main];
            memmove(fk + 1, fk, main * sizeof *fk);
            fk[0] = m;
        }
        free(on_current);
        free(size);
        vec_free(&stack);
        vec_free(&order);
    }
    for (size_t k = 0; k < v->vis.n; k++) {
        size_t s = v->vis.v[k];
        if (f.placed[s]) continue;
        size_t root = v->fam_root[s];
        if (root == FNONE) {
            vec_push(&f.rows, s);
            continue;
        }
        const size_t *fam = members[root].v;
        size_t nfam = members[root].n;
        bool pinned = is_pinned(v, v->all.v[s].id);
        if (strvec_contains(&v->open, v->all.v[root].path)) {
            /* an unfolded family opens whole where its first unpinned member stands, its pinned members in it */
            bool all_pinned = true;
            for (size_t i = 0; i < nfam && all_pinned; i++) all_pinned = is_pinned(v, v->all.v[fam[i]].id);
            if (pinned && !all_pinned) continue;
            const ct_node_t *tree = fam_tree(v, root, fam, nfam);
            if (!tree || !fam_place_tree(&f, tree, fam, nfam)) fam_place_sessions(&f, root);
            continue;
        }
        if (pinned) {
            f.placed[s] = true;
            vec_push(&f.rows, s);
            continue;
        }
        /* recency order: the first unpinned member seen is the newest */
        size_t shown = s, hidden = 0;
        for (size_t i = 0; i < nfam; i++)
            if (f.current && str_eq(v->all.v[fam[i]].path, f.current) && !is_pinned(v, v->all.v[fam[i]].id)) shown = fam[i];
        for (size_t i = 0; i < nfam; i++) {
            if (fam[i] == shown || is_pinned(v, v->all.v[fam[i]].id)) continue;
            f.placed[fam[i]] = true;
            hidden++;
        }
        f.placed[shown] = true;
        vec_push(&f.rows, shown);
        v->fam_folded[shown] = hidden;
    }
    /* the first row of each unfolded family carries the family's heading */
    size_t previous = FNONE;
    for (size_t k = 0; k < f.rows.n; k++) {
        size_t s = f.rows.v[k], root = v->fam_shape[s].cells ? v->fam_root[s] : FNONE;
        if (root != FNONE && root != previous) v->fam_first[s] = true;
        previous = root;
    }
    v->vis.n = 0;
    for (size_t k = 0; k < f.rows.n; k++) vec_push(&v->vis, f.rows.v[k]);
    for (size_t i = 0; i < n; i++) {
        vec_free(&f.kids[i]);
        vec_free(&members[i]);
    }
    free(f.kids), free(f.placed), free(members), free(parent);
    vec_free(&f.rows);
    hmap_free(&f.by_path, NULL);
    hmap_free(&f.by_id, NULL);
}

/* SessionSearch (omp 96c2c95b6c): literal token matches over the session's text in three recency tiers (exact title,
 * title, other text), then fuzzy matches of the rest; pinned sessions first. omc's rows carry no full message text or
 * prompt-history excerpts, so the text is the id, title, cwd, first message and path. */
static void sess_refilter(sess_view_t *v) {
    v->vis.n = 0;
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
            char *t = xasprintf("%s %s %s %s %s %s", e->id ? e->id : "", e->title ? e->title : "", e->cwd ? e->cwd : "",
                                e->first_message ? e->first_message : "", v->meta[i].model ? v->meta[i].model : "",
                                e->path ? e->path : "");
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
    /* the unsearched list folds its automatic-fork families; a search lists every session on its own */
    if (v->tokens.n) fam_clear(v);
    else fam_fold(v);
    v->sel = 0;
}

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

/* the full listing: prompts, status and untitled sessions (runs off the UI thread once rows are up) */
static void sess_scan(bool all_projects, const char *dir, session_list_t *list, smeta_t **meta) {
    memset(list, 0, sizeof *list);
    if (all_projects) session_list_all(list);
    else session_list(dir, list);
    *meta = xcalloc(list->n + 1, sizeof **meta);
    for (size_t i = 0; i < list->n; i++) scan_session(list->v[i].path, &(*meta)[i]);
}

typedef struct {
    ui_t *u;
    uint64_t gen;
    bool all_projects;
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
        if (w != i) {
            meta_clear(&j->meta[w]); /* a dropped row's */
            j->meta[w] = j->meta[i];
            memset(&j->meta[i], 0, sizeof j->meta[i]);
        }
        session_info_t tmp = j->list.v[w];
        j->list.v[w] = j->list.v[i];
        j->list.v[i] = tmp;
        w++;
    }
    for (size_t i = w; i < j->list.n; i++) {
        meta_clear(&j->meta[i]);
    }
    while (j->list.n > w) session_list_remove(&j->list, j->list.n - 1);
    sess_set_rows(v, j->list, j->meta);
    memset(&j->list, 0, sizeof j->list);
    j->meta = NULL;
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
    sess_scan(j->all_projects, j->dir, &j->list, &j->meta);
    tui_post(j->u->tui, sess_complete, j);
    return NULL;
}

/* two passes (listSessionsForPicker): rows from the session headers show at once, and the full scan replaces them when it
 * finishes. Preliminary rows are never empty while the full scan has sessions: with nothing titled, the listing waits for
 * the scan. */
static void sess_load(sess_view_t *v) {
    char *dir = v->all_projects ? NULL : session_dir_for_cwd(v->u->app->cwd);
    v->scroll_start = -1;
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
        sess_set_rows(v, titled, xcalloc(titled.n + 1, sizeof *v->meta));
    } else {
        session_list_free(&titled);
        session_list_t list;
        smeta_t *meta;
        sess_scan(v->all_projects, dir, &list, &meta);
        sess_set_rows(v, list, meta);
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
static char *family_passage(const sess_view_t *v, size_t s, size_t hidden) {
    size_t root = fam_root_of(v, s), newest = root == FNONE || v->fam_newest[root] == FNONE ? s : v->fam_newest[root];
    char age[16];
    ui_picker_age(v->all.v[newest].mtime_ms, age, sizeof age);
    if (!strcmp(age, "now")) return xasprintf("%zu branches \xc2\xb7 latest just now", hidden + 1);
    return xasprintf("%zu branches \xc2\xb7 latest %s ago", hidden + 1, age);
}

/* exchangePassage: a fork's or family member's last prompt and the start of its reply, the detail line outside a
 * search (its title repeats its parent's; sibling branches differ there). A retry asks its parent's last prompt
 * again, so only its reply tells them apart: it leads alone. */
static char *exchange_passage(const sess_view_t *v, size_t s) {
    const smeta_t *m = &v->meta[s];
    const session_info_t *e = &v->all.v[s];
    if (!m->last_prompt || (!e->parent && fam_root_of(v, s) == FNONE)) return NULL;
    const char *parent_prompt = NULL;
    for (size_t i = 0; e->parent && i < v->all.n && !parent_prompt; i++)
        if (str_eq(v->all.v[i].path, e->parent) || str_eq(v->all.v[i].id, e->parent)) parent_prompt = v->meta[i].last_prompt;
    if (m->last_reply && str_eq(parent_prompt, m->last_prompt)) return xasprintf("\xe2\x86\x92 %s", m->last_reply);
    if (!m->last_reply) return xstrdup(m->last_prompt);
    return xasprintf("%s \xe2\x86\x92 %s", m->last_prompt, m->last_reply);
}

/* describe: across projects the detail names the session's folder (its recorded cwd, else the folder holding a legacy
 * transcript), then ` · ` and the passage (the search's, else a tree leaf's detail, a folded family's branches, a
 * fork's last exchange), its hits moved along. An unfolded family's member goes by its branch in the family's
 * conversation tree, its first row carrying the family's heading. */
static void srow_make(const sess_view_t *v, size_t i, srow_t *r) {
    memset(r, 0, sizeof *r);
    size_t si = v->vis.v[i];
    const session_info_t *s = &v->all.v[si];
    r->leaf = si < v->fam_n ? v->fam_leaf[si] : NULL;
    r->shape = si < v->fam_n && v->fam_shape[si].cells ? &v->fam_shape[si] : NULL;
    r->label = r->leaf ? tui_replace_tabs(r->leaf->name) : session_label(s);
    token_hits(r->label, &v->tokens, &r->title_hits);
    r->detail = passage_for(v, s, r->label, &r->detail_hits);
    size_t hidden = si < v->fam_n ? v->fam_folded[si] : 0;
    if (!r->detail) {
        if (r->leaf) r->detail = r->leaf->detail ? xstrdup(r->leaf->detail) : NULL;
        else if (hidden) r->detail = family_passage(v, si, hidden);
        else r->detail = exchange_passage(v, si);
    }
    if (si < v->fam_n && v->fam_first[si]) {
        size_t root = v->fam_root[si];
        char *l = session_label(&v->all.v[root]);
        r->heading = tui_replace_tabs(l);
        free(l);
        r->heading_detail = family_passage(v, si, v->fam_count[root] - 1);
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
    bool details = budget >= 2;
    srow_t *rows_cache = xcalloc(n, sizeof *rows_cache);
    bool *made = xcalloc(n, sizeof *made);
#define AT(i) (made[i] ? &rows_cache[i] : (srow_make(v, (i), &rows_cache[i]), made[i] = true, &rows_cache[i]))
#define HEIGHT(i) row_height(AT(i), details, (i) == v->sel, budget)
    /* sessionWindow: whole sessions around the selection; a fresh list centres it, later the window moves only as far
     * as the selection needs */
    char *key = xasprintf("%d\x1f%s", v->all_projects, v->query ? v->query : "");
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
        if (s->parent && !(si < v->fam_n && v->fam_folded[si])) {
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
        char *bytes = format_bytes(size), *meta = xasprintf("%s  %s", age, bytes);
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
    char *e = ui_key_hint("enter"), *tab = ui_key_hint("tab"), *esc = ui_key_hint("escape");
    char *dk = ui_editor_keys("app.session.delete"), *f2 = ui_key_hint("f2");
    char *del = *dk ? xasprintf("%s delete \xc2\xb7 ", dk) : xstrdup("");
    const session_info_t *cur = v->vis.n ? &v->all.v[v->vis.v[v->sel]] : NULL;
    bool unpin = cur && is_pinned(v, cur->id);
    char *pk = ui_editor_key(unpin ? "app.session.unpin" : "app.session.pin");
    /* the family toggle when the selected session is in one */
    size_t root = cur ? fam_root_of(v, v->vis.v[v->sel]) : FNONE;
    char *fk = root != FNONE ? ui_editor_key("app.session.family") : xstrdup("");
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
    tui_overlay_hide(u->tui, &v->base);
    tui_alt_screen(u->tui, false);
    /* a prompt that asked for the keys while the page was open has them now */
    if (!tui_focus(u->tui) || tui_focus(u->tui) == &u->editor->base) ui_focus_editor_area(u);
    tui_component_destroy(&v->base);
}

static void delete_selected(sess_view_t *v) {
    const session_info_t *s = &v->all.v[v->vis.v[v->sel]];
    char *path = xstrdup(s->path), *link = s->link ? xstrdup(s->link) : NULL;
    ui_t *u = v->u;
    const char *cur = u->app->session ? u->app->session->file : NULL;
    /* a linked row's delete removes only this folder's link: the session stays in its own folder */
    if (!link && cur && !strcmp(cur, path)) { /* #detachActiveSessionBeforeDeletion: move to a fresh session */
        app_new_session(u->app);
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
        size_t row = v->vis.v[v->sel];
        session_list_remove(&v->all, row);
        meta_clear(&v->meta[row]);
        memmove(&v->meta[row], &v->meta[row + 1], (v->all.n - row) * sizeof v->meta[0]);
        sess_refilter(v);
        if (v->vis.n) v->sel = MIN(keep, v->vis.n - 1);
    }
    free(path);
    free(link);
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

/* toggleFamily (app.session.family): unfolds the selected session's family into its tree in the list, or folds it
 * back onto its newest session; the cursor stays on the session while it is still listed, else lands on the row the
 * family folded onto */
static void toggle_family(sess_view_t *v) {
    size_t s = v->vis.v[v->sel], root = fam_root_of(v, s);
    if (root == FNONE) return;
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
        if (folded < 0 && v->fam_folded[x] && str_eq(v->all.v[v->fam_root[x]].path, root_path)) folded = (ssize_t)i;
    }
    if (at >= 0) v->sel = (size_t)at;
    else if (folded >= 0) v->sel = (size_t)folded;
    free(path), free(root_path);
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
    if (n && tui_kb(k, "app.session.family")) {
        toggle_family(v);
        tui_component_request_render(c);
        return true;
    }
    if (tui_kb(k, "tui.select.up") && n) v->sel = (size_t)(((long)v->sel - 1 + n) % n);
    else if (tui_kb(k, "tui.select.down") && n) v->sel = (size_t)(((long)v->sel + 1) % n);
    /* the query keeps Ctrl+A / Ctrl+E for its caret; Home and End move through the results */
    else if (tui_key_matches(k, "home")) v->sel = 0;
    else if (tui_key_matches(k, "end")) v->sel = n ? n - 1 : 0;
    else if (tui_key_matches(k, "tab") && !v->switch_mode) {
        v->all_projects = !v->all_projects;
        sess_load(v);
    } else if (tui_key_matches(k, "enter")) {
        if (!n) return true;
        char *path = xstrdup(v->all.v[v->vis.v[v->sel]].path);
        ui_t *u = v->u;
        bool sw = v->switch_mode;
        sess_close(v);
        ix_startup_picker_closed(u, true);
        if (sw) ui_switch_folder_pick(u, path);
        else ui_resume_session(u, path);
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
    free(v->here_dir);
    json_free(v->renamed);
    meta_free(v->meta, v->all.n);
    session_list_free(&v->all);
    strvec_free(&v->pins);
    sb_free(&v->rename);
    free(v->error);
    vec_free(&v->vis);
    free(v->query);
    strvec_free(&v->tokens);
    free(v->scroll_key);
    fam_clear(v);
    strvec_free(&v->open);
    for (size_t i = 0; i < v->trees.n; i++) {
        free(v->trees.v[i].root), free(v->trees.v[i].key);
        ct_node_free(v->trees.v[i].tree);
    }
    vec_free(&v->trees);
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
    pins_load(v);
    g_sess_view = v;
    sess_load(v);
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, &v->base, &o);
    tui_overlay_block_under(u->tui, &v->base); /* blockUnderlyingFocus (omp 61384081d3) */
}

void ui_overlay_session(ui_t *u) { sess_open(u, false); }

/* /switch-folder (omc-only): the picker over every project's sessions; Enter links the pick into this folder and opens
 * it (ui_switch_folder_pick in interactive.c) */
void ui_overlay_session_switch(ui_t *u) { sess_open(u, true); }
