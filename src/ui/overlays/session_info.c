/* session_info.c - `/session` info: identity fields with copy buttons, the context-window meter, columns of message, token and cost
 * counts, provider and MCP lists (port of omp coding-agent/src/ui/overlays/panels/session-info.tsx). The report arrives as the styled text
 * a text terminal shows and is read back into groups, as in omp. */
#include "ui/overlays/session_info.h"

#include <ctype.h>
#include <math.h>

/* one line of a block: `Key: value` (key set), or a free line */
typedef struct {
    char *key;
    char *styled; /* the value, or the line */
} entry_t;

typedef struct {
    char *head; /* NULL: the leading block */
    VEC(entry_t) entries;
} section_t;
typedef VEC(section_t) sections_t;

static char *plain(const char *styled) {
    char *bare = tui_strip_ansi(styled);
    json_t *s = msg_str(bare);
    free(bare);
    char *out = xstrdup(json_sv(s));
    json_free(s);
    return out;
}

/* `<color>Key:<reset> value`: the length of the key, 0: another line */
static size_t kv_key(const char *line, const char **key, const char **value) {
    if (line[0] != 0x1b || line[1] != '[') return 0;
    const char *k = strchr(line, 'm'), *end = k ? strstr(k, ":\x1b[39m") : NULL, *esc = k ? strchr(k, 0x1b) : NULL;
    if (!end || end + 1 != esc || end == k + 1) return 0;
    *key = k + 1;
    *value = end + 6 + (end[6] == ' ');
    return (size_t)(end - *key);
}

/* parseSessionReport */
static void parse(const char *report, sections_t *out) {
    section_t lead = {0};
    vec_push(out, lead);
    strvec_t lines = str_split(report, "\n");
    for (size_t i = 0; i < lines.n; i++) {
        const char *line = lines.v[i], *key, *value;
        char *text = plain(line), *t = msg_trim(text);
        size_t n = kv_key(line, &key, &value);
        bool bold = !strncmp(line, "\x1b[1m", 4), styled = strchr(line, 0x1b) != NULL;
        free(text);
        if (*t && !n && (bold || !styled) && !strchr(t, ':')) {
            section_t s = {.head = t};
            vec_push(out, s);
            continue;
        }
        if (*t) {
            entry_t e = {n ? xstrndup(key, n) : NULL, xstrdup(n ? value : line)};
            vec_push(&out->v[out->n - 1].entries, e);
        }
        free(t);
    }
    strvec_free(&lines);
}

static void sections_free(sections_t *s) {
    for (size_t i = 0; i < s->n; i++) {
        free(s->v[i].head);
        for (size_t k = 0; k < s->v[i].entries.n; k++) free(s->v[i].entries.v[k].key), free(s->v[i].entries.v[k].styled);
        vec_free(&s->v[i].entries);
    }
    vec_free(s);
}

/* `Tool Calls` -> `Tool calls`; acronyms stay */
static char *sentence_case(const char *label) {
    char *out = xstrdup(label);
    bool first = true;
    for (char *p = out; *p;) {
        if (!isalpha((unsigned char)*p)) {
            p++;
            continue;
        }
        char *end = p;
        bool word = isupper((unsigned char)*p) && islower((unsigned char)p[1]);
        while (isalpha((unsigned char)*++end)) word = word && islower((unsigned char)*end);
        if (word && !first) *p = (char)tolower((unsigned char)*p);
        first = false;
        p = end;
    }
    return out;
}

/* a figure the grid can right-align: `182,440`, `0.4127`, `$1.20`, `21%` */
static bool numeric(const char *s) {
    if (*s == '$') s++;
    if (!isdigit((unsigned char)*s)) return false;
    while (isdigit((unsigned char)*s) || *s == ',') s++;
    if (*s == '.' && isdigit((unsigned char)s[1]))
        for (s++; isdigit((unsigned char)*s);) s++;
    if (*s == '%') s++;
    return !*s;
}

static const char *identity_key(const char *key) {
    static const char *const KEYS[][2] = {{"ID", "id"}, {"File", "file"}, {"Local", "local"}};
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++)
        if (str_eq(key, KEYS[i][0])) return KEYS[i][1];
    return NULL;
}

/* ---------- the nodes ---------- */

