/* test_toolcards.c - tool card regression checks against captured omp output.
 *
 * Fixtures under tests/fixtures/toolcards/ are `tmux capture-pane -e` captures of omp driven by
 * tests/tui/compare.sh (omp v18.17.0, 120 columns, titanium theme, truecolor, unicode glyphs, mock model; the bash
 * cards with `display.shellVisualization: false`, since omc does not port the Rust shell engine's view; the github
 * transcripts as calls through `write xd://github`, how omp registers that tool now). Each case
 * renders the same tool call through ui/tools (tc_render / tc_render_read_group) at width 120 and compares
 * the card rows cell by cell (glyph, fg, bg, attributes) with the fixture rows from an anchor line on.
 * tmux only emits SGR changes, so a fixture is parsed as one stream (state carries across rows). */
#include "core/core.h"
#include "core/fs.h"
#include "core/json.h"
#include "tui/ansi.h"
#include "tui/symbols.h"
#include "tui/theme.h"
#include "tui/diff.h"
#include "ui/tools/tc_common.h"
#include "tools/readsel.h"

#include <limits.h>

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

typedef struct {
    char ch[16];
    char fg[24], bg[24];
    int attr; /* 1 bold 2 dim 4 italic 8 underline 16 inverse 32 strike */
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
        else if (c == 9) st->attr |= 32;
        else if (c == 22) st->attr &= ~3;
        else if (c == 23) st->attr &= ~4;
        else if (c == 24) st->attr &= ~8;
        else if (c == 27) st->attr &= ~16;
        else if (c == 29) st->attr &= ~32;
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

/* one row to cells, continuing SGR state `st` */
static void to_cells(const char *s, cell_t *st, cells_t *out) {
    size_t len = strlen(s), i = 0;
    while (i < len) {
        if (s[i] == 0x1b) {
            if (s[i + 1] == '[') {
                size_t j = i + 2;
                while (j < len && !(s[j] >= 0x40 && s[j] <= 0x7e)) j++;
                if (j < len && s[j] == 'm') {
                    char *params = xstrndup(s + i + 2, j - i - 2);
                    apply_sgr(params, st);
                    free(params);
                }
                i = j + 1;
            } else {
                size_t j = i + 2;
                while (j < len && s[j] != 0x07 && !(s[j] == 0x1b && s[j + 1] == '\\')) j++;
                i = j < len && s[j] == 0x07 ? j + 1 : j + 2;
            }
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        int w = tui_cp_width(cp);
        if (w == 0 && out->n) {
            cell_t *prev = &out->v[out->n - 1];
            size_t pl = strlen(prev->ch);
            if (pl + (size_t)k < sizeof prev->ch) memcpy(prev->ch + pl, s + i, (size_t)k), prev->ch[pl + k] = 0;
        } else if (w > 0) {
            cell_t c = *st;
            memcpy(c.ch, s + i, (size_t)k);
            c.ch[k] = 0;
            vec_push(out, c);
            for (int x = 1; x < w; x++) {
                cell_t pad = *st;
                pad.ch[0] = 0;
                vec_push(out, pad);
            }
        }
        i += (size_t)k;
    }
    while (out->n && !strcmp(out->v[out->n - 1].ch, " ") && !out->v[out->n - 1].bg[0] && !(out->v[out->n - 1].attr & 24)) out->n--;
}

static bool cell_eq(const cell_t *a, const cell_t *b) {
    if (strcmp(a->ch, b->ch)) return false;
    if (strcmp(a->bg, b->bg) || (a->attr & 24) != (b->attr & 24)) return false;
    if (!strcmp(a->ch, " ") || !a->ch[0]) return true;
    return !strcmp(a->fg, b->fg) && a->attr == b->attr;
}

typedef struct {
    strvec_t raw;
    VEC(cells_t) rows;
} fixture_t;

static void load_fixture(const char *name, fixture_t *f) {
    char *path = xasprintf("tests/fixtures/toolcards/%s.omp.ansi", name);
    char *d = fs_read(path, NULL);
    if (!d) {
        fprintf(stderr, "missing fixture %s\n", path);
        exit(1);
    }
    memset(f, 0, sizeof *f);
    f->raw = str_split(d, "\n");
    cell_t st = {0};
    for (size_t i = 0; i < f->raw.n; i++) {
        cells_t c = {0};
        to_cells(f->raw.v[i], &st, &c);
        vec_push(&f->rows, c);
    }
    free(d);
    free(path);
}

static void free_fixture(fixture_t *f) {
    for (size_t i = 0; i < f->rows.n; i++) vec_free(&f->rows.v[i]);
    vec_free(&f->rows);
    strvec_free(&f->raw);
}

static void compare_rows(const char *name, fixture_t *fx, size_t start, const strvec_t *got);

/* compare `got` rows with the fixture rows starting at the first row containing `anchor` */
static void compare(const char *name, const char *anchor, const strvec_t *got) {
    fixture_t f;
    load_fixture(name, &f);
    size_t start = SIZE_MAX;
    for (size_t i = 0; i < f.raw.n && start == SIZE_MAX; i++) {
        char *p = tui_strip_ansi(f.raw.v[i]);
        if (strstr(p, anchor)) start = i;
        free(p);
    }
    CHECK(start != SIZE_MAX, "%s: anchor '%s' not in fixture", name, anchor);
    if (start != SIZE_MAX) compare_rows(name, &f, start, got);
    free_fixture(&f);
}

static char *stripped_trim(const char *s) {
    char *p = tui_strip_ansi(s);
    size_t n = strlen(p);
    while (n && p[n - 1] == ' ') p[--n] = 0;
    return p;
}

/* Replay specs (tests/tui/specs/<name>.json, the transcripts `compare.sh replay` resumed in omp): every tool
 * entry is rendered at width 120 and compared with the omp capture spec_<name>, each card located by its
 * first row after the previous card. */
static void run_spec(const char *name) {
    char *path = xasprintf("tests/tui/specs/%s.json", name);
    char *d = fs_read(path, NULL);
    json_t *spec = d ? json_parse_str(d) : NULL;
    CHECK(spec != NULL, "spec %s unreadable", path);
    char *fname = xasprintf("spec_%s", name);
    fixture_t f;
    load_fixture(fname, &f);
    size_t pos = 0;
    json_t *e;
    json_arr_foreach(spec, i, e) {
        const char *tool = json_get_str(e, "tool");
        if (!tool) continue;
        json_t *r = json_obj(), *content = json_arr(), *blk = json_obj();
        json_set_str(blk, "type", "text");
        json_set_str(blk, "text", json_get_str(e, "text") ? json_get_str(e, "text") : "");
        json_push(content, blk);
        json_set(r, "content", content);
        if (json_get(e, "details")) json_set(r, "details", json_clone(json_get(e, "details")));
        json_t *args = json_get(e, "args");
        /* github renders its own card only when the tool is registered (gh on PATH + github.enabled) */
        tc_call_t c = {.name = tool, .label = !strcmp(tool, "github") ? "GitHub" : NULL, .args = args,
                       .content = json_get_arr(r, "content"), .details = json_get_obj(r, "details"),
                       .has_result = true, .is_error = json_get_bool(e, "isError", false), .spinner = -1, .elapsed_ms = -1,
                       .cwd = "/work", .term_rows = 80};
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        /* the card's first non-blank row locates it (an inline eval result starts with a blank row) */
        size_t lead = 0;
        char *anchor = xstrdup("");
        while (lead < out.n) {
            free(anchor);
            anchor = stripped_trim(out.v[lead]);
            if (*anchor) break;
            lead++;
        }
        size_t start = SIZE_MAX;
        for (size_t k = pos + lead; k < f.raw.n && start == SIZE_MAX; k++) {
            char *p = stripped_trim(f.raw.v[k]);
            if (*anchor && !strcmp(p, anchor)) start = k - lead;
            free(p);
        }
        CHECK(start != SIZE_MAX, "%s: card %zu '%s' not found in fixture", name, i, anchor);
        if (start != SIZE_MAX) {
            compare_rows(fname, &f, start, &out);
            pos = start + out.n;
        }
        free(anchor);
        strvec_free(&out);
        json_free(r);
    }
    free_fixture(&f);
    json_free(spec);
    free(fname);
    free(d);
    free(path);
}

static void compare_rows(const char *name, fixture_t *fx, size_t start, const strvec_t *got) {
    fixture_t f = *fx;
    for (size_t r = 0; r < got->n; r++) {
        CHECK(start + r < f.rows.n, "%s: fixture too short", name);
        if (start + r >= f.rows.n) break;
        cells_t *want = &f.rows.v[start + r];
        cells_t have = {0};
        cell_t st = {0};
        to_cells(got->v[r], &st, &have);
        char *pg = tui_strip_ansi(got->v[r]);
        if (want->n != have.n) {
            char *pw = tui_strip_ansi(f.raw.v[start + r]);
            CHECK(false, "%s row %zu: %zu cells, want %zu\n  want |%s|\n  got  |%s|", name, r, have.n, want->n, pw, pg);
            free(pw);
        } else {
            for (size_t i = 0; i < want->n; i++)
                if (!cell_eq(&want->v[i], &have.v[i])) {
                    CHECK(false, "%s row %zu col %zu: '%s' fg=%s bg=%s attr=%d, want '%s' fg=%s bg=%s attr=%d\n  got |%s|", name, r,
                          i, have.v[i].ch, have.v[i].fg, have.v[i].bg, have.v[i].attr, want->v[i].ch, want->v[i].fg,
                          want->v[i].bg, want->v[i].attr, pg);
                    break;
                }
        }
        free(pg);
        vec_free(&have);
    }
}

/* whether any rendered row, stripped of styling, holds `needle` */
static bool has_row(const strvec_t *out, const char *needle) {
    bool found = false;
    for (size_t i = 0; i < out->n && !found; i++) {
        char *p = tui_strip_ansi(out->v[i]);
        found = strstr(p, needle) != NULL;
        free(p);
    }
    return found;
}

static json_t *J(const char *s) {
    json_t *j = json_parse_str(s);
    if (!j) {
        fprintf(stderr, "bad json in test: %s\n", s);
        exit(1);
    }
    return j;
}

/* jsonRows' rows of `src` without escapes, "\n"-joined; *cut set when the row limit cut them */
static char *json_plain(const char *src, tui_json_limits_t lim, bool hide_meta, bool *cut) {
    json_t *v = J(src);
    strvec_t rows = {0};
    tui_json_rows(v, &lim, hide_meta ? tc_meta_keys : NULL, &rows, cut);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < rows.n; i++) {
        char *p = tui_strip_ansi(rows.v[i]);
        sb_appendf(&b, "%s%s", i ? "\n" : "", p);
        free(p);
    }
    strvec_free(&rows);
    json_free(v);
    return sb_detach(&b);
}

static const char *lsp_label(const char *tool) { return !strcmp(tool, "lsp") ? "LSP" : NULL; }

static tc_call_t call(const char *name, const json_t *args, const json_t *result, bool is_error) {
    tc_call_t c = {.name = name, .args = args, .spinner = -1, .elapsed_ms = -1, .cwd = "/work", .term_rows = 50};
    if (result) {
        c.content = json_get_arr(result, "content");
        c.details = json_get_obj(result, "details");
        c.has_result = true;
    }
    c.is_error = is_error;
    return c;
}

/* an incoming IRC card's rows */
static void irc_rows(const char *from, const char *body, const char *age, bool expanded, int width, strvec_t *out) {
    tui_node_t *n = tc_irc_card(from, body, age ? now_ms() - 5000 : 0, false, age, expanded);
    tui_paint_env_t *env = tui_paint_env_new();
    const tui_block_t *b = tui_paint_node(env, n, width, -1);
    for (size_t i = 0; i < b->rows.n; i++) strvec_push(out, b->rows.v[i]);
    tui_node_unref(n);
    tui_paint_env_free(env);
}

static void run(const char *fixture, const char *anchor, const char *name, const char *args, const char *result, bool err) {
    json_t *a = J(args), *r = result ? J(result) : NULL;
    tc_call_t c = call(name, a, r, err);
    strvec_t out = {0};
    tc_render(&c, 120, &out);
    compare(fixture, anchor, &out);
    strvec_free(&out);
    json_free(a);
    json_free(r);
}

/* ---------- the nodes of a call ---------- */

/* `n` for the terminal: `kind#key{props}[children]`, without `term` */
static void wire(const tui_node_t *n, sb_t *b) {
    json_t *props = json_clone(tui_node_props(n));
    json_free(json_take(props, "term"));
    char *p = json_dump(props, 0);
    sb_appendf(b, "%s#%s%s", tui_node_kind(n), tui_node_key(n) ? tui_node_key(n) : "", p);
    free(p);
    json_free(props);
    if (!tui_node_count(n)) return;
    sb_putc(b, '[');
    for (size_t i = 0; i < tui_node_count(n); i++) wire(tui_node_at(n, i), b);
    sb_putc(b, ']');
}

static char *described(tc_call_t c) {
    tui_node_t *n = tc_describe(&c);
    sb_t b = SB_INIT;
    if (n) wire(n, &b);
    tui_node_unref(n);
    return sb_detach(&b);
}

static bool shows(const char *wire, const char *part) {
    if (strstr(wire, part)) return true;
    fprintf(stderr, "no %s in %s\n", part, wire);
    return false;
}

/* fills the stack the next call uses, so that a string it forgets to start shows in its output */
static __attribute__((noinline)) void dirty_stack(void) {
    volatile char junk[16384];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = i % 97 ? 'j' : 0;
}

static void test_nodes(void) {
    json_t *args = J("{\"command\":\"ls\"}"), *res = J("{\"content\":[{\"type\":\"text\",\"text\":\"a\"}],\"details\":{}}");
    tc_call_t c = call("bash", args, NULL, false);
    char *w;
#define NODE(what, ...)                                                                                    \
    do {                                                                                                   \
        const char *const parts[] = {__VA_ARGS__};                                                         \
        w = described(c);                                                                                  \
        for (size_t i_ = 0; i_ < ARRAY_LEN(parts); i_++) CHECK(shows(w, parts[i_]), "node: %s", what);     \
        free(w);                                                                                           \
    } while (0)
    /* a call's life */
    NODE("pending", "\"status\":\"pending\"");
    c.exec_started = true, c.elapsed_ms = 1500;
    NODE("running", "\"status\":\"running\"", "\"age\":1500");
    c.sealed = true;
    NODE("aborted", "\"status\":\"cancelled\"", "\"note\":\"cancelled\"");
    c = call("bash", args, res, false);
    NODE("done", "\"status\":\"done\"", "\"collapsed\":true", "\"text\":\"a\"");
    c.fold = -1, c.expanded = true;
    NODE("unfolded", "\"collapsed\":false");
    c = call("bash", args, res, true);
    NODE("failed", "\"status\":\"error\"");
    json_free(args);
    json_free(res);

    /* matches by file: the first two while folded, all of them unfolded */
    args = J("{\"pattern\":\"x+\",\"path\":\"src\"}");
    res = J("{\"content\":[],\"details\":{\"matchCount\":3,\"fileCount\":3,\"scopePath\":\"src\","
            "\"displayContent\":\"# src/\\n## a.c\\n*3│x\\n 4│\\u001b[31my\\n*9│x\\n## b.c\\n*1│x\\n\\n# c.c\\n*1│x\"}}");
    c = call("grep", args, res, false);
    NODE("grep", "\"meta\":[\"in src\",\"3 matches · 3 files\"]", "{\"t\":\"+\",\"s\":\"syntaxKeyword\"}", "col#f:src/a.c{",
         "\"nums\":[3,4,9]", "\"marks\":[{\"line\":3,\"tone\":\"accent\"},{\"line\":9,\"tone\":\"accent\"}]", "2 matches", "f:src/b.c",
         "1 more file");
    w = described(c);
    CHECK(!strstr(w, "f:c.c"), "a folded grep has a third file");
    CHECK(!strstr(w, "u001b") && !strchr(w, 0x1b), "an escape on the wire");
    free(w);
    c.expanded = true;
    NODE("grep unfolded", "col#f:c.c{");
    json_free(args);
    json_free(res);

    args = J("{\"path\":\"src/*.{c,h}\"}");
    res = J("{\"content\":[],\"details\":{\"fileCount\":2,\"files\":[\"src/a b.c\",\"src/d/\"],\"cwd\":\"/work\"}}");
    c = call("glob", args, res, false);
    NODE("glob", "[{\"t\":\"src/\"},{\"t\":\"*\",\"s\":\"syntaxKeyword\"}", "\"href\":\"file:///work/src/a%20b.c\"", "\"name\":\"folder\"");
    json_free(args);
    json_free(res);

    args = J("{\"query\":\"retry\"}");
    res = J("{\"content\":[],\"details\":{\"query\":\"retry\",\"cwd\":\"/work\",\"stats\":{\"requests\":4,\"failed\":1,\"filesRead\":2},"
            "\"hits\":[{\"rel\":\"a.c\",\"contentScore\":0.81,\"linesSeen\":40,\"ranges\":[{\"start\":7,\"end\":8,\"p\":0.8,"
            "\"snippet\":\"int a;\\nint b;\"},{\"start\":1,\"end\":1,\"p\":0.5,\"snippet\":\"second\"}]}]}}");
    c = call("find", args, res, false);
    NODE("find", "\"1 hit · 2 files\"", "1/4 requests failed", "\"value\":0.81", "0.81", "\"start\":7", "\"text\":\"int a;\\nint b;\"");
    w = described(c);
    CHECK(!strstr(w, "second"), "a folded find has a hit's second passage");
    free(w);
    json_free(args);
    json_free(res);

    args = J("{\"ops\":[{\"pat\":\"f( $A )\",\"out\":\"g($A)\"}],\"paths\":[\"src\"]}");
    res = J("{\"content\":[],\"details\":{\"totalReplacements\":2,\"filesTouched\":1,\"displayContent\":"
            "\"# a.c (2 replacements)\\n-3│f(1)\\n+3│g(1)\\n-9│f(2)\\n+9│g(2)\"}}");
    c = call("ast_edit", args, res, false);
    NODE("ast_edit", "\"target\":\"a.c\"", "\"proposed\"", "@@ -3 +3 @@\\n-f(1)\\n+g(1)\\n@@ -9 +9 @@\\n-f(2)\\n+g(2)");
    json_free(args);
    json_free(res);

    /* an edit that only adds, or only removes, names one count */
    args = J("{\"path\":\"a.c\"}");
    res = J("{\"content\":[],\"details\":{\"path\":\"a.c\",\"op\":\"update\",\"diff\":\" 1|a\\n+2|b\\n+3|c\"}}");
    c = call("edit", args, res, false);
    dirty_stack();
    NODE("edit that adds", "\"meta\":[\"+2\"]");
    json_free(res);
    res = J("{\"content\":[],\"details\":{\"path\":\"a.c\",\"op\":\"update\",\"diff\":\" 1|a\\n-2|b\"}}");
    c = call("edit", args, res, false);
    dirty_stack();
    NODE("edit that removes", "\"meta\":[\"\xe2\x88\x92" "1\"]");
    json_free(args);
    json_free(res);
#undef NODE
}

int main(void) {
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    /* the captures ran in tmux: no U+FE0F forms, one-cell status slots use their text fallbacks (✓ ▲ ■ ▣) */
    tui_sym_set_emoji(false, false);

    { /* word diffs keep each side's exact text and tab indent; whitespace is no change; past the budget no marks
       * (omp 6d1f6ddfa6, 7f42c36046, 51a7643cca) */
        strvec_t out = {0};
        tui_diff_rows("-1|\tif (ready)\n+1|\tif (ready && staged)", NULL, NULL, &out);
        char *r0 = out.n > 0 ? tui_strip_ansi(out.v[0]) : xstrdup(""), *r1 = out.n > 1 ? tui_strip_ansi(out.v[1]) : xstrdup("");
        CHECK(out.n == 2 && str_eq(r0, "  -1\xe2\x94\x82 \xe2\x86\x92 if (ready)") && str_eq(r1, "   +\xe2\x94\x82 \xe2\x86\x92 if (ready && staged)"),
              "tab indent kept in word diff: [%s] [%s]", r0, r1);
        CHECK(out.n == 2 && strstr(out.v[1], "\x1b[7m&& staged\x1b[27m"), "changed words marked");
        free(r0), free(r1);
        strvec_free(&out);
        tui_diff_rows("-1|let x = 1;\n+1|let  x = 2;", NULL, NULL, &out);
        CHECK(out.n == 2 && strstr(out.v[0], "\x1b[7m1\x1b[27m") && strstr(out.v[1], "\x1b[7m2\x1b[27m") &&
                  !strstr(out.v[1], "\x1b[7m \x1b[27m") && !strstr(out.v[1], "\x1b[7m  "),
              "whitespace shifts are no change");
        strvec_free(&out);
        sb_t a = SB_INIT, b = SB_INIT;
        sb_append(&a, "-1|");
        sb_append(&b, "+1|");
        for (int i = 0; i < 256; i++) sb_append(&a, "\xe5\xb1\xb1"), sb_append(&b, "\xe5\xb7\x9d"); /* 山 / 川 */
        sb_putc(&a, '\n');
        sb_append(&a, sb_cstr(&b));
        tui_diff_rows(sb_cstr(&a), NULL, NULL, &out);
        CHECK(out.n == 2 && !strstr(out.v[0], "\x1b[7m") && !strstr(out.v[1], "\x1b[7m"), "divergent rows stay unmarked");
        strvec_free(&out);
        sb_free(&a);
        sb_free(&b);
    }
    { /* answerless web search: no Answer section, each source shows its cleaned excerpt (omp e42b1f9e89) */
        json_t *a = J("{\"query\":\"q\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"1. A\\n2. B\"}],\"details\":{\"response\":{"
                      "\"provider\":\"parallel\",\"sources\":[{\"title\":\"A\",\"url\":\"https://a.example/x\","
                      "\"snippet\":\"```\\n\\tfirst   line\\r\\n---\\nsecond\"},{\"title\":\"B\",\"url\":\"https://b.example\"}]}}}");
        tc_call_t c = call("web_search", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        CHECK(!has_row(&out, "Answer") && has_row(&out, "first line") && !has_row(&out, "second") && !has_row(&out, "1. A"),
              "answerless web search collapsed");
        strvec_free(&out);
        c.expanded = true;
        tc_render(&c, 120, &out);
        CHECK(has_row(&out, "first line") && has_row(&out, "second"), "answerless web search expanded");
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    { /* bash: the intent label heads the card muted; the footer is icon chips (omp 4d08e232b3, f343972602) */
        json_t *a = J("{\"command\":\"npm run dev\",\"i\":\"Starting the dev server: watch it come up\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"up\"}],\"details\":{\"service\":{\"name\":\"dev\","
                      "\"state\":\"running\",\"ready\":false,\"timedOut\":true,\"pid\":42},\"timeoutDisabled\":true}}");
        tc_call_t c = call("bash", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        CHECK(has_row(&out, "Starting the dev server") && !has_row(&out, "watch it"), "bash intent header");
        CHECK(has_row(&out, "dev \xc2\xb7 \xe2\x9c\x93 running \xc2\xb7 \xe2\x96\xb2 ready timed out \xc2\xb7 #42 \xc2\xb7 "),
              "bash service chips");
        for (size_t q = 0; q < out.n && getenv("TC_DEBUG"); q++) fprintf(stderr, "%s\n", out.v[q]);
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    { /* formatAge: a year or more reads in years (omp f20951a27f) */
        char *a = tc_format_age(23LL * 365 * 86400 + 86400), *b = tc_format_age(40LL * 86400);
        CHECK(!strcmp(a, "23y ago") && !strcmp(b, "1mo ago"), "format age: %s / %s", a, b);
        free(a);
        free(b);
    }

    run("bash1", "\xe2\x95\xad", "bash", "{\"command\":\"echo hi; ls\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"hi\\na.txt\\nlong.txt\\nsrc\"}],"
        "\"details\":{\"exitCode\":0,\"wallTimeMs\":31,\"timeoutSeconds\":300}}",
        false);
    run("basherr", "\xe2\x95\xad", "bash", "{\"command\":\"echo oops; exit 3\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"oops\\n\\n\\n[ended by exit/errexit]\\n\\n[exit code 3]\"}],"
        "\"details\":{\"exitCode\":3,\"wallTimeMs\":72,\"timeoutSeconds\":300}}",
        true);
    /* shell highlighting of the command row (Sublime Bash scopes: keywords, options, quotes, vars, redirects) */
    run("bashhl", "\xe2\x95\xad", "bash", "{\"command\":\"if test -n \\\"$HOME\\\"; then FOO=1 echo 'x' \\\"y $HOME\\\" 2>/dev/null\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"bash: -c: line 2: syntax error: unexpected end of file from `if' command on line 1\\n\\n[exit code 2]\"}],"
        "\"details\":{\"exitCode\":2,\"wallTimeMs\":17,\"timeoutSeconds\":300}}",
        true);
    { /* tool commands run inside bash draw as nested cards (tools/tool-commands.ts renderToolCommandDispatch): a sole
       * executed command's card stands for the whole output (no Output section); otherwise the cards sit between the
       * command and the Output section, `--help` as one line (captures of omp 19.1.0) */
        static const struct {
            const char *fixture, *command, *result;
        } TC[] = {
            {"bashtc1", "lsp status", "{\"content\": [{\"type\": \"text\", \"text\": \"No language servers configured for this project\\n\"}], \"details\": {\"wallTimeNoticeEmitted\": false, \"timeoutSeconds\": 300, \"wallTimeMs\": 27.4, \"toolCommands\": [{\"tool\": \"lsp\", \"mode\": \"execute\", \"exitCode\": 0, \"args\": {\"action\": \"status\"}, \"tier\": \"read\", \"inner\": {\"action\": \"status\", \"success\": true, \"request\": {\"action\": \"status\"}}}]}, \"isError\": false}"},
            {"bashtc2", "lsp status; lsp --help >/dev/null; echo hi", "{\"content\": [{\"type\": \"text\", \"text\": \"No language servers configured for this project\\nhi\\n\"}], \"details\": {\"wallTimeNoticeEmitted\": false, \"timeoutSeconds\": 300, \"wallTimeMs\": 27.4, \"toolCommands\": [{\"tool\": \"lsp\", \"mode\": \"execute\", \"exitCode\": 0, \"args\": {\"action\": \"status\"}, \"tier\": \"read\", \"inner\": {\"action\": \"status\", \"success\": true, \"request\": {\"action\": \"status\"}}}, {\"tool\": \"lsp\", \"mode\": \"help\", \"exitCode\": 0}]}, \"isError\": false}"},
        };
        for (size_t i = 0; i < ARRAY_LEN(TC); i++) {
            json_t *a = json_obj();
            json_set_str(a, "command", TC[i].command);
            json_t *r = J(TC[i].result);
            tc_call_t c = call("bash", a, r, false);
            c.label_of = lsp_label;
            strvec_t out = {0};
            tc_render(&c, 120, &out);
            compare(TC[i].fixture, "\xe2\x95\xad", &out);
            strvec_free(&out);
            json_free(a);
            json_free(r);
        }
        CHECK(tc_bash_sole_invocation("lsp status --file 'a b.c'", "lsp") && !tc_bash_sole_invocation("lsp status | cat", "lsp") &&
                  !tc_bash_sole_invocation("lspx status", "lsp") && !tc_bash_sole_invocation("lsp \"$X\"", "lsp") &&
                  tc_bash_sole_invocation("lsp '$X'", "lsp") && !tc_bash_sole_invocation("FOO=1 lsp status", "lsp"),
              "isSoleInvocation");
        /* a nested propose paints omp's `propose` look over the command-tool column: the success mark alone, the label
         * row, then the text (checked against omp 19.4.0 in tests/tui/compare.sh, in and out of plan mode; 19.7.0 replay) */
        json_t *a = J("{\"command\":\"propose retry\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"No plan is awaiting approval\\n\"}],\"details\":{\"exitCode\":1,"
                      "\"toolCommands\":[{\"tool\":\"propose\",\"mode\":\"execute\",\"exitCode\":1,\"args\":{\"title\":\"retry\"}}]}}");
        tc_call_t c = call("bash", a, r, true);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        size_t k = 0;
        for (; k < out.n; k++) {
            char *p = stripped_trim(out.v[k]);
            bool hit = strstr(p, "$ propose retry") != NULL;
            free(p);
            if (hit) break;
        }
        /* the card leads the Output section (omp 18a893ec37) */
        char *r1 = k + 2 < out.n ? stripped_trim(out.v[k + 2]) : xstrdup(""), *r2 = k + 3 < out.n ? stripped_trim(out.v[k + 3]) : xstrdup("");
        CHECK(str_starts(r1, "\xe2\x94\x82 \xe2\x9c\x93   ") && str_starts(r2, "\xe2\x94\x82 Propose retry   ") && has_row(&out, "No plan is awaiting approval"),
              "nested propose: '%s' / '%s'", r1, r2);
        free(r1), free(r2);
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    run("write1", "Write:", "write", "{\"path\":\"new.txt\",\"content\":\"alpha\\\\nbeta\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"details\":{}}", false);
    run("todo1", "Todo 3", "todo", "{\"op\":\"init\",\"items\":[\"first task\",\"second task\",\"third\"]}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"phases\":[{\"name\":\"Tasks\",\"tasks\":["
        "{\"content\":\"first task\",\"status\":\"in_progress\"},{\"content\":\"second task\",\"status\":\"pending\"},"
        "{\"content\":\"third\",\"status\":\"pending\"}]}]}}",
        false);
    run("grep1", "Grep:", "grep", "{\"pattern\":\"hello\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"matchCount\":2,\"fileCount\":2,\"scopePath\":\".\","
        "\"files\":[\"a.txt\",\"src/util.c\"],\"displayContent\":\"# a.txt#13A8\\n*1\xe2\x94\x82hello\\n 2\xe2\x94\x82world\\n"
        " 3\xe2\x94\x82line3\\n\\n# src/\\n## util.c#CE50\\n 1\xe2\x94\x82#include <stdio.h>\\n*2\xe2\x94\x82void hello(void) { puts(\\\"hello\\\"); }\"}}",
        false);
    { /* a task result saved without `results` (an aborted or synthetic one) draws as the plain result (omp 6c24e5233d) */
        json_t *a = J("{\"agent\":\"explore\",\"task\":\"look\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"Aborted\\tby user\\u0007\"}],\"details\":{\"__synthetic\":true}}");
        tc_call_t c = call("task", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 100, &out);
        CHECK(has_row(&out, "Task: explore") && has_row(&out, "Aborted   by user"), "saved task result without results");
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    run("glob1", "Glob:", "glob", "{\"path\":\"**/*.c\"}",
        "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"fileCount\":2,\"scopePath\":\".\","
        "\"files\":[\"src/main.c\",\"src/util.c\"]}}",
        false);
    { /* the glob head: `pattern` scoped under `path`, wildcards, classes and alternations highlighted, a URL-led `;`
       * list kept whole, home shortened (omp 8d4714b148, 9707fcf467) */
        static const struct { const char *args, *plain, *op; } G[] = {
            {"{\"path\":\"src\",\"pattern\":\"**/*.{ts,tsx}\"}", "Glob: src/**/*.{ts,tsx}", "{"},
            {"{\"path\":\"a/[!x]?.c;b\"}", "Glob: a/[!x]?.c;b", "[!"},
            {"{\"path\":\"https://x.dev/a;b*\"}", "Glob: https://x.dev/a;b*", NULL},
            {"{\"paths\":[\"a\",\"b/*\"]}", "Glob: a;b/*", "*"},
        };
        for (size_t i = 0; i < ARRAY_LEN(G); i++) {
            json_t *a = J(G[i].args);
            tc_call_t c = call("glob", a, NULL, false);
            strvec_t out = {0};
            tc_render(&c, 120, &out);
            CHECK(has_row(&out, G[i].plain), "glob head %s", G[i].args);
            char *kw = G[i].op ? tc_fg(TUI_TC_SYNTAX_KEYWORD, G[i].op) : tc_fg(TUI_TC_SYNTAX_KEYWORD, "*");
            CHECK(out.n && (G[i].op ? strstr(out.v[0], kw) != NULL : strstr(out.v[0], kw) == NULL), "glob operators %s: %s",
                  G[i].args, out.n ? out.v[0] : "");
            free(kw);
            strvec_free(&out);
            json_free(a);
        }
    }
    {
        json_t *a = J("{\"path\":\"a.txt\"}"), *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{}}");
        tc_call_t c = call("read", a, r, false);
        strvec_t out = {0};
        tc_render_read_group(&c, 1, 120, &out);
        compare("read1", "Read a.txt", &out);
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    /* edit: numbered diff with a single-line replacement (inverse word diff, deduped gutter) and an insertion */
    {
        char *dir = xstrdup("/work/a.txt"); /* inside the cwd: shown relative */
        json_t *a = J("{\"input\":\"[a.txt#13A8]\\nPUT 2.=2:\\n+WORLD\\nPUT >3:\\n+added\"}");
        json_t *r = json_obj();
        json_t *content = J("[{\"type\":\"text\",\"text\":\"x\"}]");
        json_set(r, "content", content);
        json_t *d = json_obj();
        json_set_str(d, "path", dir);
        json_set_str(d, "diff", " 1|hello\n-2|world\n+2|WORLD\n 3|line3\n+4|added");
        json_set(r, "details", d);
        tc_call_t c = call("edit", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        compare("edit1", "Edit:", &out);
        strvec_free(&out);
        json_free(a);
        json_free(r);
        free(dir);
    }
    /* user `!cmd` execution frame: header, output pane (trailing blank row of "oops\n"), `exit 3` in the bottom border */
    {
        tc_bang_t b = {.command = "echo oops; exit 3", .output = "oops\n", .exit_code = 3, .spinner = -1, .term_rows = 50};
        strvec_t out = {0};
        tc_render_bang(&b, 120, &out);
        strvec_t rows = {0};
        for (size_t i = 1; i < out.n; i++) strvec_push(&rows, out.v[i]); /* from the header row on */
        compare("bangerr", "$ echo oops", &rows);
        strvec_free(&rows);
        strvec_free(&out);
    }
    /* replayed transcripts (tests/tui/specs) against omp captures (omp 19.4.0) */
    /* urlwrite: agent:// / cfg:// / proc:// writes as omp 19.8.6's write cards, not the file box */
    static const char *const SPECS[] = {"ws",   "goal",   "find",    "ast",     "ask",     "debug",   "task",    "wait",
                                        "lsp1", "lsp2",   "cells",   "github",  "ghwatch", "located", "urlwrite"};
    for (size_t i = 0; i < ARRAY_LEN(SPECS); i++) run_spec(SPECS[i]);
    /* a URL write while it streams: nothing while the path could still become a card URL, then the pending card with
     * the message quoted; expanded, a peer message shows whole, wrapped to the card */
    {
        json_t *a = J("{\"path\":\"agent://Rev\"}");
        tc_call_t c = call("write", a, NULL, false);
        strvec_t out = {0};
        tc_render(&c, 60, &out);
        CHECK(out.n == 0, "a streaming card URL draws nothing (%zu rows)", out.n);
        json_free(a);
        a = J("{\"path\":\"agent://Rev\",\"content\":\"one two three four five six seven eight nine ten eleven twelve\\nb\\nc\\nd\"}");
        c = call("write", a, NULL, false);
        tc_render(&c, 60, &out);
        char *head = out.n ? stripped_trim(out.v[0]) : xstrdup("");
        char *want = xasprintf("%s IRC %s Rev", tui_sym("status.pending"), tui_sym("nav.selected"));
        CHECK(str_eq(head, want), "pending message head: '%s'", head);
        CHECK(!has_row(&out, "Write") && has_row(&out, "\xe2\x80\xa6 +1 more lines"), "collapsed quote");
        free(want), free(head);
        strvec_free(&out);
        c.expanded = true;
        tc_render(&c, 40, &out);
        CHECK(out.n == 6 && has_row(&out, "twelve") && !has_row(&out, "more lines"), "expanded message wraps whole (%zu rows)", out.n);
        strvec_free(&out);
        json_free(a);
        /* a file path keeps the file box even while its first letters could start a card URL's scheme, once settled */
        a = J("{\"path\":\"cfg.txt\",\"content\":\"x\"}");
        c = call("write", a, NULL, false);
        tc_render(&c, 60, &out);
        CHECK(has_row(&out, "Write: ") && has_row(&out, "cfg.txt"), "file write box");
        strvec_free(&out);
        json_free(a);
    }
    /* a nested generic command collapses to one row, its args on the title row, the tool's icon muted (failures keep the
     * error glyph), no "(no output)" note when the run's output section carries the output (omp cbc6632625) */
    {
        json_t *a = J("{\"command\":\"zzz --a 1; mcp__srv_look; echo done\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"done\\n\"}],\"details\":{\"toolCommands\":["
                      "{\"tool\":\"zzz\",\"mode\":\"execute\",\"exitCode\":0,\"args\":{\"a\":1}},"
                      "{\"tool\":\"mcp__srv_look\",\"mode\":\"execute\",\"exitCode\":3,\"args\":{\"q\":\"x\"}}]}}");
        tc_call_t c = call("bash", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 100, &out);
        CHECK(has_row(&out, "\xf0\x9f\x9b\xa0 zzz a=1") && has_row(&out, "\xe2\x9c\x98 srv/look q=\"x\"") &&
                  !has_row(&out, "(no output)") && !has_row(&out, "\xe2\x94\x94\xe2\x94\x80 a=1"),
              "nested generic commands");
        strvec_free(&out);
        json_free(r);
        json_free(a);
    }
    /* a failed edit names files of the home directory with `~` (omp 1f364ecd89) */
    {
        char *text = xasprintf("{\"content\":[{\"type\":\"text\",\"text\":\"File not found: %s/x/a.c\"}],\"details\":{}}", getenv("HOME"));
        json_t *args = J("{\"input\":\"\"}"), *r = J(text);
        tc_call_t c = call("edit", args, r, true);
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "File not found: ~/x/a.c"), "home path in an edit error");
        strvec_free(&out);
        json_free(args), json_free(r);
        free(text);
    }
    /* a wait card standing for a run (omp ce9089fdf8, 7225e56fcd): the waits counted in the head, the jobs' reported
     * output under it, the cut-short wait drawing the output instead of "interrupted by message" (checked side by side
     * with omp 19.7.0 replays) */
    {
        json_t *run = J("{\"waits\":3,\"earlierMs\":10,\"reports\":[{\"id\":\"bg_1\",\"type\":\"bash\",\"lines\":[\"ERR a\",\"ERR b\"],"
                        "\"omitted\":3,\"stopped\":true}]}");
        json_t *poll = J("{\"content\":[],\"details\":{\"op\":\"wait\",\"jobs\":[{\"id\":\"bg_1\",\"type\":\"bash\",\"status\":\"running\","
                         "\"label\":\"make\",\"durationMs\":5}]}}");
        tc_call_t c = call("wait", NULL, poll, false);
        c.run = run;
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(out.n >= 6 && has_row(&out, "waiting on 1 job 3 waits") &&
                  has_row(&out, "\xe2\x93\x98 Background job output bg_1 (5 lines)") && has_row(&out, "   \xe2\x80\xa6 3 more lines") &&
                  has_row(&out, "   ERR b") && has_row(&out, "Matched too often: notify is off for it"),
              "wait run card");
        strvec_free(&out);
        json_t *cut = J("{\"content\":[],\"details\":{\"op\":\"wait\",\"interrupted\":true}}");
        c = call("wait", NULL, cut, false);
        c.run = run;
        tc_render(&c, 80, &out);
        CHECK(!has_row(&out, "interrupted by message") && has_row(&out, "ERR a"), "wait run cut short by its output");
        strvec_free(&out);
        c.run = NULL;
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "interrupted by message"), "lone interrupted wait");
        strvec_free(&out);
        json_free(cut);
        json_free(poll);
        json_free(run);
    }
    /* omp 093f499464: the started ask call paints no transcript card (the ask panel over the composer owns the
     * questions while they wait); the result card draws each field's question over its answer. The spec_ask capture
     * predates HTML forms (recapture pending), so check the shapes here. */
    {
        char *d = fs_read("tests/tui/specs/ask.json", NULL);
        json_t *spec = d ? json_parse_str(d) : NULL;
        free(d);
        CHECK(spec != NULL, "ask spec");
        const json_t *e = json_at(spec, 1);
        tc_call_t c = call("ask", json_get(e, "args"), NULL, false);
        c.exec_started = c.args_complete = true;
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(out.n == 0, "ask started call paints nothing");
        strvec_free(&out);
        json_t *r = json_obj(), *content = json_arr(), *blk = json_obj();
        json_set_str(blk, "type", "text");
        json_set_str(blk, "text", json_get_str(e, "text"));
        json_push(content, blk);
        json_set(r, "content", content);
        json_set(r, "details", json_clone(json_get(e, "details")));
        c = call("ask", json_get(e, "args"), r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, " Session store") && has_row(&out, "\xe2\x9c\x93 Redis: shared") && has_row(&out, "\xe2\x9c\x93 7") &&
                  !has_row(&out, "auto-selected"),
              "ask answers");
        strvec_free(&out);
        json_free(r);
        e = json_at(spec, 3);
        r = json_obj();
        json_set(r, "content", json_arr());
        json_set(r, "details", json_clone(json_get(e, "details")));
        c = call("ask", json_get(e, "args"), r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "x, Other: z") && has_row(&out, "line two") && has_row(&out, "\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2") &&
                  !has_row(&out, "hunter2") && has_row(&out, "auto-selected after timeout"),
              "ask timed out answers");
        strvec_free(&out);
        json_free(r);
        e = json_at(spec, 5);
        r = json_obj();
        content = json_arr();
        blk = json_obj();
        json_set_str(blk, "type", "text");
        json_set_str(blk, "text", json_get_str(e, "text"));
        json_push(content, blk);
        json_set(r, "content", content);
        c = call("ask", json_get(e, "args"), r, true);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "Ask") && has_row(&out, "Ask tool was cancelled by the user"), "ask cancelled");
        strvec_free(&out);
        json_free(r);
        json_free(spec);
    }
    /* omp bd542d4521: an ask call whose html still streams draws the draft form in a pending frame, the html cut before
     * an unfinished tag and a trailing partial entity */
    {
        json_t *a = J("{\"html\":\"<form><p>Tom &amp; Jerry &am\"}");
        tc_call_t c = call("ask", a, NULL, false);
        strvec_t out = {0};
        tc_render(&c, 60, &out);
        CHECK(has_row(&out, "Ask") && has_row(&out, "Tom & Jerry") && !has_row(&out, "&am"), "ask draft cuts a partial entity");
        strvec_free(&out);
        json_free(a);
        a = J("{\"html\":\"<form><fieldset><legend>Pick</legend><label><input type=\\\"radio\\\" name=\\\"a\\\" value=\\\"x\\\" "
              "checked> X</label><label><input type=\\\"ra\"}");
        c = call("ask", a, NULL, false);
        tc_render(&c, 60, &out);
        CHECK(has_row(&out, "Pick") && has_row(&out, "\xe2\x97\x89 X") && !has_row(&out, "type="), "ask draft cuts a partial tag");
        strvec_free(&out);
        json_free(a);
        /* code wider than the frame wraps under its indent; nothing of it is cut (blockLines) */
        a = J("{\"html\":\"<form><pre>int first_argument, int second_argument, int last_argument</pre><p>x\"}");
        c = call("ask", a, NULL, false);
        tc_render(&c, 40, &out);
        CHECK(has_row(&out, "  int first_argument, int") && has_row(&out, "  second_argument, int last_argument") && !has_row(&out, "\xe2\x80\xa6"),
              "ask draft wraps wide code");
        strvec_free(&out);
        json_free(a);
    }
    /* omp 49a85ef0f8 (generic-painters.test.tsx): one renderer for JSON bodies; wide containers open `open` levels,
     * deeper ones preview; long arrays strip, pack and split into index ranges; multi-line strings continue under
     * their quote */
    {
        const tui_json_limits_t none = {.open = 0, .rows = INT_MAX, .scalar = INT_MAX}, open1 = {.open = 1, .rows = INT_MAX, .scalar = INT_MAX};
        bool cut = false;
        char *s = json_plain("{\"libraries\":[{\"id\":\"/facebook/react\",\"stars\":230000},{\"id\":\"/vercel/next.js\",\"stars\":130000}],"
                             "\"ok\":true}",
                             open1, false, &cut);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2 libraries [2]\n"
                        "    \xe2\x94\x9c\xe2\x94\x80 0: {id: \"/facebook/react\", stars: 230000}\n"
                        "    \xe2\x94\x94\xe2\x94\x80 1: {id: \"/vercel/next.js\", stars: 130000}\n"
                        "  \xe2\x80\xa2 ok: true") && !cut,
              "json opens one level: %s", s);
        free(s);
        sb_t flags = SB_INIT, nums = SB_INIT, ids = SB_INIT;
        static const int RUNS[][2] = {{0, 13}, {14, 28}, {29, 30}, {36, 37}, {49, 51}, {56, 59}};
        for (int i = 0; i < 69; i++) {
            bool on = false;
            for (size_t r = 0; r < ARRAY_LEN(RUNS); r++) on |= i >= RUNS[r][0] && i < RUNS[r][1];
            sb_appendf(&flags, "%s%s", i ? "," : "[", on ? "true" : "false");
        }
        sb_append(&flags, "]");
        for (int i = 0; i < 23; i++) sb_appendf(&nums, "%s%d", i ? "," : "[", i * 7);
        sb_append(&nums, "]");
        for (int i = 0; i < 345; i++) sb_appendf(&ids, "%s{\"id\":%d}", i ? "," : "[", i);
        sb_append(&ids, "]");
        s = json_plain(sb_cstr(&flags), none, false, NULL);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2  0  "
                        "\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0 "
                        "\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa1\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0 "
                        "\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa1\xe2\x96\xa0 "
                        "\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa0\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1 "
                        "\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa0\n"
                        "  \xe2\x80\xa2 50  "
                        "\xe2\x96\xa0\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa0\xe2\x96\xa1 "
                        "\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1\xe2\x96\xa1"),
              "json boolean strip: %s", s);
        free(s);
        char *used = xasprintf("{\"used\":%s}", sb_cstr(&flags));
        s = json_plain(used, none, false, NULL);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2 used: (69) 34 true, 35 false \xc2\xb7 true at 0\xe2\x80\xa5" "12 14\xe2\x80\xa5" "27 29 36 "
                        "49\xe2\x80\xa5" "50 56\xe2\x80\xa5" "58"),
              "json boolean counts: %s", s);
        free(s);
        free(used);
        s = json_plain(sb_cstr(&nums), none, false, NULL);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2  0    0   7  14  21  28  35  42  49  56  63\n"
                        "  \xe2\x80\xa2 10   70  77  84  91  98 105 112 119 126 133\n"
                        "  \xe2\x80\xa2 20  140 147 154"),
              "json packed numbers: %s", s);
        free(s);
        s = json_plain(sb_cstr(&ids), open1, false, NULL);
        CHECK(str_starts(s, "\xe2\x94\x94 \xe2\x80\xa2   0\xe2\x80\xa5" "99   [{id: 0}, {id: 1}, ") &&
                  strstr(s, "\n  \xe2\x80\xa2 300\xe2\x80\xa5" "344  [{id: 300}, {id: 301}, "),
              "json index ranges: %s", s);
        size_t nrows = 1;
        for (const char *p = s; *p; p++) nrows += *p == '\n';
        CHECK(nrows == 4, "json index ranges: %zu rows", nrows);
        free(s);
        sb_free(&flags), sb_free(&nums), sb_free(&ids);
        s = json_plain("{\"span\":{\"name\":\"highlight_batch\",\"args\":{\"stream\":0,\"start\":0,\"lines\":70,\"tag\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"},"
                       "\"ts\":62.5},\"i\":\"hidden\"}",
                       none, true, NULL);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2 span: {name: \"highlight_batch\", args: {\xe2\x80\xa6}, ts: 62.5}"), "json preview: %s", s);
        free(s);
        s = json_plain("{\"code\":\"a = 1\\nb = 2\\nc = 3\",\"ok\":true}", none, false, NULL);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2 code: \"a = 1\n           b = 2\n           c = 3\"\n  \xe2\x80\xa2 ok: true"),
              "json multi-line string: %s", s);
        free(s);
        s = json_plain("{\"code\":\"1\\n2\\n3\\n4\",\"ok\":true}", (tui_json_limits_t){.open = 0, .rows = 3, .scalar = INT_MAX}, false, &cut);
        CHECK(str_eq(s, "\xe2\x94\x94 \xe2\x80\xa2 code: \"1\n           2\n           \xe2\x80\xa6(2 more lines)\"") && cut,
              "json rows cut: %s", s);
        free(s);
    }
    /* omp a1e7a928: `!` runs keep the loader, then `exit N` / `cancelled`, in the frame's bottom border */
    {
        tc_bang_t b = {.command = "sleep 9", .running = true, .spinner = 0, .term_rows = 50};
        strvec_t out = {0};
        tc_render_bang(&b, 40, &out);
        char *last = stripped_trim(out.v[out.n - 1]);
        CHECK(str_starts(last, "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80 \xe2\xa3\xbe Running"), "running border: %s", last);
        CHECK(tui_visible_width(last) == 40, "running border width: %s", last);
        free(last);
        strvec_free(&out);
        tc_bang_t cb = {.command = "sleep 9", .cancelled = true, .exit_code = -1, .spinner = -1, .term_rows = 50};
        tc_render_bang(&cb, 40, &out);
        last = stripped_trim(out.v[out.n - 1]);
        CHECK(str_starts(last, "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80 cancelled \xe2\x94\x80"), "cancelled border: %s", last);
        CHECK(!has_row(&out, "(cancelled)"), "no cancelled row");
        free(last);
        strvec_free(&out);
        tc_bang_t ok = {.command = "true", .spinner = -1, .term_rows = 50};
        tc_render_bang(&ok, 40, &out);
        char *top = stripped_trim(out.v[0]);
        last = stripped_trim(out.v[out.n - 1]);
        CHECK(str_eq(top, last), "a clean run keeps a plain rule: %s", last);
        free(top);
        free(last);
        strvec_free(&out);
        /* no room for a label: a plain rule */
        tc_bang_t nar = {.command = "x", .exit_code = 2, .spinner = -1, .term_rows = 50};
        tc_render_bang(&nar, 6, &out);
        last = stripped_trim(out.v[out.n - 1]);
        CHECK(!strstr(last, "exit"), "narrow border: %s", last);
        free(last);
        strvec_free(&out);
    }
    /* a1e7a928: Write's spinner in the header, `streaming` in the bottom border until the args complete */
    {
        json_t *a = J("{\"path\":\"new.txt\",\"content\":\"alpha\"}");
        tc_call_t c = call("write", a, NULL, false);
        c.spinner = 0;
        strvec_t out = {0};
        tc_render(&c, 60, &out);
        CHECK(has_row(&out, "\xe2\xa3\xbe Write"), "write header spinner");
        CHECK(has_row(&out, " streaming "), "write footer label");
        CHECK(!has_row(&out, "(streaming)"), "no trailing streaming row");
        strvec_free(&out);
        c.spinner = -1;
        c.args_complete = true;
        tc_render(&c, 60, &out);
        CHECK(!has_row(&out, "streaming"), "the label ends with the args");
        CHECK(!has_row(&out, "\xe2\xa3\xbe"), "no frozen spinner");
        strvec_free(&out);
        json_free(a);
        json_t *e = J("{\"path\":\"a.txt\",\"input\":\"x\"}");
        tc_call_t ec = call("edit", e, NULL, false);
        ec.spinner = 0;
        tc_render(&ec, 60, &out);
        CHECK(has_row(&out, "\xe2\xa3\xbe Edit"), "edit header spinner");
        strvec_free(&out);
        ec.spinner = -1;
        tc_render(&ec, 60, &out);
        CHECK(!has_row(&out, "\xe2\x8f\xb3"), "no pending hourglass on edit's header");
        strvec_free(&out);
        json_free(e);
    }
    /* 59deb3aa: only a diagnostics result's rows count as status rows; a raw `request` response is the server's text */
    {
        json_t *a = J("{\"action\":\"request\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"\xe2\x9c\x98 starts with the glyph\\nsecond line\"}]}");
        tc_call_t c = call("lsp", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(!has_row(&out, "No issues"), "request response isn't diagnostics");
        CHECK(has_row(&out, "starts with the glyph"), "request response keeps its text");
        strvec_free(&out);
        json_free(a);
        /* no action known: the head names `lsp` (lspTerm), the answer is a tree of its lines */
        a = J("{}");
        c = call("lsp", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "LSP: lsp") && has_row(&out, "starts with"), "unknown action: lsp head, answer lines");
        strvec_free(&out);
        json_free(a);
        json_free(r);
        a = J("{}");
        r = J("{\"content\":[{\"type\":\"text\",\"text\":\"prose holding \xe2\x9c\x98 mid-line\"}]}");
        c = call("lsp", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(!has_row(&out, "No issues"), "a glyph mid-line isn't a status row");
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    /* omp 4c73c16e0b: run_watch jobs show step progress collapsed (the first carries the expand hint), every step expanded */
    {
        json_t *a = J("{\"op\":\"run_watch\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"watch\":{\"mode\":\"run\",\"state\":\"watching\","
                      "\"repo\":\"acme/w\",\"run\":{\"id\":7,\"workflowName\":\"CI\",\"jobs\":[{\"id\":1,\"name\":\"build\",\"status\":"
                      "\"in_progress\",\"steps\":[{\"number\":1,\"name\":\"Set up\",\"status\":\"completed\",\"conclusion\":\"success\","
                      "\"durationSeconds\":2},{\"number\":2,\"name\":\"Compile\",\"status\":\"in_progress\"}]},{\"id\":2,\"name\":\"lint\","
                      "\"conclusion\":\"failure\",\"steps\":[{\"number\":1,\"name\":\"Run lint\",\"status\":\"completed\",\"conclusion\":"
                      "\"failure\"}]}]}}}}");
        tc_call_t c = call("github", a, r, false);
        c.label = "GitHub";
        c.partial = true;
        strvec_t out = {0};
        tc_render(&c, 100, &out);
        CHECK(has_row(&out, "2/2 #2 Compile \xc2\xb7 in progress") && has_row(&out, "Ctrl+O: Expand"), "current step progress row");
        CHECK(has_row(&out, "#1 Run lint \xc2\xb7 failure \xc2\xb7 1/1"), "failed step progress row");
        strvec_free(&out);
        c.expanded = true;
        tc_render(&c, 100, &out);
        CHECK(has_row(&out, "#1 Set up") && has_row(&out, "success") && has_row(&out, "2s") && !has_row(&out, "steps complete"),
              "expanded step rows");
        strvec_free(&out);
        json_free(r);
        json_free(a);
    }
    /* omp f87959c6a6: a todo op naming several tasks shows their count; one names the task */
    {
        json_t *a = J("{\"op\":\"done\",\"task\":[\"alpha\",\"beta\"]}");
        tc_call_t c = call("todo", a, NULL, false);
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "done 2 tasks"), "several todo targets are counted");
        strvec_free(&out);
        json_free(a);
        a = J("{\"op\":\"done\",\"task\":[\"alpha\"]}");
        c = call("todo", a, NULL, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "done alpha"), "one todo target is named");
        strvec_free(&out);
        json_free(a);
    }
    /* a1e7a928 / e2fbe87d: Task rows; a frozen live row dims its glyph; a merge failure is a warning */
    {
        json_t *a = J("{}");
        json_t *r = J("{\"content\":[],\"details\":{\"results\":[],\"progress\":[{\"id\":\"A\",\"status\":\"running\",\"index\":0},{\"id\":\"B\",\"status\":\"pending\",\"index\":1}]}}");
        tc_call_t c = call("task", a, r, false);
        c.partial = true;
        c.now_ms = 1000;
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "\xe2\x9f\xb3 A"), "running row glyph");
        CHECK(has_row(&out, "\xe2\x8f\xb3 B"), "pending row glyph");
        strvec_free(&out);
        c.frozen = true;
        tc_render(&c, 80, &out);
        char *want = tc_fg(TUI_TC_DIM, "\xe2\x9f\xb3");
        bool found = false;
        for (size_t i = 0; i < out.n; i++) found |= strstr(out.v[i], want) != NULL;
        CHECK(found, "frozen running row dims its glyph");
        free(want);
        strvec_free(&out);
        json_free(r);
        r = J("{\"content\":[],\"details\":{\"results\":[{\"id\":\"M\",\"exitCode\":0,\"error\":\"merge conflict\",\"durationMs\":5}]}}");
        c = call("task", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "\xe2\x96\xb2 M"), "merge failure draws the warning glyph");
        strvec_free(&out);
        json_free(r);
        json_free(a);
    }
    /* omp 1442d02a / d043cc13: one path style in tool bodies */
    {
        static const struct { const char *in, *dir, *name; } P[] = {
            {"src/tools/grep.ts", "src/tools/", "grep.ts"}, {"C:\\repo\\grep.ts", "C:\\repo\\", "grep.ts"},
            {"src/components/", "src/", "components/"},     {"README.md", NULL, "README.md"},
        };
        for (size_t i = 0; i < ARRAY_LEN(P); i++) {
            char *got = tc_styled_path(P[i].in);
            char *nm = tc_fg(TUI_TC_CUSTOM_MESSAGE_LABEL, P[i].name);
            char *dr = P[i].dir ? tc_fg(TUI_TC_DIM, P[i].dir) : xstrdup("");
            char *want = xasprintf("%s%s", dr, nm);
            CHECK(str_eq(got, want), "styled path %s", P[i].in);
            free(want), free(dr), free(nm), free(got);
        }
    }
    /* classifyGroupedLines: full display paths across a nested stack, `# /` keeps its separator, a directory's `(…)`
     * stays part of its name, only an uppercase hashline tag is dropped, url-like headers stay whole */
    {
        tc_grouped_t g;
        tc_grouped_parse(&g, "# /\n## abs/\n### f.ts#AB12 (2 replacements)\n*1\xe2\x94\x82x\n\n# dir (x)/\n## a.c\n\n# n#dead\n\n# n#v2\n\n# local://a/b.ts#AB12\n 1\xe2\x94\x82y", NULL, NULL);
        CHECK(g.rows[0].kind == TC_GROW_DIR && g.rows[1].kind == TC_GROW_DIR && g.rows[2].kind == TC_GROW_FILE, "kinds");
        CHECK(str_eq(g.rows[2].display_path, "/abs/f.ts"), "abs path: %s", g.rows[2].display_path);
        CHECK(str_eq(g.rows[2].suffix, "(2 replacements)"), "suffix");
        CHECK(g.rows[3].kind == TC_GROW_CONTENT, "body");
        CHECK(str_eq(g.rows[6].display_path, "dir (x)/a.c"), "dir parens: %s", g.rows[6].display_path);
        CHECK(!g.rows[6].suffix, "no suffix");
        CHECK(str_eq(g.rows[8].display_path, "n#dead"), "lowercase kept: %s", g.rows[8].display_path);
        CHECK(str_eq(g.rows[10].display_path, "n#v2"), "other ending kept: %s", g.rows[10].display_path);
        CHECK(g.rows[12].url && str_eq(g.rows[12].display_path, "local://a/b.ts"), "url: %s", g.rows[12].display_path);
        CHECK(g.ngroups == 5, "one group per file: %zu", g.ngroups);
        tc_grouped_free(&g);
        /* a headerless URL scope's lines have no filesystem language; a file scope's do */
        tc_grouped_parse(&g, "*7\xe2\x94\x82x", "local://notes/a.ts", NULL);
        CHECK(!g.rows[0].lang, "url scope language");
        tc_grouped_free(&g);
        tc_grouped_parse(&g, "*7\xe2\x94\x82x", "/w/a.ts", NULL);
        CHECK(g.rows[0].lang && str_eq(g.rows[0].lang, "typescript"), "file scope language");
        tc_grouped_free(&g);
    }
    /* fitGroupsToBudget through the cards */
    {
        /* a single file taller than the preview shows its head and counts the matches it hides */
        json_t *a = J("{\"pat\":\"p\"}");
        json_t *r = J("{\"content\":[],\"details\":{\"matchCount\":8,\"fileCount\":1,\"filesSearched\":1,\"displayContent\":"
                      "\"# a.ts\\n*1\xe2\x94\x82" "a\\n*2\xe2\x94\x82" "a\\n*3\xe2\x94\x82" "a\\n*4\xe2\x94\x82" "a\\n*5\xe2\x94\x82" "a\\n*6\xe2\x94\x82" "a\\n*7\xe2\x94\x82" "a\\n*8\xe2\x94\x82" "a\"}}");
        tc_call_t c = call("ast_grep", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        CHECK(out.n == 7, "ast_grep head + 6 rows: %zu", out.n);
        CHECK(has_row(&out, "a.ts") && has_row(&out, "*4") && !has_row(&out, "*5"), "ast_grep shows the first file's head");
        CHECK(has_row(&out, "\xe2\x80\xa6 4 more matches"), "ast_grep counts hidden matches");
        strvec_free(&out);
        json_free(r);
        json_free(a);
        /* a truncated result names the next page offset; one recorded without nextSkip keeps the generic hint (omp 92489ec363) */
        a = J("{\"pat\":\"p\"}");
        r = J("{\"content\":[],\"details\":{\"matchCount\":1,\"fileCount\":1,\"filesSearched\":1,\"limitReached\":true,"
              "\"nextSkip\":100,\"displayContent\":\"# a.ts\\n*1\xe2\x94\x82" "a\"}}");
        c = call("ast_grep", a, r, false);
        tc_render(&c, 120, &out);
        CHECK(has_row(&out, "limit reached; narrow path or use skip=100 for the next page"), "ast_grep next page offset");
        strvec_free(&out);
        json_free(r);
        r = J("{\"content\":[],\"details\":{\"matchCount\":1,\"fileCount\":1,\"filesSearched\":1,\"limitReached\":true,"
              "\"displayContent\":\"# a.ts\\n*1\xe2\x94\x82" "a\"}}");
        c = call("ast_grep", a, r, false);
        tc_render(&c, 120, &out);
        CHECK(has_row(&out, "limit reached; narrow path or use skip") && !has_row(&out, "skip="), "ast_grep generic page hint");
        strvec_free(&out);
        json_free(r);
        json_free(a);
        /* the collapsed grep list is cut between files, never right after a file row without its match */
        a = J("{\"pattern\":\"p\"}");
        r = J("{\"content\":[],\"details\":{\"matchCount\":6,\"fileCount\":3,\"displayContent\":"
              "\"# a.ts\\n*1\xe2\x94\x82" "a\\n*2\xe2\x94\x82" "a\\n*3\xe2\x94\x82" "a\\n\\n# b.ts\\n*1\xe2\x94\x82" "b\\n\\n# c.ts\\n*1\xe2\x94\x82" "c\\n*2\xe2\x94\x82" "c\"}}");
        c = call("grep", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "a.ts") && !has_row(&out, "b.ts"), "a file row needs a match below it");
        CHECK(has_row(&out, "\xe2\x80\xa6 3 more matches"), "grep counts hidden matches");
        strvec_free(&out);
        json_free(r);
        json_free(a);
        /* a long first diff is cut to the preview; the summary counts the files left out */
        a = J("{\"ops\":[{\"pat\":\"p\",\"out\":\"q\"}]}");
        r = J("{\"content\":[],\"details\":{\"totalReplacements\":9,\"filesTouched\":2,\"filesSearched\":2,\"displayContent\":"
              "\"# a.ts (8 replacements)\\n-1\xe2\x94\x82" "a\\n+1\xe2\x94\x82" "b\\n-2\xe2\x94\x82" "a\\n+2\xe2\x94\x82" "b\\n-3\xe2\x94\x82" "a\\n+3\xe2\x94\x82" "b\\n-4\xe2\x94\x82" "a\\n\\n# b.ts (1 replacement)\\n-1\xe2\x94\x82" "a\"}}");
        c = call("ast_edit", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(out.n == 8, "ast_edit frame + 6 rows: %zu", out.n);
        CHECK(has_row(&out, "a.ts") && has_row(&out, "(8 replacements)"), "ast_edit first file");
        CHECK(has_row(&out, "\xe2\x80\xa6 1 more file"), "ast_edit counts hidden files");
        strvec_free(&out);
        json_free(r);
        json_free(a);
    }
    /* grouped Read rows: path style, muted selectors and `?q=` queries; a URL whole in the name color */
    {
        json_t *a1 = J("{\"path\":\"src/a.ts:1-5\"}"), *a2 = J("{\"path\":\"data.json?q=.items\"}"), *a3 = J("{\"path\":\"https://x.dev/p?q=1\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"x\"}]}");
        tc_call_t cs[3] = {call("read", a1, r, false), call("read", a2, r, false), call("read", a3, r, false)};
        strvec_t out = {0};
        tc_render_read_group(cs, 3, 80, &out);
        char *dir = tc_fg(TUI_TC_DIM, "src/"), *nm = tc_fg(TUI_TC_CUSTOM_MESSAGE_LABEL, "a.ts"), *sel = tc_fg(TUI_TC_MUTED, ":1-5");
        char *w1 = xasprintf("%s%s%s", dir, nm, sel);
        CHECK(strstr(out.v[1], w1), "row path: %s", out.v[1]);
        free(w1), free(dir), free(nm), free(sel);
        char *nm2 = tc_fg(TUI_TC_CUSTOM_MESSAGE_LABEL, "data.json"), *q = tc_fg(TUI_TC_MUTED, "?q=.items");
        char *w2 = xasprintf("%s%s", nm2, q);
        CHECK(strstr(out.v[2], w2), "row query: %s", out.v[2]);
        free(w2), free(nm2), free(q);
        char *w3 = tc_fg(TUI_TC_CUSTOM_MESSAGE_LABEL, "https://x.dev/p?q=1");
        CHECK(strstr(out.v[3], w3), "row url: %s", out.v[3]);
        free(w3);
        strvec_free(&out);
        /* a lone read is a header: its path painted like a tree row's (omp 3f9cb363cf), success glyph */
        tc_render_read_group(cs, 1, 80, &out);
        char *acc = tc_fg(TUI_TC_CUSTOM_MESSAGE_LABEL, "a.ts");
        CHECK(strstr(out.v[0], acc) && has_row(&out, "\xe2\x9c\x93 "), "header row: %s", out.v[0]);
        free(acc);
        strvec_free(&out);
        json_free(r), json_free(a1), json_free(a2), json_free(a3);
    }
    /* LSP diagnostics: the severity color moved from the location to the tag */
    {
        json_t *a = J("{\"action\":\"diagnostics\"}");
        json_t *r = J("{\"content\":[{\"type\":\"text\",\"text\":\"1 error(s):\\nsrc/a.ts:3:5 [error] boom\"}]}");
        tc_call_t c = call("lsp", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 80, &out);
        char *tag = tc_fg(TUI_TC_ERROR, "[error]"), *pos = tc_fg(TUI_TC_MUTED, ":3:5");
        bool has_tag = false, has_pos = false;
        for (size_t i = 0; i < out.n; i++) has_tag |= strstr(out.v[i], tag) != NULL, has_pos |= strstr(out.v[i], pos) != NULL;
        CHECK(has_tag, "severity tag color");
        CHECK(has_pos, "muted location");
        free(tag), free(pos);
        strvec_free(&out);
        json_free(a), json_free(r);
    }
    /* ASCII preset: three-column status glyphs, bracketed spinner */
    {
        tui_sym_set_preset("ascii");
        tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
        char *ok = tc_status_icon(TC_ST_SUCCESS, -1), *er = tc_status_icon(TC_ST_ERROR, -1), *ab = tc_status_icon(TC_ST_ABORTED, -1);
        char *pe = tc_status_icon(TC_ST_PENDING, -1), *ru = tc_status_icon(TC_ST_RUNNING, 1);
        char *pok = tui_strip_ansi(ok), *per = tui_strip_ansi(er), *pab = tui_strip_ansi(ab), *ppe = tui_strip_ansi(pe), *pru = tui_strip_ansi(ru);
        CHECK(str_eq(pok, "[+]") && str_eq(per, "[-]") && str_eq(pab, "[#]") && str_eq(ppe, "[ ]"), "%s %s %s %s", pok, per, pab, ppe);
        CHECK(str_eq(pru, "[/]"), "ascii spinner frame: %s", pru);
        free(pok), free(per), free(pab), free(ppe), free(pru), free(ok), free(er), free(ab), free(pe), free(ru);
        tui_sym_set_preset("unicode");
        tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    }
    /* omp 177f03059f / a370f02197: the grep header colors its pattern with the regex grammar; the placeholder stays plain */
    {
        json_t *a = J("{\"pattern\":\"a+\\\\d\"}");
        tc_call_t c = call("grep", a, NULL, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        char *kw = tc_fg(TUI_TC_SYNTAX_KEYWORD, "+\\d");
        CHECK(out.n && strstr(out.v[0], kw), "grep pattern highlighted: %s", out.n ? out.v[0] : "");
        free(kw);
        strvec_free(&out);
        json_free(a);
        a = J("{}");
        c = call("grep", a, NULL, false);
        tc_render(&c, 120, &out);
        char *h = stripped_trim(out.v[0]);
        CHECK(strstr(h, "Grep: ?") || strstr(h, "Grep ?"), "placeholder: %s", h);
        free(h);
        strvec_free(&out);
        json_free(a);
    }
    /* omp cf00fca50c / 140108f134 / 0875b32c33: a scoped grep of one reported, headerless file drops the redundant
     * `1 file`; scope-less keeps it */
    {
        const char *r = "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"matchCount\":2,\"fileCount\":1,"
                        "\"scopePath\":\"a.txt\",\"files\":[\"a.txt\"],\"displayContent\":\"*1\xe2\x94\x82hello\\n*3\xe2\x94\x82hello\"}}";
        json_t *a = J("{\"pattern\":\"hello\",\"path\":\"a.txt\"}"), *rj = J(r);
        tc_call_t c = call("grep", a, rj, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        char *h = stripped_trim(out.v[0]);
        CHECK(strstr(h, "2 matches") && !strstr(h, "1 file"), "single-file grep head: %s", h);
        free(h);
        strvec_free(&out);
        json_free(a);
        a = J("{\"pattern\":\"hello\"}");
        json_set_str(json_get_obj(rj, "details"), "scopePath", "");
        c = call("grep", a, rj, false);
        tc_render(&c, 120, &out);
        h = stripped_trim(out.v[0]);
        CHECK(strstr(h, "1 file"), "scope-less grep keeps 1 file: %s", h);
        free(h);
        strvec_free(&out);
        json_free(a);
        json_free(rj);
    }
    /* omp fb0fea4937: a grep with no matches is one line, `0 matches` in the warning color, no empty-message row */
    {
        json_t *a = J("{\"pattern\":\"zzq\"}"), *rj = J("{\"content\":[{\"type\":\"text\",\"text\":\"No matches found\"}],"
                                                       "\"details\":{\"matchCount\":0,\"fileCount\":0}}");
        tc_call_t c = call("grep", a, rj, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        CHECK(out.n == 1 && has_row(&out, "0 matches") && !has_row(&out, "No matches found"), "grep zero matches: %zu rows", out.n);
        char *warn = tc_fg(TUI_TC_WARNING, "0 matches");
        CHECK(out.n && strstr(out.v[0], warn), "0 matches in warning color");
        free(warn);
        strvec_free(&out);
        json_set(json_get_obj(rj, "details"), "missingPaths", J("[\"nope\"]"));
        tc_render(&c, 120, &out);
        CHECK(out.n == 2 && has_row(&out, "skipped missing: nope"), "grep zero matches + missing note: %zu rows", out.n);
        strvec_free(&out);
        json_free(a);
        json_free(rj);
    }
    /* omp 2e254233c2: debug call args lose ANSI / control characters and fold to one line */
    {
        json_t *a = J("{\"action\":\"set_breakpoint\",\"function\":\"main\\u001b[31m\\nred\\tx\"}");
        tc_call_t c = call("debug", a, NULL, false);
        strvec_t out = {0};
        tc_render(&c, 120, &out);
        CHECK(out.n == 1 && has_row(&out, "set breakpoint main red   x"), "debug args sanitized");
        for (size_t i = 0; i < out.n; i++) CHECK(!strstr(out.v[i], "\x1b[31m"), "no model ANSI");
        strvec_free(&out);
        json_free(a);
    }
    /* omp db90c0d96e: a parent steer renders as an incoming IRC card, 3 body rows collapsed */
    {
        strvec_t out = {0};
        irc_rows(" main ", "one\ntwo\n\nthree\nfour\nfive", "5s ago", false, 80, &out);
        char *head = stripped_trim(out.v[0]);
        CHECK(strstr(head, "IRC \xe2\x9f\xb5 main") && strstr(head, "5s ago"), "irc card head: %s", head);
        free(head);
        CHECK(out.n == 5 && has_row(&out, "three") && !has_row(&out, "four") && has_row(&out, "+2 more lines"), "irc body rows %zu", out.n);
        strvec_free(&out);
        irc_rows("main", "", NULL, false, 80, &out);
        CHECK(out.n == 1, "empty body: head only");
        strvec_free(&out);
        /* omp 471febb43d, 182ad04260, 8025dbc9f2: collapsed rows clip to the card and say so; expanded, the whole
         * message soft-wraps */
        sb_t lng = SB_INIT;
        for (int i = 0; i < 30; i++) sb_append(&lng, "word ");
        irc_rows("main", sb_cstr(&lng), NULL, false, 40, &out);
        CHECK(out.n == 3 && has_row(&out, "Ctrl+O: Expand"), "clipped row hint %zu", out.n);
        for (size_t i = 0; i < out.n; i++) CHECK(tui_visible_width(out.v[i]) <= 40, "row fits the card");
        strvec_free(&out);
        sb_append(&lng, "\n2\n3\n4\n5");
        irc_rows("main", sb_cstr(&lng), NULL, true, 40, &out);
        CHECK(out.n == 1 + 5 + 4 && has_row(&out, "5") && !has_row(&out, "more line"), "expanded whole %zu", out.n);
        strvec_free(&out);
        sb_free(&lng);
    }
    /* omp e9be6da387: every judge request failed, the find card lists the literal fallback rows; omp 54f3265997: ask
     * notes ride under their answer */
    {
        json_t *r = json_parse_str(
            "{\"content\":[{\"type\":\"text\",\"text\":\"find unavailable\"}],\"details\":{\"query\":\"q\",\"keywords\":[\"x\"],"
            "\"threshold\":0.2,\"hits\":[],\"lexicalFallback\":[{\"rel\":\"src/a.c\",\"line\":7,\"snippet\":\"int x;\"}],"
            "\"coverage\":\"unavailable\",\"stats\":{\"listed\":1,\"requests\":3,\"failed\":3,\"failures\":[]}}}");
        json_t *a = json_parse_str("{\"query\":\"q\",\"grep_keywords\":[\"x\"]}");
        tc_call_t c = call("find", a, r, false);
        strvec_t out = {0};
        tc_render(&c, 100, &out);
        CHECK(has_row(&out, "Unranked literal keyword matches (not semantically judged)") && has_row(&out, "src/a.c:7 int x;"),
              "find fallback rows");
        strvec_free(&out);
        json_free(a);
        json_free(r);
        r = json_parse_str("{\"content\":[],\"details\":{\"answers\":[{\"name\":\"db\",\"question\":\"Database\",\"answer\":"
                           "\"SQLite\"}],\"notes\":[{\"name\":\"db\",\"question\":\"Database\",\"option\":\"SQLite\",\"value\":"
                           "\"sqlite\",\"text\":\"local only\"}]}}");
        a = json_parse_str("{\"html\":\"<form></form>\"}");
        c = call("ask", a, r, false);
        tc_render(&c, 80, &out);
        CHECK(has_row(&out, "\xe2\x9c\x8e SQLite: local only"), "ask note row");
        strvec_free(&out);
        json_free(a);
        json_free(r);
    }
    /* omp 22c4f22848: a colon written as the range dash folds into a comma list; `a.ts:12:5` keeps its colons */
    {
        const char *cases[][3] = {{"a.ts:20:40,85:100", "a.ts", "20-40,85-100"}, {"a.ts:12:5", "a.ts:12", "5"},
                                  {"a.ts:1-30,:-30", "a.ts", "1-30,-30"},      {"a.ts:2-3,10:12", "a.ts", "2-3,10-12"},
                                  {"clip.mp4:1:30", "clip.mp4:1", "30"},      {"a.ts:1:2,5:6,9:10", "a.ts", "1-2,5-6,9-10"},
                                  {"a.ts:3-4:raw", "a.ts", "3-4:raw"}};
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char *p, *sl;
            read_split_path_sel(cases[i][0], &p, &sl);
            CHECK(str_eq(p, cases[i][1]) && str_eq(sl, cases[i][2]), "split %s: %s | %s", cases[i][0], p, sl ? sl : "-");
            free(p);
            free(sl);
        }
    }
    test_nodes();
    if (failures) fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