/* a label, then the value; with `copy` (its tooltip) the value and a copy glyph after it are one click target */
static void identity_field(tui_node_t *parent, const char *label, const char *text, const char *style, const char *copy) {
    tui_node_t *n = msg_node(parent, "row", identity_key(label), "omp.info.field"), *at = n;
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "md");
    tui_node_t *l = msg_spans(n, NULL, "omp.info.label", msg_span(NULL, label, NULL));
    tui_node_set_int(l, "shrink", 0);
    tui_node_set_str(l, "wrap", "none");
    if (copy) {
        at = msg_node(n, "row", "value", "omp.info.copy");
        tui_node_set_str(at, "align", "center");
        tui_node_set_str(at, "gap", "sm");
        tui_node_set_int(at, "grow", 1);
        tui_node_set_int(at, "shrink", 1);
        tui_node_set(at, "title", msg_str(copy));
        msg_click(at, "copy");
    }
    tui_node_t *shown = msg_spans(at, NULL, NULL, msg_span(NULL, text, style));
    tui_node_set_int(shown, "grow", 1);
    tui_node_set_int(shown, "shrink", 1);
    tui_node_set_str(shown, "truncate", "middle");
    if (copy) tui_node_set(msg_icon(at, NULL, "omp.info.copy.ic", "copy"), "aria", msg_str(copy));
}

static void note(tui_node_t *parent, const char *styled) {
    tui_node_set_str(msg_spans(parent, NULL, "omp.info.note", ov_styled_spans(styled)), "wrap", "word");
}

static void identity(tui_node_t *col, const section_t *lead) {
    tui_node_t *n = NULL;
    for (int pass = 0; pass < 2; pass++) /* the id leads, the rest as reported */
        for (size_t i = 0; i < lead->entries.n; i++) {
            const entry_t *e = &lead->entries.v[i];
            if (!e->key || !identity_key(e->key) || (pass == 0) != !strcmp(e->key, "ID")) continue;
            if (!n) n = msg_node(col, "col", "identity", "omp.info.identity");
            char *text = plain(e->styled), *copy = pass ? xasprintf("Copy %s", text) : xstrdup("Copy session ID");
            bool path = pass && (strchr(text, '/') || !strcmp(e->key, "Local"));
            identity_field(n, e->key, text, !pass ? "mono" : path ? "path" : "muted", !pass || path ? copy : NULL);
            free(text), free(copy);
        }
    for (size_t i = 0; i < lead->entries.n; i++) {
        const entry_t *e = &lead->entries.v[i];
        if (!e->key) {
            note(col, e->styled);
        } else if (!identity_key(e->key)) {
            json_t *items = json_arr(), *it = json_obj();
            json_set_str(it, "k", e->key);
            json_set(it, "v", ov_styled_spans(e->styled));
            json_push(items, it);
            tui_node_set(msg_node(col, "kv", NULL, "omp.info.kv"), "items", items);
        }
    }
}

static void context_meter(tui_node_t *col, int64_t tokens, int64_t window) {
    double percent = (double)tokens / (double)window * 100;
    char *a = msg_grouped(tokens), *b = msg_grouped(window), *title = xasprintf("%s of %s tokens", a, b);
    char *x = fmt_number((double)tokens, -1), *y = fmt_number((double)window, -1), *figure = xasprintf("%s / %s", x, y);
    char share[24];
    snprintf(share, sizeof share, "%.0f%%", floor(percent + 0.5));
    tui_node_t *n = msg_node(col, "col", "context", "omp.info.context"), *head = msg_node(n, "row", "head", "omp.info.contextHead");
    tui_node_set_str(n, "title", title);
    tui_node_set_str(head, "align", "baseline");
    tui_node_t *t = msg_spans(head, NULL, NULL, msg_span(NULL, "Context window", NULL));
    tui_node_set_int(t, "grow", 1);
    tui_node_set_int(t, "shrink", 1);
    tui_node_set_str(t, "truncate", "end");
    t = msg_spans(head, NULL, NULL, msg_span(msg_span(msg_span(NULL, figure, "mono muted"), "  ", NULL), share, "mono strong"));
    tui_node_set_int(t, "shrink", 0);
    tui_node_set_str(t, "wrap", "none");
    tui_node_t *meter = msg_node(n, "meter", "meter", NULL);
    json_t *thresholds = json_obj();
    json_set_num(thresholds, "warn", 0.7);
    json_set_num(thresholds, "bad", 0.9);
    tui_node_set_str(meter, "style", "bar");
    tui_node_set_str(meter, "size", "md");
    tui_node_set(meter, "value", json_num(MIN(1.0, MAX(0.0, percent / 100))));
    tui_node_set(meter, "thresholds", thresholds);
    tui_node_set_str(meter, "title", title);
    free(a), free(b), free(title), free(x), free(y), free(figure);
}

static void kv(tui_node_t *parent, const char *role, json_t *items) {
    tui_node_t *n = msg_node(parent, "kv", NULL, role);
    tui_node_set_str(n, "layout", "grid");
    tui_node_set(n, "items", items);
}

/* key/value rows, free lines as notes between them; the provider's values are machine strings, elsewhere the keys are names */
static void entry_rows(tui_node_t *parent, const section_t *s, bool mono) {
    json_t *items = NULL, *x;
    for (size_t i = 0; i <= s->entries.n; i++) {
        const entry_t *e = i < s->entries.n ? &s->entries.v[i] : NULL;
        if (items && (!e || !e->key)) {
            kv(parent, mono ? "omp.info.kv" : "omp.info.names", items);
            items = NULL;
        }
        if (!e) break;
        if (!e->key) {
            note(parent, e->styled);
            continue;
        }
        json_t *it = json_obj(), *v = ov_styled_spans(e->styled);
        if (mono) json_arr_foreach(v, k, x) {
            const char *style = json_get_str(x, "s");
            json_set(x, "s", json_str_own(xasprintf("%s%smono", style ? style : "", style ? " " : "")));
        }
        json_set(it, "k", mono ? json_str_own(sentence_case(e->key)) : json_str(e->key));
        json_set(it, "v", v);
        if (!items) items = json_arr();
        json_push(items, it);
    }
}

static bool counts(const section_t *s) {
    bool all = s->entries.n > 0;
    for (size_t i = 0; i < s->entries.n && all; i++) {
        char *text = plain(s->entries.v[i].styled), *t = msg_trim(text);
        all = s->entries.v[i].key && numeric(t);
        free(text), free(t);
    }
    return all;
}

/* groups of plain counts as a grid of two columns: each goes to the shorter one, its total last */
typedef struct {
    tui_node_t *row, *column[2];
    size_t lines[2];
} stats_t;

static void stat_group(tui_node_t *col, stats_t *st, const section_t *s, size_t index) {
    bool cost = !strcmp(s->head, "Cost");
    if (!st->row) {
        *st = (stats_t){.row = msg_node(col, "row", "stats", "omp.info.stats")};
        tui_node_set_str(st->row, "align", "start");
        tui_node_set_bool(st->row, "wrap", true);
    }
    int at = st->lines[0] == 0 || st->lines[0] < st->lines[1] ? 0 : 1;
    if (!st->column[at]) st->column[at] = msg_node(st->row, "col", at ? "c1" : "c0", "omp.info.column");
    st->lines[at] += s->entries.n + 2;
    char key[32], *head = sentence_case(s->head);
    snprintf(key, sizeof key, "s%zu", index);
    tui_node_t *group = msg_node(st->column[at], "section", key, "omp.info.group");
    tui_node_set_str(group, "head", head);
    free(head);
    json_t *items = json_arr(), *total = NULL;
    for (size_t i = 0; i < s->entries.n; i++) {
        const entry_t *e = &s->entries.v[i];
        bool is_total = !strcmp(e->key, "Total");
        char *text = plain(e->styled), *t = msg_trim(text), *shown = xasprintf("%s%s", cost && is_total ? "$" : "", t);
        json_t *it = json_obj();
        json_set(it, "k", json_str_own(sentence_case(e->key)));
        json_set(it, "v", msg_span(NULL, shown, "mono"));
        if (is_total && !total && s->entries.n > 1) json_push(total = json_arr(), it);
        else json_push(items, it);
        free(text), free(t), free(shown);
    }
    kv(group, "omp.info.nums", items);
    if (total) kv(group, "omp.info.total", total);
}

tui_node_t *session_info_sheet(const char *report, int64_t tokens, int64_t window, tui_scroll_req_t scroll) {
    tui_node_t *sheet = ov_sheet("omp.overlay.sessionInfo", NULL), *col = msg_node(sheet, "col", NULL, NULL);
    tui_node_set_str(sheet, "head", "Session info");
    tui_node_set_str(col, "gap", "md");
    tui_node_set_scroll(col, scroll);
    sections_t s = {0};
    parse(report, &s);
    identity(col, &s.v[0]);
    if (window > 0 && s.v[0].entries.n) context_meter(col, tokens, window);
    stats_t st = {0};
    size_t shift = s.v[0].entries.n ? 0 : 1; /* an empty leading block is no section */
    for (size_t i = 1; i < s.n; i++) {
        if (counts(&s.v[i])) {
            stat_group(col, &st, &s.v[i], i - shift);
            continue;
        }
        st = (stats_t){0};
        char key[32], *head = sentence_case(s.v[i].head);
        snprintf(key, sizeof key, "s%zu", i - shift);
        tui_node_t *group = msg_node(col, "section", key, "omp.info.group");
        tui_node_set_str(group, "head", head);
        free(head);
        entry_rows(group, &s.v[i], !strcmp(s.v[i].head, "Provider"));
    }
    sections_free(&s);
    ov_close_button(ov_actions(col));
    return sheet;
}
