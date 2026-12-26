/* test_tui.c - unit tests for src/tui */
#include "core/core.h"
#include "core/embed.h"
#include "core/fs.h"
#include "core/json.h"
#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/editor.h"
#include "tui/fuzzy.h"
#include "tui/keys.h"
#include "tui/latex.h"
#include "tui/markdown.h"
#include "tui/motion.h"
#include "tui/notify.h"
#include "tui/render.h"
#include "tui/term.h"
#include "tui/theme.h"
#include "tui/agentcolor.h"
#include "tui/color.h"
#include "tui/symbols.h"
#include "tui/mention.h"
#include "tui/fsview.h"

#include <fcntl.h>
#include <unistd.h>

static int failures, checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

#define CHECK_STR(a, b)                                                                     \
    do {                                                                                    \
        checks++;                                                                           \
        const char *a_ = (a), *b_ = (b);                                                    \
        if (!str_eq(a_, b_)) {                                                              \
            failures++;                                                                     \
            fprintf(stderr, "%s:%d: expected \"%s\" got \"%s\"\n", __FILE__, __LINE__, b_, a_ ? a_ : "(null)"); \
        }                                                                                   \
    } while (0)

/* ---------- keys ---------- */

static void key_id_of(const char *bytes, char *buf, size_t cap) {
    tui_key_t k[4];
    size_t n = tui_keys_decode_all(bytes, strlen(bytes), k, 4);
    buf[0] = 0;
    if (n >= 1) tui_key_id(&k[0], buf, cap);
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);
}

static void test_keys(void) {
    char id[64];
    { /* a bare `$` ends the rxvt key: the next key is its own */
        tui_key_t k[4];
        size_t n = tui_keys_decode_all("\x1b[3$x", 5, k, 4);
        char a[32] = "", b[32] = "";
        if (n >= 1) tui_key_id(&k[0], a, sizeof a);
        if (n >= 2) tui_key_id(&k[1], b, sizeof b);
        CHECK(n == 2 && !strcmp(a, "shift+delete") && !strcmp(b, "x"));
        for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);
    }
    struct {
        const char *in, *id;
    } cases[] = {
        {"a", "a"},
        {"A", "shift+a"},
        {"\x03", "ctrl+c"},
        {"\x01", "ctrl+a"},
        {"\r", "enter"},
        {"\n", "ctrl+j"},
        {"\t", "tab"},
        {"\x7f", "backspace"},
        {"\x1b[A", "up"},
        {"\x1bOB", "down"},
        {"\x1b[1;5C", "ctrl+right"},
        {"\x1b[1;3D", "alt+left"},
        {"\x1b[3~", "delete"},
        {"\x1b[3;5~", "ctrl+delete"},
        {"\x1b[2$", "shift+insert"}, /* rxvt suffixes end at the `$` (omp 585ea46c13) */
        {"\x1b[7$", "shift+home"},
        {"\x1b[8^", "ctrl+end"},
        {"\x1b[a", "shift+up"},
        {"\x1b[5~", "pageup"},
        {"\x1b[6~", "pagedown"},
        {"\x1b[H", "home"},
        {"\x1b[F", "end"},
        {"\x1b[1~", "home"},
        {"\x1bOP", "f1"},
        /* omp 79272682 / 42af8370: kitty sends an unmodified F1/F2/F4 as CSI P/Q/S; CSI 1 Q is equivalent */
        {"\x1b[P", "f1"},
        {"\x1b[Q", "f2"},
        {"\x1b[S", "f4"},
        {"\x1b[1Q", "f2"},
        {"\x1b[1;1Q", "f2"},
        {"\x1b[1;2Q", "shift+f2"},
        {"\x1b[20;5~", "ctrl+f9"},
        {"\x1b[6;5~", "ctrl+pagedown"},
        {"\x1b[15~", "f5"},
        {"\x1b[24~", "f12"},
        {"\x1b[Z", "shift+tab"},
        {"\x1b" "b", "alt+b"},
        {"\x1b\r", "alt+enter"},
        {"\x1b\x7f", "alt+backspace"},
        {"\x1b[13;2u", "shift+enter"},
        {"\x1b[99;5u", "ctrl+c"},
        {"\x1b[97;7u", "ctrl+alt+a"},
        {"\x1b[27;5;13~", "ctrl+enter"},
        {"\x1b[27u", "escape"},
        {"\x1b[127;5u", "ctrl+backspace"},
        {"\x1b[1;2A", "shift+up"},
        /* omp 8b762fb985: kitty's keypad navigation codepoints (NumLock off), with or without modifiers; lock bits are
         * not modifiers, and an alternate key code does not override the navigation identity */
        {"\x1b[57417u", "left"},
        {"\x1b[57420u", "down"},
        {"\x1b[57421u", "pageup"},
        {"\x1b[57424u", "end"},
        {"\x1b[57426u", "delete"},
        {"\x1b[57427u", "clear"},
        {"\x1b[57424;1u", "end"},
        {"\x1b[57419;1u", "up"},
        {"\x1b[57424;2u", "shift+end"},
        {"\x1b[57419;5u", "ctrl+up"},
        {"\x1b[57426;6u", "ctrl+shift+delete"},
        {"\x1b[57424;129u", "end"},
        {"\x1b[57424::57399;5u", "ctrl+end"},
        /* a keypad digit types its character unmodified, and is its navigation key with a modifier */
        {"\x1b[57400u", "1"},
        {"\x1b[57400;129u", "1"},
        {"\x1b[57400;5u", "ctrl+end"},
        {"\x1b[57404;5u", "ctrl+clear"},
        {"\x1b[57409;2u", "shift+delete"},
        {"\x1b[57413;5u", "ctrl++"},
        {"\x1f", "ctrl+_"},
        {"\x1b", "escape"},
    };
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        key_id_of(cases[i].in, id, sizeof id);
        CHECK_STR(id, cases[i].id);
    }

    /* utf-8 text */
    tui_key_t k[8];
    size_t n = tui_keys_decode_all("\xc3\xa9x", 3, k, 8);
    CHECK(n == 2);
    CHECK(k[0].kind == TUI_KEY_CHAR && k[0].codepoint == 0xE9);
    CHECK_STR(tui_key_text(&k[0]), "\xc3\xa9");
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);

    /* kitty shifted letter carries uppercase text */
    n = tui_keys_decode_all("\x1b[97;2u", 7, k, 8);
    CHECK(n == 1 && tui_key_text(&k[0]) && !strcmp(tui_key_text(&k[0]), "A"));
    tui_key_id(&k[0], id, sizeof id);
    CHECK_STR(id, "shift+a");
    tui_key_free(&k[0]);

    /* release events are dropped */
    n = tui_keys_decode_all("\x1b[97;1:3u" "b", 10, k, 8);
    CHECK(n == 1 && k[0].codepoint == 'b');
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);

    /* bracketed paste */
    const char *p = "x\x1b[200~hello\r\nworld\x1b[201~y";
    n = tui_keys_decode_all(p, strlen(p), k, 8);
    CHECK(n == 3);
    CHECK(k[1].kind == TUI_KEY_PASTE);
    CHECK_STR(k[1].text, "hello\r\nworld");
    CHECK(k[2].codepoint == 'y');
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);
    /* tmux extended-keys re-encodes a paste's control bytes as Ctrl+<letter> keys (omp c11f6b5029) */
    p = "\x1b[200~a\x1b[106;5ub\x1b[27;5;109~c\x1b[27;5u\x1b[49;5u\x1b[201~";
    n = tui_keys_decode_all(p, strlen(p), k, 8);
    CHECK(n == 1 && k[0].kind == TUI_KEY_PASTE);
    CHECK_STR(k[0].text, "a\nb\rc\x1b[27;5u\x1b[49;5u");
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);

    /* focus + responses */
    n = tui_keys_decode_all("\x1b[I\x1b[?1u\x1b[?62;22c\x1b]11;rgb:0000/0000/0000\x07", 40, k, 8);
    CHECK(n == 4);
    CHECK(k[0].kind == TUI_KEY_FOCUS_IN);
    CHECK(k[1].kind == TUI_KEY_RESPONSE && k[2].kind == TUI_KEY_RESPONSE && k[3].kind == TUI_KEY_RESPONSE);
    for (size_t i = 0; i < n; i++) tui_key_free(&k[i]);

    /* split sequence across feeds + escape timeout */
    tui_keydec_t d;
    tui_keydec_init(&d);
    tui_key_t key;
    tui_keydec_feed(&d, "\x1b[", 2);
    CHECK(!tui_keydec_next(&d, &key, 1000));
    CHECK(tui_keydec_timeout_ms(&d, 1000) == TUI_ESC_TIMEOUT_MS);
    tui_keydec_feed(&d, "B", 1);
    CHECK(tui_keydec_next(&d, &key, 1001) && key.kind == TUI_KEY_DOWN);
    tui_key_free(&key);
    tui_keydec_feed(&d, "\x1b", 1);
    CHECK(!tui_keydec_next(&d, &key, 2000));
    CHECK(!tui_keydec_next(&d, &key, 2000 + TUI_ESC_TIMEOUT_MS - 1));
    CHECK(tui_keydec_next(&d, &key, 2000 + TUI_ESC_TIMEOUT_MS) && key.kind == TUI_KEY_ESCAPE);
    tui_key_free(&key);
    /* split paste */
    tui_keydec_feed(&d, "\x1b[200~abc", 9);
    CHECK(!tui_keydec_next(&d, &key, 3000));
    tui_keydec_feed(&d, "def\x1b[20", 7);
    CHECK(!tui_keydec_next(&d, &key, 3000));
    tui_keydec_feed(&d, "1~", 2);
    CHECK(tui_keydec_next(&d, &key, 3000) && key.kind == TUI_KEY_PASTE);
    CHECK_STR(key.text, "abcdef");
    tui_key_free(&key);
    tui_keydec_free(&d);

    /* DEC 2048 report fragments never reach the composer (omp 65411839ae, c2d9b0f716) */
    tui_keydec_init(&d);
    d.inband = true;
    /* the introducer flushed alone, the body in a later read */
    tui_keydec_feed(&d, "\x1b[", strlen("\x1b["));
    CHECK(!tui_keydec_next(&d, &key, 1000));
    CHECK(!tui_keydec_next(&d, &key, 1000 + TUI_ESC_TIMEOUT_MS));
    CHECK(tui_keydec_timeout_ms(&d, 1000 + TUI_ESC_TIMEOUT_MS) == TUI_CSI_INTRODUCER_GRACE_MS - TUI_ESC_TIMEOUT_MS);
    tui_keydec_feed(&d, "48;30;100;600;800t", strlen("48;30;100;600;800t"));
    CHECK(tui_keydec_next(&d, &key, 1100) && key.kind == TUI_KEY_RESPONSE);
    CHECK_STR(key.text, "\x1b[48;30;100;600;800t");
    tui_key_free(&key);
    /* a body whose `t` is late applies on its own and swallows the terminator */
    tui_keydec_feed(&d, "\x1b[48;31;100;620;800", strlen("\x1b[48;31;100;620;800"));
    CHECK(!tui_keydec_next(&d, &key, 2000));
    CHECK(tui_keydec_next(&d, &key, 2000 + TUI_CSI_INTRODUCER_GRACE_MS) && key.kind == TUI_KEY_RESPONSE);
    CHECK_STR(key.text, "\x1b[48;31;100;620;800t");
    tui_key_free(&key);
    tui_keydec_feed(&d, "t", strlen("t"));
    CHECK(!tui_keydec_next(&d, &key, 2200));
    /* a body bundled with the next report's introducer */
    tui_keydec_feed(&d, "\x1b[48;32;100;640;800\x1b[48;33;100;660;800t", strlen("\x1b[48;32;100;640;800\x1b[48;33;100;660;800t"));
    CHECK(tui_keydec_next(&d, &key, 3000) && key.kind == TUI_KEY_RESPONSE);
    CHECK_STR(key.text, "\x1b[48;32;100;640;800t");
    tui_key_free(&key);
    CHECK(tui_keydec_next(&d, &key, 3000) && key.kind == TUI_KEY_RESPONSE);
    CHECK_STR(key.text, "\x1b[48;33;100;660;800t");
    tui_key_free(&key);
    /* a keystroke ends a held body: the body applies, the key is typed; a later `t` is a key again */
    tui_keydec_feed(&d, "\x1b[48;34;100;680;800a", strlen("\x1b[48;34;100;680;800a"));
    CHECK(tui_keydec_next(&d, &key, 4000) && key.kind == TUI_KEY_RESPONSE);
    tui_key_free(&key);
    CHECK(tui_keydec_next(&d, &key, 4000) && key.kind == TUI_KEY_CHAR && key.codepoint == 'a');
    tui_key_free(&key);
    tui_keydec_feed(&d, "t", strlen("t"));
    CHECK(tui_keydec_next(&d, &key, 5000) && key.kind == TUI_KEY_CHAR && key.codepoint == 't');
    tui_key_free(&key);
    /* a split CSI key still reaches the input handler */
    tui_keydec_feed(&d, "\x1b[", strlen("\x1b["));
    CHECK(!tui_keydec_next(&d, &key, 6000));
    tui_keydec_feed(&d, "A", strlen("A"));
    CHECK(tui_keydec_next(&d, &key, 6100) && key.kind == TUI_KEY_UP);
    tui_key_free(&key);
    /* a stray introducer is released after the grace period */
    tui_keydec_feed(&d, "\x1b[", strlen("\x1b["));
    CHECK(!tui_keydec_next(&d, &key, 7000));
    CHECK(tui_keydec_next(&d, &key, 7000 + TUI_CSI_INTRODUCER_GRACE_MS) && key.kind == TUI_KEY_ESCAPE);
    tui_key_free(&key);
    CHECK(tui_keydec_next(&d, &key, 7000 + TUI_CSI_INTRODUCER_GRACE_MS) && key.kind == TUI_KEY_CHAR && key.codepoint == '[');
    tui_key_free(&key);
    tui_keydec_free(&d);

    /* matcher */
    n = tui_keys_decode_all("\x03", 1, k, 8);
    CHECK(tui_key_matches(&k[0], "ctrl+c"));
    CHECK(tui_key_matches(&k[0], "Ctrl+C") == false); /* uppercase letter implies shift */
    CHECK(tui_key_matches(&k[0], "control+c"));
    CHECK(!tui_key_matches(&k[0], "ctrl+d"));
    tui_key_free(&k[0]);
    n = tui_keys_decode_all("\x1b[1;6A", 6, k, 8);
    CHECK(tui_key_matches(&k[0], "shift+ctrl+up"));
    CHECK(tui_key_matches(&k[0], "ctrl+shift+up"));
    tui_key_free(&k[0]);
    n = tui_keys_decode_all("?", 1, k, 8);
    CHECK(tui_key_matches(&k[0], "?"));
    tui_key_free(&k[0]);

    char canon[64];
    CHECK(tui_key_canonical("Alt+Shift+P", canon, sizeof canon));
    CHECK_STR(canon, "shift+alt+p");
    CHECK(tui_key_canonical("esc", canon, sizeof canon));
    CHECK_STR(canon, "escape");
    CHECK(!tui_key_canonical("hyper+x", canon, sizeof canon));

    /* keybindings: defaults + JSON override */
    tui_keybindings_t *kb = tui_keybindings_new();
    n = tui_keys_decode_all("\n", 1, k, 8); /* ctrl+j; alt+enter is the editor's hard-coded fallback */
    CHECK(tui_keybindings_matches(kb, &k[0], "tui.input.newLine"));
    CHECK(!tui_keybindings_matches(kb, &k[0], "tui.input.submit"));
    tui_key_free(&k[0]);
    json_t *j = json_parse_str("{\"tui.input.submit\": [\"ctrl+s\", \"Enter\"], \"tui.editor.yank\": []}");
    CHECK(tui_keybindings_load_json(kb, j) == 2);
    json_free(j);
    n = tui_keys_decode_all("\x13", 1, k, 8);
    CHECK(tui_keybindings_matches(kb, &k[0], "tui.input.submit"));
    tui_key_free(&k[0]);
    n = tui_keys_decode_all("\x19", 1, k, 8);
    CHECK(!tui_keybindings_matches(kb, &k[0], "tui.editor.yank"));
    tui_key_free(&k[0]);
    tui_keybindings_free(kb);
}

/* ---------- ansi utils ---------- */

static void test_ansi(void) {
    CHECK(tui_visible_width("hello") == 5);
    CHECK(tui_visible_width("\x1b[31mhello\x1b[0m") == 5);
    CHECK(tui_visible_width("\xe6\x97\xa5\xe6\x9c\xac") == 4);
    /* U+FE0F asks for emoji presentation: a one-cell symbol before it takes two cells (omp 02f72d0795) */
    CHECK(tui_visible_width("\xe2\x9c\x94\xef\xb8\x8f ok") == 5);
    CHECK(tui_visible_width("a\xef\xb8\x8f") == 1);
    CHECK(str_display_width("\xe2\x9a\xa0\xef\xb8\x8f") == 2);
    {
        char *t = tui_truncate_to_width("\xe2\x9c\x94\xef\xb8\x8f ok", 3, "");
        CHECK(tui_visible_width(t) <= 3);
        free(t);
    }
    CHECK(tui_visible_width("a" TUI_CURSOR_MARKER "b") == 2);
    CHECK(tui_visible_width("\x1b]8;;http://x\x07link\x1b]8;;\x07") == 4);
    CHECK(tui_visible_width("a\tb") == 2 + TUI_TAB_WIDTH);

    char *t = tui_truncate_to_width("hello world", 8, NULL);
    CHECK(tui_visible_width(t) == 8);
    char *plain = tui_strip_ansi(t);
    CHECK_STR(plain, "hello w\xe2\x80\xa6");
    free(plain);
    free(t);
    t = tui_truncate_to_width("short", 10, NULL);
    CHECK_STR(t, "short");
    free(t);
    t = tui_truncate_to_width("\x1b[1mbold text here\x1b[0m", 6, "");
    plain = tui_strip_ansi(t);
    CHECK_STR(plain, "bold t");
    CHECK(str_starts(t, "\x1b[1m"));
    free(plain);
    free(t);
    /* a tinted row keeps its background under the ellipsis (omp 559afe1a70) */
    t = tui_truncate_to_width("\x1b[48;2;1;2;3mtinted row text\x1b[49m", 6, NULL);
    CHECK(str_ends(t, "\x1b[0m\x1b[48;2;1;2;3m\xe2\x80\xa6\x1b[49m"));
    free(t);
    /* wide chars never split */
    t = tui_truncate_to_width("\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5", 5, "");
    CHECK(tui_visible_width(t) == 4);
    free(t);

    strvec_t w = {0};
    tui_wrap_text_with_ansi("the quick brown fox jumps", 10, &w);
    CHECK(w.n == 3);
    if (w.n == 3) {
        CHECK_STR(w.v[0], "the quick");
        CHECK_STR(w.v[1], "brown fox");
        CHECK_STR(w.v[2], "jumps");
    }
    strvec_free(&w);
    /* SGR state carried to the next line */
    tui_wrap_text_with_ansi("\x1b[31mred words wrap here\x1b[0m", 9, &w);
    CHECK(w.n >= 2);
    if (w.n >= 2) {
        CHECK(str_starts(w.v[1], "\x1b[31m"));
        CHECK(str_ends(w.v[0], "\x1b[0m"));
    }
    for (size_t i = 0; i < w.n; i++) CHECK(tui_visible_width(w.v[i]) <= 9);
    strvec_free(&w);
    /* long word broken */
    tui_wrap_text_with_ansi("abcdefghijklmnop", 5, &w);
    CHECK(w.n == 4);
    if (w.n == 4) CHECK_STR(w.v[3], "p");
    strvec_free(&w);
    /* explicit newlines */
    tui_wrap_text_with_ansi("a\n\nb", 10, &w);
    CHECK(w.n == 3);
    strvec_free(&w);

    char *pd = tui_pad_to_width("\x1b[1mab\x1b[0m", 5);
    CHECK(tui_visible_width(pd) == 5 && str_ends(pd, "   "));
    free(pd);

    char *sl = tui_slice_cols("\x1b[32mhello world\x1b[0m", 6, 5);
    char *sp = tui_strip_ansi(sl);
    CHECK_STR(sp, "world");
    CHECK(str_starts(sl, "\x1b[32m"));
    free(sp);
    free(sl);
    char *rt = tui_replace_tabs("a\tb");
    CHECK_STR(rt, "a   b");
    free(rt);
}

/* ---------- theme ---------- */

static void test_theme(void) {
    tui_theme_t *th = tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR);
    CHECK(th != NULL);
    CHECK_STR(th->fg[TUI_TC_ACCENT], "\x1b[38;2;254;188;56m");
    CHECK_STR(th->fg[TUI_TC_TEXT], "\x1b[39m");
    CHECK_STR(th->fg[TUI_TC_STATUS_LINE_SEP], "\x1b[38;5;244m");
    CHECK(th->nspinner == 8);
    tui_theme_free(th);
    th = tui_theme_builtin("light", TUI_COLOR_256);
    CHECK(th && strstr(th->fg[TUI_TC_ACCENT], "38;5;"));
    tui_theme_free(th);
    CHECK(tui_rgb_to_256(255, 0, 0) == 196);
    CHECK(tui_rgb_to_256(128, 128, 128) == 244);
    CHECK(tui_theme_slot_from_name("mdHeading") == TUI_TC_MD_HEADING);
    char *err = NULL;
    json_t *j = json_parse_str("{\"name\":\"x\",\"colors\":{\"accent\":\"#ff0000\"}}");
    th = tui_theme_from_json(j, TUI_COLOR_TRUECOLOR, &err);
    CHECK(th == NULL && err && strstr(err, "missing required colors"));
    free(err);
    json_free(j);
    /* a theme without btwMode takes accent (omp bbeb8f328b) */
    size_t dn = 0;
    const char *dd = embed_get("assets/tui/themes/dark.json", &dn);
    j = dd ? json_parse(dd, dn, NULL) : NULL;
    CHECK(j != NULL);
    if (j) {
        json_del((json_t *)json_get(j, "colors"), "btwMode");
        th = tui_theme_from_json(j, TUI_COLOR_TRUECOLOR, NULL);
        CHECK(th && !strcmp(th->fg[TUI_TC_BTW_MODE], th->fg[TUI_TC_ACCENT]));
        tui_theme_free(th);
        json_free(j);
    }
}

/* ---------- markdown ---------- */

static strvec_t md_plain(const char *src, int width) {
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    strvec_t lines = {0}, plain = {0};
    tui_md_render(src, width, &o, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        CHECK(tui_visible_width(lines.v[i]) <= width);
        strvec_push_own(&plain, tui_strip_ansi(lines.v[i]));
    }
    strvec_free(&lines);
    return plain;
}

static bool has_line(const strvec_t *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i], s)) return true;
    return false;
}

/* rich blocks, file/commit chips, inline tags and diff fences (omp d5eb2d004b, 75629de0be, 53f784a570, e9a0959e33,
 * d0a5f6dbd6; packages/tui/test/markdown/directives.test.ts); layouts checked side by side with omp 19.7.0 */
static bool rows_are(const strvec_t *v, const char *const *want) {
    size_t n = 0;
    while (want[n]) n++;
    bool ok = v->n == n;
    for (size_t i = 0; ok && i < n; i++) {
        size_t l = strlen(v->v[i]);
        while (l && v->v[i][l - 1] == ' ') l--;
        ok = strlen(want[i]) == l && !strncmp(v->v[i], want[i], l);
    }
    if (!ok)
        for (size_t i = 0; i < v->n; i++) fprintf(stderr, "  |%s|\n", v->v[i]);
    return ok;
}

#define CHECK_ROWS(md, width, ...)                                                    \
    do {                                                                              \
        strvec_t r_ = md_plain(md, width);                                            \
        CHECK(rows_are(&r_, (const char *const[]){__VA_ARGS__, NULL}));                \
        strvec_free(&r_);                                                             \
    } while (0)

static void test_rich_blocks(void) {
    tui_theme_set(tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR));
    /* callouts: the kind's icon and label (or the title), a bar on every row; aliases; a closer inside fenced code */
    CHECK_ROWS(":::info\nbody\n:::", 40, "\xe2\x94\x83 \xe2\x93\x98 Note", "\xe2\x94\x83 body");
    CHECK_ROWS(":::warning [Watch out]\n```\n:::\n```\n:::\nafter", 40, "\xe2\x94\x83 \xe2\x9a\xa0 Watch out",
               "\xe2\x94\x83 ```", "\xe2\x94\x83   :::", "\xe2\x94\x83 ```", "", "after");
    /* an opener interrupts a paragraph; an unknown name stays prose */
    CHECK_ROWS("para\n:::tip\nx\n:::\n:::nope\ny", 40, "para", "", "\xe2\x94\x83 \xf0\x9f\x92\xa1 Tip", "\xe2\x94\x83 x",
               "", ":::nope", "y");
    /* a GitHub alert and an HTML fold */
    CHECK_ROWS("> [!CAUTION] Stop\n> now", 40, "\xe2\x94\x83 \xf0\x9f\x9b\x91 Stop", "\xe2\x94\x83 now");
    CHECK_ROWS("<details><summary>More</summary>\ninside\n</details>", 40, "\xe2\x96\xbe More", "  inside");
    /* tabs flatten under chips; untitled tabs are numbered; consecutive members form an implicit group */
    CHECK_ROWS(":::tab A\none\n:::\n\n:::tab\ntwo\n:::", 40, " A", "one", "", " Tab 2", "two");
    /* columns sit side by side when each gets 30 cells, else stack */
    CHECK_ROWS(":::columns\n:::column\nleft\n:::\n:::column\nright\n:::\n:::", 70,
               "left                                right");
    CHECK_ROWS(":::columns\n:::column\nleft\n:::\n:::column\nright\n:::\n:::", 40, "left", "", "right");
    /* cards: rounded boxes at the group's natural width, the title in the top border */
    CHECK_ROWS(":::cards\n:::card T\nbody\n:::\n:::", 40, "\xe2\x95\xad\xe2\x94\x80 T \xe2\x94\x80\xe2\x94\x80"
               "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
               "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x95\xae",
               "\xe2\x94\x82 body             \xe2\x94\x82",
               "\xe2\x95\xb0\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
               "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
               "\xe2\x94\x80\xe2\x95\xaf");
    /* steps: status glyphs from markers and task boxes, numbered through the block, a connector under wrapped rows */
    CHECK_ROWS(":::steps\n- [x] one two three\n- \xe2\x9c\x97 bad\n- todo\n:::", 14, "\xe2\x9c\x93 1. one two",
               "\xe2\x94\x82    three", "\xe2\x9c\x97 2. bad", "\xe2\x97\x8b 3. todo");
    /* stats: before → after with the rounded change, the label after ` · ` */
    CHECK_ROWS(":::stats\n- 10ms -> 15ms \xc2\xb7 p50\n- 7 \xc2\xb7 runs\n:::", 60,
               "10ms \xe2\x86\x92 15ms (+50%) p50 \xe2\x94\x82 7 runs");
    /* trees: branches, a directory's children under a rail */
    CHECK_ROWS(":::tree\n- src/\n  - a.c\n- b.c\n:::", 40, "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 src/",
               "\xe2\x94\x82   \xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 a.c", "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 b.c");
    /* file:line chips (code spans, bare locations, line lists); a link label, extensionless names and URLs stay text */
    CHECK_ROWS("`disk.rs:108,234` src/a.c:3 [`x.ts:1`](http://h) Makefile:2 localhost:80", 80,
               "\xf0\x9f\xa6\x80\xc2\xa0" "disk.rs:108,234 \xe2\x92\xb8\xc2\xa0src/a.c:3 x.ts:1 (http://h) Makefile:2 localhost:80");
    CHECK_ROWS("see `notes.zzz:7`", 40, "see \xf0\x9f\x93\x84\xc2\xa0notes.zzz:7");
    /* commit chips: lowercase hex with a digit and a letter, 7-40 long */
    CHECK_ROWS("`3f8bb10` `deadbeef` `1234567` `3F8BB10`", 60, "\xe2\x97\x8b\xc2\xa0" "3f8bb10 deadbeef 1234567 3F8BB10");
    /* [INFERENCE] pills, except as a link label or with a reference definition of its name */
    CHECK_ROWS("a [INFERENCE] b [inference](http://x)", 60, "a  inference  b inference (http://x)");
    CHECK_ROWS("[inference]: http://x\n\na [INFERENCE] b", 60, "a [INFERENCE] b");
    /* diff fences: the changed file names the fence, lines keep their text */
    CHECK_ROWS("```diff\n--- a/x.c\n+++ b/x.c\n@@ -1 +1 @@\n-a\n+b\n```", 40, "```diff x.c", "  --- a/x.c",
               "  +++ b/x.c", "  @@ -1 +1 @@", "  -a", "  +b", "```");
    /* H3 and deeper draw no # marks */
    CHECK_ROWS("### Three\n\n###### Six", 40, "Three", "", "Six");
    /* a no-break space glues a chip's glyph to its label when wrapping (omp 3c97fcef22) */
    strvec_t w = {0};
    tui_wrap_text_with_ansi("see \xf0\x9f\x93\x84\xc2\xa0src/a.ts:1", 14, &w);
    CHECK(w.n == 2 && !strcmp(w.v[1], "\xf0\x9f\x93\x84\xc2\xa0src/a.ts:1"));
    strvec_free(&w);
    tui_wrap_text_with_ansi("see \xf0\x9f\x93\x84\xc2\xa0" "abcdefghij", 8, &w);
    CHECK(w.n == 3 && !strcmp(w.v[1], "\xf0\x9f\x93\x84\xc2\xa0" "abcde") && !strcmp(w.v[2], "fghij"));
    strvec_free(&w);
}

/* omp's lexer underlines one line: `a\nb\n---` is paragraph `a` then heading `b` (a skill file's frontmatter) */
static void test_setext_one_line(void) {
    strvec_t p = md_plain("name: sk1\ndescription: A skill\n---\nbody", 60);
    CHECK(p.n >= 5);
    if (p.n >= 5) {
        CHECK_STR(p.v[0], "name: sk1");
        CHECK_STR(p.v[1], "");
        CHECK_STR(p.v[2], "description: A skill");
    }
    strvec_free(&p);
    p = md_plain("Title\n===\nbody", 60);
    CHECK(p.n >= 1 && !strcmp(p.v[0], "Title"));
    strvec_free(&p);
}

static void test_markdown(void) {
    tui_theme_set(tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR));
    const char *doc = "# Title\n"
                      "\n"
                      "Some **bold** and *italic* text with `code` and a [link](https://example.com).\n"
                      "\n"
                      "- item one\n"
                      "- item two\n"
                      "  - nested\n"
                      "1. first\n"
                      "2. second\n"
                      "\n"
                      "> quoted text\n"
                      "\n"
                      "```c\n"
                      "int main(void) { return 0; }\n"
                      "```\n"
                      "\n"
                      "| Name | Value |\n"
                      "|------|------:|\n"
                      "| a    | 1     |\n"
                      "\n"
                      "---\n"
                      "### Sub\n";
    strvec_t p = md_plain(doc, 60);
    CHECK(p.n > 10);
    CHECK(has_line(&p, "Title"));
    CHECK(has_line(&p, "Some bold and italic text with code and a link"));
    CHECK(has_line(&p, "(https://example.com)."));
    CHECK(has_line(&p, "- item one"));
    CHECK(has_line(&p, "  - nested"));
    CHECK(has_line(&p, "1. first"));
    CHECK(has_line(&p, "2. second"));
    CHECK(has_line(&p, "\xe2\x96\x8f quoted text"));
    CHECK(has_line(&p, "```c"));
    CHECK(has_line(&p, "  int main(void) { return 0; }"));
    CHECK(has_line(&p, "\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xac"
                       "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x90"));
    CHECK(has_line(&p, "\xe2\x94\x82 Name \xe2\x94\x82 Value \xe2\x94\x82"));
    CHECK(has_line(&p, "\xe2\x94\x82 a    \xe2\x94\x82     1 \xe2\x94\x82"));
    CHECK(has_line(&p, "Sub")); /* H3 and deeper draw no `#` marks (omp d5eb2d004b) */
    /* title followed by blank line */
    CHECK(p.n >= 2 && !strcmp(p.v[0], "Title") && !strcmp(p.v[1], ""));
    strvec_free(&p);

    /* raw output checks: bold SGR, OSC 8 link, keyword coloring */
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    o.hyperlinks = true;
    strvec_t raw = {0};
    tui_md_render(doc, 60, &o, &raw);
    char *all = strvec_join(&raw, "\n");
    CHECK(strstr(all, "\x1b[1mbold") != NULL);
    CHECK(strstr(all, "\x1b]8;;https://example.com\a") != NULL);
    CHECK(strstr(all, "\x1b[38;2;86;156;214mreturn") != NULL); /* syntaxKeyword #569CD6 */
    free(all);
    strvec_free(&raw);

    /* streaming: unclosed fence renders without crashing */
    p = md_plain("text\n```python\ndef f():\n    pass", 40);
    CHECK(has_line(&p, "  def f():"));
    strvec_free(&p);

    /* task items keep their checkbox after the marker; wrapped rows hang under the task text (omp 687367522b) */
    p = md_plain("- [x] Ship the fix today\n- [ ] Add a regression test", 20);
    CHECK(p.n == 5 && !strcmp(p.v[0], "- [x] Ship the fix") && !strcmp(p.v[1], "      today") &&
          !strcmp(p.v[2], "- [ ] Add a") && !strcmp(p.v[3], "      regression") && !strcmp(p.v[4], "      test"));
    strvec_free(&p);

    /* wrapping keeps widths */
    p = md_plain("word word word word word word word word word word word word", 20);
    CHECK(p.n == 3);
    strvec_free(&p);

    /* narrow table falls back */
    p = md_plain("| a | b | c | d |\n|---|---|---|---|\n| 1 | 2 | 3 | 4 |", 8);
    CHECK(p.n >= 2);
    strvec_free(&p);

    /* deep nesting is bounded */
    sb_t deep = SB_INIT;
    for (int i = 0; i < 500; i++) sb_append(&deep, "> ");
    sb_append(&deep, "deep");
    p = md_plain(sb_cstr(&deep), 40);
    CHECK(p.n >= 1);
    strvec_free(&p);
    sb_clear(&deep);
    for (int i = 0; i < 300; i++) {
        sb_repeat(&deep, "  ", i);
        sb_append(&deep, "- x\n");
    }
    p = md_plain(sb_cstr(&deep), 2000);
    CHECK(p.n >= 1);
    strvec_free(&p);
    sb_free(&deep);

    /* emphasis edge cases */
    char *s = tui_md_inline("snake_case_name and a * b * c", NULL);
    char *sp = tui_strip_ansi(s);
    CHECK_STR(sp, "snake_case_name and a * b * c");
    free(sp);
    free(s);
    /* markers and brackets inside code spans, autolinks, html and link destinations neither open nor close
     * (omp f1bb4dbeed) */
    s = tui_md_inline("*use `*` as the marker*", NULL);
    sp = tui_strip_ansi(s);
    CHECK_STR(sp, "use * as the marker");
    CHECK(strstr(s, "\x1b[3m") != NULL);
    free(sp);
    free(s);
    s = tui_md_inline("**a <x b=\"**\"> c** and *d [e](f*g) h*", NULL);
    sp = tui_strip_ansi(s);
    CHECK_STR(sp, "a <x b=\"**\"> c and d e (f*g) h");
    free(sp);
    free(s);
    s = tui_md_inline("[a `]` b](https://u.example) ***x `***` y***", NULL);
    sp = tui_strip_ansi(s);
    CHECK(strstr(sp, "a ] b") != NULL && strstr(sp, "](") == NULL && strstr(sp, "x *** y") != NULL);
    free(sp);
    free(s);
    /* bare e-mail addresses (marked/core.ts url step): a mailto: link from the start of the local-character run */
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.hyperlinks = true;
    s = tui_md_inline("clone git@gitlab.example.com:grp/p.git or mail (a.b+c@x-y.example.org).", &mo);
    CHECK(strstr(s, "\x1b]8;;mailto:git@gitlab.example.com\a") != NULL);
    CHECK(strstr(s, "\x1b]8;;mailto:a.b+c@x-y.example.org\a") != NULL);
    free(s);
    s = tui_md_inline("x_y@a.com, no@tld, foo@bar. and _em@x.io_", &mo);
    CHECK(strstr(s, "mailto:x_y@a.com\a") != NULL);
    CHECK(strstr(s, "mailto:no@tld") == NULL && strstr(s, "mailto:foo@bar") == NULL);
    CHECK(strstr(s, "mailto:em@x.io\a") != NULL);
    free(s);
    s = tui_md_inline("see www.ex.com/a@b.io and www.ex.com/q ok", &mo);
    sp = tui_strip_ansi(s);
    CHECK_STR(sp, "see www.ex.com/a@b.io and www.ex.com/q (http://www.ex.com/q) ok");
    CHECK(strstr(s, "\x1b]8;;mailto:www.ex.com/a@b.io\a") != NULL);
    free(sp);
    free(s);
    /* bare URLs: omp-autolink-boundary keeps a scheme glued to a word as text; trimBareUrl; ~~ bounds them */
    s = tui_md_inline("foohttps://a.io/x, HTTPS://B.IO/y. (see https://d.io/p_(q))) \"https://g.io/h ~~www.s.io~~ foo/www.a@b.com", &mo);
    CHECK(strstr(s, "8;;https://a.io") == NULL && strstr(s, "8;;https://g.io") == NULL);
    CHECK(strstr(s, "\x1b]8;;HTTPS://B.IO/y\a") != NULL && strstr(s, "\x1b]8;;https://d.io/p_(q)\a") != NULL);
    CHECK(strstr(s, "\x1b]8;;http://www.s.io\a") != NULL && strstr(s, "\x1b]8;;mailto:a@b.com\a") != NULL);
    free(s);
}

/* ---------- golden transcript renders (captures of omp under tmux, titanium theme; recaptured from v19.4.0; basic and lists from v19.7.0) ----------
 * tests/tui/golden/<name>.ansi are `tmux capture-pane -e` cuts (tests/tui/mkgolden.py) of the reference app
 * rendering tests/tui/fixtures/<name>.md through the mock model. tmux re-encodes SGR, so both sides are
 * reduced to cells: every visible character tagged with its effective attributes and colors. */

/* one line of cells; `st` carries over between lines (tmux capture) or starts fresh (TUI lines) */
static char *cells(const char *line, tui_sgr_t *st) {
    sb_t b = SB_INIT;
    char key[160] = "", cur[160] = "";
    size_t n = strlen(line), last_visible = 0;
    sb_t out = SB_INIT;
    for (size_t i = 0; i < n;) {
        if (line[i] == 0x1b) {
            size_t l = tui_esc_len(line + i, n - i);
            if (!l) l = 1;
            tui_sgr_feed(st, line + i, l);
            i += l;
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(line + i, n - i, &cp);
        snprintf(key, sizeof key, "%s%s%s%s%s%s|%s|%s", st->bold ? "b" : "", st->dim ? "d" : "", st->italic ? "i" : "",
                 st->underline ? "u" : "", st->strike ? "s" : "", st->inverse ? "r" : "", st->fg, st->bg);
        if (strcmp(key, cur)) {
            sb_appendf(&b, "{%s}", key);
            snprintf(cur, sizeof cur, "%s", key);
        }
        sb_appendn(&b, line + i, (size_t)k);
        if (cp != ' ') last_visible = b.len;
        i += (size_t)k;
    }
    sb_appendn(&out, b.s ? b.s : "", last_visible); /* tmux drops trailing blank cells */
    sb_free(&b);
    return sb_detach(&out);
}

static void check_golden(const char *name, const strvec_t *got) {
    char *path = xasprintf("tests/tui/golden/%s.ansi", name);
    char *want = fs_read(path, NULL);
    CHECK(want != NULL);
    if (!want) {
        free(path);
        return;
    }
    strvec_t wl = str_split_lines(want, strlen(want));
    while (wl.n && !wl.v[wl.n - 1][0]) free(vec_pop(&wl));
    tui_sgr_t ws;
    tui_sgr_reset(&ws);
    size_t n = MAX(wl.n, got->n);
    int bad = 0;
    for (size_t i = 0; i < n; i++) {
        char *a = i < wl.n ? cells(wl.v[i], &ws) : xstrdup("<missing>");
        tui_sgr_t gs;
        tui_sgr_reset(&gs);
        char *b = i < got->n ? cells(got->v[i], &gs) : xstrdup("<missing>");
        if (strcmp(a, b) && bad++ < 3) fprintf(stderr, "golden %s line %zu:\n  want %s\n  got  %s\n", name, i + 1, a, b);
        CHECK(!strcmp(a, b));
        free(a);
        free(b);
    }
    strvec_free(&wl);
    free(want);
    free(path);
}

static strvec_t render_fixture(const char *name, tui_md_opts_t *o, int width) {
    char *path = xasprintf("tests/tui/fixtures/%s.md", name);
    char *src = fs_read(path, NULL);
    CHECK(src != NULL);
    strvec_t out = {0};
    if (src) {
        char *t = str_trim(src);
        tui_md_render(t, width, o, &out);
        free(t);
    }
    free(src);
    free(path);
    return out;
}

/* inline and block HTML (omp 19.4 text/markdown renderInline / renderHtmlBlock over marked's html tokens); the expected
 * rows are omp 19.4.0's assistant-message render at 100 columns (98 content), captured with tests/tui/compare.sh */
static void test_markdown_html(void) {
    tui_theme_set(tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR));
    const struct {
        const char *md;
        const char **want;
    } cases[] = {
        {"call <form><p>Pick a <b>store</b></p><fieldset><legend>Store</legend><label><input type=\\\"radio\\\" name=\\\"s\\\" value=\\\"sqlite\\\" checked> SQLite</label></fieldset></form> end",
         (const char *[]){"call <form>", "Pick a <b>store</b>", "<fieldset><legend>Store</legend><label><input type=\\\"radio\\\" name=\\\"s\\\" value=\\\"sqlite\\\" checked>", "SQLite</label></fieldset></form> end", NULL}},
        {"x <ol start=3><li>a</li><li>b</li></ol> y\n\n<ol start=3><li>a</li><li>b</li></ol>\n\nafter",
         (const char *[]){"x", "3. a", "4. b", " y", "", "3. a", "4. b", "", "after", NULL}},
        {"<ul><li>Parent<ul><li>Child</li><li>Second child</li></ul><ol start=\"3\"><li>Ordered child</li></ol></li><li>Sibling</li></ul>\n\nFirst<br><br>Second, a<br/>b<br />c\n\n<p></p>Visible\n\n<ul>\n  <li>First</li>\n  <li>Second</li>\n</ul>\n\nend",
         (const char *[]){"\xe2\x80\xa2" " Parent", "  " "\xe2\x80\xa2" " Child", "  " "\xe2\x80\xa2" " Second child", "  3. Ordered child", "\xe2\x80\xa2" " Sibling", "", "First", "", "Second, a", "b", "c", "", "Visible", "", "\xe2\x80\xa2" " First", "\xe2\x80\xa2" " Second", "", "end", NULL}},
        {"before\n\n<hr>\n\nafter <hr/> x <blockquote>q</blockquote> y\n\n<blockquote>heads up, <code>a &lt; b</code> warning</blockquote>\n\ntail",
         (const char *[]){"before", "", "<hr80>", "", "after", "x q y", "", "\xe2\x96\x8f" " heads up, a < b warning", "", "tail", NULL}},
        {"a <code>a &lt; b</code> c <!-- hidden --> d <code>x \\* `y` *z* [l](http://u) &amp;lt; <b>t</b></code> **<code>b</code>** <span>s</span> e &#10; f &#x41;&amp;&nbsp;g <a title=\"x>y\" href=\\\"q\\\">L</a> <img src=\"a.png\"/> </code> h <code>dangling",
         (const char *[]){"a a < b c  d x \\* `y` *z* [l](http://u) &lt; <b>t</b> b s e", " f A& g <a title=\"x>y\" href=\\\"q\\\">L</a> <img src=\"a.png\"/>  h dangling", NULL}},
        {"# Head <code>x</code> <br> two\n\n- item <b>bold</b><br>next\n- <ul><li>in</li></ul>\n- item\n  <div>\n  blk <p>p</p>\n  </div>\n  after\n\n| A | B |\n| --- | --- |\n| x<hr>y | <code>&amp;self</code> <ol start=\"2\"><li>q</li><li>r</li></ol> |\n\n> quote <br> line\n> <p>para</p>\n\n<div class=\"a\">\n<p>Hello &amp; <em>world</em></p>\n\n<ol start=' 7'><li>s</li></ol>\n</div>\nfinal",
         (const char *[]){"Head x", "two", "", "- item <b>bold</b>", "  next", "- " "\xe2\x80\xa2" " in", "- item", "  <div>", "  blk <p>p</p>", "  </div>", "  after", "", "\xe2\x94\x8c" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\xac" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x90", "\xe2\x94\x82" " A " "\xe2\x94\x82" " B     " "\xe2\x94\x82", "\xe2\x94\x9c" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\xbc" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\xa4", "\xe2\x94\x82" " x " "\xe2\x94\x82" " &self " "\xe2\x94\x82", "\xe2\x94\x82" " y " "\xe2\x94\x82" " 2. q  " "\xe2\x94\x82", "\xe2\x94\x82" "   " "\xe2\x94\x82" " 3. r  " "\xe2\x94\x82", "\xe2\x94\x94" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\xb4" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x98", "", "\xe2\x96\x8f" " quote", "\xe2\x96\x8f" " line", "\xe2\x96\x8f", "\xe2\x96\x8f" " para", "", "<div class=\"a\">", "<p>Hello &amp; <em>world</em></p>", "", "1. s", "", "</div>", "", "final", NULL}},
        {"a</p>\n\nb<br>\n\n**c<br>**\n\nd\n\n- e<br>\n- f\n\n| g |\n| - |\n| h<br> |\n\nend",
         (const char *[]){"a", "", "b", "", "", "c", "", "", "d", "", "- e", "", "- f", "", "\xe2\x94\x8c" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x90", "\xe2\x94\x82" " g " "\xe2\x94\x82", "\xe2\x94\x9c" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\xa4", "\xe2\x94\x82" " h " "\xe2\x94\x82", "\xe2\x94\x94" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x80" "\xe2\x94\x98", "", "end", NULL}},
        {"x **<ol><li>a</li></ol>** <li>b</li> *<ul><li>c<ul><li>d</li></ul></li></ul>* e ~~f<br>~~ g\n\nA <input\nvalue=\"q\"> B <a title=\"x> C <p class=\"a>b\">D</p> <BR>E<P>F</P> G<Br/>H\n\nI &#0; J &#99999999; L &#65 M &AMP; N &#x4a;&#X4B;\n\n<!-- multi\nline -->\nafter comment\n\n<!-->\nz",
         (const char *[]){"x 1. a", "\xe2\x80\xa2" " b " "\xe2\x80\xa2" " c", "  " "\xe2\x80\xa2" " d e f", " g", "", "A <input", "value=\"q\"> B <a title=\"x> C <p class=\"a>b\">D", "E", "F", " G", "H", "", "I &#0; J &#99999999; L &#65 M & N JK", "", "after comment", "", "<!-->", "", "z", NULL}},
        {"<details>\n<summary>More</summary>\n\nhidden <b>x</b>\n</details>\n\n<p>open para\n\nstill html</p>\nnext",
         /* omp d5eb2d004b: a <details> block is a fold (always open), its summary in bold */
         (const char *[]){"\xe2\x96\xbe More", "  hidden <b>x</b>", "", "open para", "", "still html", "", "next", NULL}},
        {"<pre>\n  keep  <code>c</code>\n</pre>\n\n<table><tr><td>1</td></tr></table>\n\nok <user@example.com> <http://a.b/c> <x-y z=\"1\">w</x-y>",
         (const char *[]){"<pre>", "  keep  <code>c</code>", "</pre>", "", "<table><tr><td>1</td></tr></table>", "", "ok user@example.com http://a.b/c <x-y z=\"1\">w</x-y>", NULL}},
    };
    sb_t hr = SB_INIT;
    sb_repeat(&hr, "\xe2\x94\x80", 80);
    for (size_t k = 0; k < ARRAY_LEN(cases); k++) {
        strvec_t got = md_plain(cases[k].md, 98);
        size_t n = 0;
        while (cases[k].want[n]) n++;
        bool ok = got.n == n;
        for (size_t i = 0; ok && i < n; i++) {
            char *g = got.v[i];
            size_t gl = strlen(g);
            while (gl && g[gl - 1] == ' ') g[--gl] = 0; /* the terminal capture drops trailing blanks */
            const char *w = !strcmp(cases[k].want[i], "<hr80>") ? sb_cstr(&hr) : cases[k].want[i];
            if (strcmp(g, w)) ok = false;
        }
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "html case %zu: got %zu rows, want %zu\n", k + 1, got.n, n);
            for (size_t i = 0; i < got.n; i++) fprintf(stderr, "  |%s|\n", got.v[i]);
        }
        strvec_free(&got);
    }
    sb_free(&hr);

    /* upstream markdown.test.ts: entities inside and outside tags, stripped span/text, empty comments, <p></p> */
    strvec_t p = md_plain("<span>&lt;\xe2\x96\x83&gt;</span> &amp; &quot;test&quot; &#128512; &#x1F600;", 80);
    CHECK(p.n == 1 && !strcmp(p.v[0], "<\xe2\x96\x83> & \"test\" \xf0\x9f\x98\x80 \xf0\x9f\x98\x80"));
    strvec_free(&p);
    /* lone surrogates as omp's terminal writer draws them (checked side by side against omp 18.18.7): a high surrogate
     * swallows the next UTF-16 unit, a low one alone is U+FFFD, an entity pair is the astral character */
    p = md_plain("x &#xD800; y &#xDC00;z &#xD83D;&#xDE00; &#xD800;&#x41;B &#xD801;q &#xDBFF;&amp;r &#55296;\xc3\xa9 end", 80);
    CHECK(p.n == 1 && !strcmp(p.v[0], "x \xe2\x90\xa0y \xef\xbf\xbdz \xf0\x9f\x98\x80 \xe2\x91\x81"
                                      "B \xe2\xa1\xb1 \xf4\x82\x80\xa6r \xe2\x93\xa9 end"));
    strvec_free(&p);
    p = md_plain("<span></span><text>\xe2\x96\x83</text>", 80);
    CHECK(p.n == 1 && !strcmp(p.v[0], "\xe2\x96\x83"));
    strvec_free(&p);
    p = md_plain("<p>First result.</p><p>Second result.</p>", 80);
    CHECK(p.n == 2 && !strcmp(p.v[0], "First result.") && !strcmp(p.v[1], "Second result."));
    strvec_free(&p);
    p = md_plain("| Result |\n| --- |\n| <ul><li>Pass<br>OK</li></ul> |", 80);
    CHECK(has_line(&p, "\xe2\x94\x82 \xe2\x80\xa2 Pass \xe2\x94\x82") && has_line(&p, "\xe2\x94\x82 OK     \xe2\x94\x82"));
    strvec_free(&p);
    /* a <code> run renders exactly like a backtick code span */
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    strvec_t a = {0}, b = {0};
    tui_md_render("call <code>install()</code> now", 80, &o, &a);
    tui_md_render("call `install()` now", 80, &o, &b);
    CHECK(a.n == 1 && b.n == 1 && !strcmp(a.v[0], b.v[0]));
    strvec_free(&a);
    strvec_free(&b);
    /* inlineMarkdown (renderInline of the inline tokens): <code> runs collapse, an <ol> numbers its items */
    char *s = tui_md_inline("Use <code>&amp;self</code> not <code>&amp;mut self</code>", &o);
    char *sp = tui_strip_ansi(s);
    CHECK(!strcmp(sp, "Use &self not &mut self"));
    free(s);
    free(sp);
    /* hex colors in prose and a lone hex code span draw as swatches (omp 19.4 inline.ts swatch) */
    s = tui_md_inline("Color #ff8800, `#0af`, not#abc, #abc-x", &o);
    sp = tui_strip_ansi(s);
    CHECK(!strcmp(sp, "Color \xe2\x96\xa0 #ff8800, \xe2\x96\xa0 #0af, not#abc, #abc-x") && strstr(s, "\x1b[48;2;255;136;0m\x1b[38;2;0;0;0m#ff8800"));
    free(s);
    free(sp);
    s = tui_md_inline("<ol start=3><li>a</li><li>b</li></ol>", &o);
    sp = tui_strip_ansi(s);
    CHECK(!strcmp(sp, "3. a\n4. b"));
    free(s);
    free(sp);
}

/* spinner-clock.ts, frame-rate.ts */
static void test_motion_knobs(void) {
    CHECK(tui_spinner_animated());
    CHECK(tui_spinner_tick_delay(80) >= 1 && tui_spinner_tick_delay(80) <= 80);
    tui_set_spinner_interval(TUI_SPINNER_INTERVAL_STATIC);
    CHECK(!tui_spinner_animated());
    CHECK(tui_shared_spinner_frame(10) == 0 && tui_spinner_tick() == 0);
    tui_set_spinner_interval(TUI_DEFAULT_SPINNER_INTERVAL_MS);
    CHECK(tui_shared_spinner_frame(10) >= 0 && tui_shared_spinner_frame(10) < 10);
    tui_set_max_fps(4);
    CHECK(tui_min_frame_interval_ms() == 250.0);
    tui_set_max_fps(TUI_DEFAULT_MAX_FPS);
    CHECK(tui_motion_preset_interval(TUI_MOTION_REDUCED) == 250 && !tui_motion_preset_effects(TUI_MOTION_REDUCED));
    CHECK(tui_motion_preset_interval(TUI_MOTION_NONE) == 0 && !tui_motion_preset_effects(TUI_MOTION_NONE));
    CHECK(tui_motion_preset_interval(TUI_MOTION_FULL) == 80 && tui_motion_preset_effects(TUI_MOTION_FULL));
}

/* tui.colorfulMarkdown (colorful-markdown.test.ts): off keeps mdHeading/mdCode and uncolored emphasis */
static void test_colorful_markdown(void) {
    char *err = NULL;
    tui_theme_t *th = tui_theme_load("titanium", TUI_COLOR_TRUECOLOR, &err);
    CHECK(th != NULL);
    free(err);
    if (!th) return;
    tui_theme_set(th);
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    o.hyperlinks = false;
    const char *doc = "## Two\n\n**loud `code` tail** *soft*";
    const char *magenta = tui_ansi_fg_seq(NULL, TUI_ANSI_MAGENTA);
    strvec_t on = {0}, off = {0};
    tui_md_render(doc, 60, &o, &on);
    char *j = strvec_join(&on, "\n");
    CHECK(strstr(j, tui_ansi_fg_seq(NULL, TUI_ANSI_YELLOW)) != NULL);
    CHECK(strstr(j, magenta) != NULL);
    CHECK(strstr(j, tui_ansi_fg_seq(NULL, TUI_ANSI_GREEN)) != NULL);
    free(j);
    tui_md_set_colorful(false);
    tui_md_render(doc, 60, &o, &off);
    tui_md_set_colorful(true);
    j = strvec_join(&off, "\n");
    CHECK(strstr(j, tui_fg_seq(NULL, TUI_TC_MD_HEADING)) != NULL);
    CHECK(strstr(j, tui_fg_seq(NULL, TUI_TC_MD_CODE)) != NULL);
    CHECK(strstr(j, magenta) == NULL);
    free(j);
    strvec_free(&on);
    strvec_free(&off);
    /* a theme without terminal.ansi falls back to the terminal's own palette */
    char *src = fs_read("assets/tui/themes/dark.json", NULL);
    CHECK(src != NULL);
    json_t *bare = src ? json_parse(src, strlen(src), NULL) : NULL;
    CHECK(bare != NULL);
    if (bare) {
        tui_theme_t *one = tui_theme_from_json(bare, TUI_COLOR_TRUECOLOR, NULL);
        CHECK(one && !strcmp(one->ansi_fg[5], "\x1b[38;2;219;102;217m"));
        tui_theme_free(one);
        json_del(bare, "terminal");
        one = tui_theme_from_json(bare, TUI_COLOR_TRUECOLOR, NULL);
        CHECK(one && !strcmp(one->ansi_fg[5], "\x1b[38;5;5m"));
        tui_theme_free(one);
        json_free(bare);
    }
    free(src);
    /* a thinking block's forced run color stays over the strong role */
    tui_md_opts_t t = o;
    t.text_slot = TUI_TC_THINKING_TEXT;
    strvec_t th_out = {0};
    tui_md_render("**x**", 60, &t, &th_out);
    j = strvec_join(&th_out, "\n");
    CHECK(strstr(j, magenta) == NULL);
    free(j);
    strvec_free(&th_out);
}

static void test_golden(void) {
    char *err = NULL;
    tui_theme_t *th = tui_theme_load("titanium", TUI_COLOR_TRUECOLOR, &err);
    CHECK(th != NULL);
    free(err);
    if (!th) return;
    tui_theme_set(th);
    /* assistant prose: Markdown(text, 1, 0, theme, undefined, codeBlockIndent 0) */
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    o.hyperlinks = false;
    o.padding_x = 1;
    o.code_indent = 0;
    const char *const names[] = {"basic", "code", "lists", "mdedge", "regex", "hlpyts", "hlts", "math"};
    for (size_t i = 0; i < ARRAY_LEN(names); i++) {
        strvec_t got = render_fixture(names[i], &o, 100);
        check_golden(names[i], &got);
        strvec_free(&got);
    }
    /* thinking block (thinkingText, italic, default code indent), a spacer row, then the answer text */
    strvec_t got = {0};
    tui_md_opts_t t;
    tui_md_opts_default(&t);
    t.hyperlinks = false;
    t.padding_x = 1;
    t.text_slot = TUI_TC_THINKING_TEXT;
    t.italic = true;
    tui_md_render("Let me consider **this** carefully.\n\nSecond paragraph of thought.", 100, &t, &got);
    strvec_push(&got, "");
    tui_md_render("The answer is *42*.", 100, &o, &got);
    check_golden("think", &got);
    strvec_free(&got);
    /* user bubble: Markdown(text, 1, 1) on userMessageBg, prose in the contrast color of the bubble */
    tui_md_opts_t u;
    tui_md_opts_default(&u);
    u.hyperlinks = false;
    u.padding_x = 1;
    u.bg_slot = TUI_TC_USER_MESSAGE_BG;
    u.text_sgr = "\x1b[38;2;229;229;231m";
    got = (strvec_t){0};
    strvec_push_own(&got, tui_bgs(tui_theme(), TUI_TC_USER_MESSAGE_BG, "                                        "));
    tui_md_render("think:Let me consider **this** carefully.\\n\\nSecond paragraph of thought.|The answer is *42*.", 100,
                  &u, &got);
    check_golden("user", &got);
    strvec_free(&got);
    /* code highlighting by itself: unsupported languages come back verbatim */
    strvec_t hl = {0};
    tui_highlight_code("plain text", "no-such-lang", tui_theme(), &hl);
    CHECK(hl.n == 1 && !strcmp(hl.v[0], "plain text"));
    strvec_free(&hl);
    /* zig / zon blocks get colors (omp 3411531f39): keyword, string and comment spans differ from the source */
    CHECK(tui_highlight_supported("zig") && tui_highlight_supported("zon"));
    hl = (strvec_t){0};
    tui_highlight_code("const std = @import(\"std\"); // greet", "zig", tui_theme(), &hl);
    CHECK(hl.n == 1 && strstr(hl.v[0], "mconst\x1b[39m") && strstr(hl.v[0], "mstd\x1b[39m") && strstr(hl.v[0], " greet"));
    strvec_free(&hl);
    /* markdown (syntect's Markdown under omp's mapping, checked against omp 19.4.0): `#` punctuation, heading text
     * variable, a fence's language number, fence bodies and quotes plain */
    CHECK(tui_highlight_supported("md") && tui_highlight_supported("markdown"));
    hl = (strvec_t){0};
    tui_highlight_code("# Title\n> quote *x*\n```js\nconst a = 1;\n```\n- [l](u) &amp;", "md", tui_theme(), &hl);
    char *punct = xstrdup(tui_fg_seq(tui_theme(), TUI_TC_SYNTAX_PUNCTUATION)), *var = xstrdup(tui_fg_seq(tui_theme(), TUI_TC_SYNTAX_VARIABLE));
    char *h0 = xasprintf("%s#\x1b[39m %sTitle\x1b[39m", punct, var);
    CHECK(hl.n == 6 && !strcmp(hl.v[0], h0) && !strcmp(hl.v[1], "> quote *x*") && !strcmp(hl.v[3], "const a = 1;") &&
          strstr(hl.v[2], tui_fg_seq(tui_theme(), TUI_TC_SYNTAX_NUMBER)) && strstr(hl.v[5], "&\x1b[39m"));
    free(h0), free(punct), free(var);
    strvec_free(&hl);
    tui_theme_set(NULL);
}

/* ---------- editor ---------- */

static void feed(tui_editor_t *ed, const char *bytes) {
    tui_key_t k[256];
    size_t n = tui_keys_decode_all(bytes, strlen(bytes), k, 256);
    for (size_t i = 0; i < n; i++) {
        tui_editor_handle_key(ed, &k[i]);
        tui_key_free(&k[i]);
    }
}

static void check_text(tui_editor_t *ed, const char *expect) {
    char *t = tui_editor_get_text(ed);
    CHECK_STR(t, expect);
    free(t);
}

/* an ask waiting above the editor: takes Up from the first line while it waits */
static bool g_ask_waits;
static int g_ask_taken;
static bool up_to_ask(void *ud) {
    (void)ud;
    if (g_ask_waits) g_ask_taken++;
    return g_ask_waits;
}
static bool faint_on(void *ud) {
    (void)ud;
    return true;
}

static char *g_submitted;
static void on_submit(tui_editor_t *ed, const char *text, void *ud) {
    free(g_submitted);
    g_submitted = xstrdup(text);
}

static bool fake_provider(void *ud, const char *before, bool first_line, bool forced, tui_ac_result_t *out) {
    if (first_line && before[0] == '/' && !strchr(before, ' ')) {
        tui_ac_result_add(out, "/help ", "/help", "Show help");
        tui_ac_result_add(out, "/model ", "/model", "Pick model");
        out->prefix_len = strlen(before);
        return true;
    }
    return false;
}

/* a GitHub-ref-like provider: `#1` before the caret offers PR #1 */
static bool ref_provider(void *ud, const char *before, bool first_line, bool forced, tui_ac_result_t *out) {
    if (!str_ends(before, "#1")) return false;
    tui_ac_result_add(out, "pr://1 ", "PR #1", "a pull request");
    out->prefix_len = 2;
    return true;
}

/* omp 7c28a26987: the `#1` of a chip's own label (`📷 #1`) is never completed; typed by the user it is */
static void test_editor_chip_label_completion(void) {
    tui_editor_t *ed = tui_editor_new();
    tui_editor_set_autocomplete(ed, ref_provider, NULL);
    tui_editor_insert_atom(ed, "\xf0\x9f\x93\xb7 #1", "[Image #1]", NULL);
    feed(ed, "\x7f"); /* deleting the space insertAtom added leaves the caret right after the chip */
    CHECK(!tui_editor_autocomplete_open(ed));
    feed(ed, " see #1");
    CHECK(tui_editor_autocomplete_open(ed));
    tui_component_destroy(&ed->base);
}

static void test_editor(void) {
    tui_editor_t *ed = tui_editor_new();
    tui_editor_set_on_submit(ed, on_submit, NULL);
    feed(ed, "hello world");
    check_text(ed, "hello world");
    CHECK(ed->cc == 11);
    feed(ed, "\x17"); /* ctrl+w */
    check_text(ed, "hello ");
    feed(ed, "\x1f"); /* undo */
    check_text(ed, "hello world");
    feed(ed, "\x01"); /* ctrl+a */
    CHECK(ed->cc == 0);
    feed(ed, "\x1b" "f"); /* alt+f */
    CHECK(ed->cc == 5);
    feed(ed, "\x0b"); /* ctrl+k */
    check_text(ed, "hello");
    feed(ed, "\x19"); /* ctrl+y */
    check_text(ed, "hello world");
    feed(ed, "\x05\x1b" "b"); /* ctrl+e, alt+b */
    CHECK(ed->cc == 6);
    feed(ed, "\x1b" "d"); /* alt+d */
    check_text(ed, "hello ");
    feed(ed, "\x15"); /* ctrl+u */
    check_text(ed, "");
    /* multi-line via shift+enter (kitty) and alt+enter */
    feed(ed, "ab\x1b[13;2u" "cd\x1b\r" "ef");
    check_text(ed, "ab\ncd\nef");
    CHECK(ed->cl == 2 && ed->cc == 2);
    feed(ed, "\x1b[A"); /* up */
    CHECK(ed->cl == 1 && ed->cc == 2);
    feed(ed, "\x1b[D\x1b[D\x7f"); /* left left backspace joins lines */
    check_text(ed, "abcd\nef");
    CHECK(ed->cl == 0 && ed->cc == 2);
    feed(ed, "\x1b[3~"); /* delete */
    check_text(ed, "abd\nef");
    /* utf-8 backspace */
    tui_editor_clear(ed);
    feed(ed, "h\xc3\xa9\xe6\x97\xa5");
    feed(ed, "\x7f");
    check_text(ed, "h\xc3\xa9");
    /* submit */
    feed(ed, "\r");
    CHECK_STR(g_submitted, "h\xc3\xa9");
    CHECK(tui_editor_is_empty(ed));
    /* history */
    feed(ed, "second\r");
    feed(ed, "\x1b[A");
    check_text(ed, "second");
    feed(ed, "\x1b[A");
    check_text(ed, "h\xc3\xa9");
    feed(ed, "\x1b[B\x1b[B");
    check_text(ed, "");
    /* Editor.onUpFromTop (omp 093f499464): Up on the first line goes to the host when it takes it (an ask above),
     * else recalls history */
    g_ask_waits = true;
    g_ask_taken = 0;
    ed->up_from_top = up_to_ask;
    ed->ask_hook_ud = ed;
    feed(ed, "\x1b[A");
    check_text(ed, "");
    tui_editor_set_text(ed, "draft\nsecond line");
    feed(ed, "\x1b[A"); /* second line -> first line: the cursor moves */
    CHECK(g_ask_taken == 1);
    feed(ed, "\x1b[A"); /* on the first line: out to the ask */
    CHECK(g_ask_taken == 2);
    check_text(ed, "draft\nsecond line");
    g_ask_waits = false;
    tui_editor_clear(ed);
    feed(ed, "\x1b[A");
    check_text(ed, "second");
    feed(ed, "\x1b[B");
    ed->up_from_top = NULL;
    /* CustomEditor.faint: every row faint, re-applied after each reset */
    {
        ed->faint_fn = faint_on;
        strvec_t fo = {0};
        tui_component_render(&ed->base, 20, &fo);
        CHECK(fo.n && str_starts(fo.v[0], "\x1b[2m") && str_ends(fo.v[0], "\x1b[22m"));
        for (size_t i = 0; i < fo.n; i++) {
            for (const char *q = fo.v[i]; (q = strstr(q, "\x1b[0m")); q += 4) CHECK(str_starts(q + 4, "\x1b[2m"));
            for (const char *q = fo.v[i]; (q = strstr(q, "\x1b[m")); q += 3) CHECK(str_starts(q + 3, "\x1b[2m"));
        }
        strvec_free(&fo);
        ed->faint_fn = NULL;
    }
    /* large paste collapses into a marker */
    sb_t big = SB_INIT;
    sb_append(&big, "\x1b[200~");
    for (int i = 0; i < 15; i++) sb_appendf(&big, "line %d\n", i);
    sb_append(&big, "\x1b[201~");
    feed(ed, "x ");
    feed(ed, sb_cstr(&big));
    sb_free(&big);
    check_text(ed, "x [Paste #1, +16 lines]");
    char *exp = tui_editor_get_expanded_text(ed);
    CHECK(str_starts(exp, "x line 0\nline 1\n") && strstr(exp, "line 14\n"));
    free(exp);
    CHECK(!tui_editor_opens_with_paste(ed)); /* typed text leads */
    feed(ed, "\x7f"); /* atomic delete */
    check_text(ed, "x ");
    { /* a draft opening with a collapsed paste (Markdown's `![alt](url)` first): its `!` is pasted, never a shell sigil
       * (omp eeaec9ce7f, 4a942241e6); an image or skill chip first is not a paste */
        tui_editor_t *pe = tui_editor_new();
        sb_t md = SB_INIT;
        sb_append(&md, "\x1b[200~![logo](https://x.example/l.png)\n");
        for (int i = 0; i < 12; i++) sb_appendf(&md, "para %d\n", i);
        sb_append(&md, "\x1b[201~");
        feed(pe, "  ");
        feed(pe, sb_cstr(&md));
        sb_free(&md);
        CHECK(tui_editor_opens_with_paste(pe));
        tui_editor_clear(pe);
        tui_editor_insert_atom(pe, "\xf0\x9f\x93\xb7 #1", "[Image #1]", NULL);
        CHECK(!tui_editor_opens_with_paste(pe));
        tui_editor_clear(pe);
        tui_editor_insert_text_attachment(pe, "!rm -rf build\nmake", NULL, NULL);
        CHECK(tui_editor_opens_with_paste(pe));
        tui_component_destroy(&pe->base);
    }
    /* small paste inserted verbatim, CRLF normalized */
    feed(ed, "\x1b[200~a\r\nb\x1b[201~");
    check_text(ed, "x a\nb");
    /* word wrap layout and cursor marker */
    tui_editor_clear(ed);
    feed(ed, "aaaa bbbb cccc dddd");
    ed->base.focused = true;
    strvec_t out = {0};
    tui_component_render(&ed->base, 12, &out);
    CHECK(out.n == 4); /* border, 2 content rows, border */
    int marker_row = -1;
    for (size_t i = 0; i < out.n; i++) {
        CHECK(tui_visible_width(out.v[i]) <= 12);
        if (strstr(out.v[i], TUI_CURSOR_MARKER)) marker_row = (int)i;
    }
    CHECK(marker_row == 2);
    if (out.n == 4) {
        char *pl = tui_strip_ansi(out.v[1]);
        CHECK(str_starts(pl, "aaaa bbbb "));
        free(pl);
    }
    strvec_free(&out);
    /* up moves by visual line */
    feed(ed, "\x1b[A");
    CHECK(ed->cl == 0 && ed->cc == 9);
    /* autocomplete */
    tui_editor_clear(ed);
    tui_editor_set_autocomplete(ed, fake_provider, NULL);
    feed(ed, "/m");
    CHECK(tui_editor_autocomplete_open(ed));
    feed(ed, "\x1b[B\t"); /* down, tab accept */
    check_text(ed, "/model ");
    CHECK(!tui_editor_autocomplete_open(ed));
    tui_component_destroy(&ed->base);
    free(g_submitted);
    g_submitted = NULL;
}

/* ---------- select list ---------- */

/* ---------- the prompt as a Tern terminal's field ---------- */

static bool field_on_event(tui_node_t *n, const tui_event_t *ev, void *ud) { return tui_editor_field_event(ud, ev); }

/* what ui/composer describes, reduced to the field */
static tui_node_t *field_describe(tui_component_t *c) {
    tui_editor_t *ed = (tui_editor_t *)c;
    tui_node_t *col = tui_node_new("col"), *field = tui_node_new("editor");
    char *text = tui_editor_get_text(ed);
    tui_node_set_key(field, "input");
    tui_node_set_str(field, "text", text);
    int64_t caret = 0;
    size_t at = tui_editor_caret(ed);
    for (size_t i = 0; i < at; i++) caret += ((unsigned char)text[i] & 0xC0) != 0x80 ? (unsigned char)text[i] >= 0xF0 ? 2 : 1 : 0;
    tui_node_set_int(field, "cursor", caret);
    free(text);
    tui_node_add(col, field);
    tui_node_set_handlers(col, &(tui_handlers_t){.on_event = field_on_event, .ud = ed});
    return col;
}
static tui_node_t *field_node(tui_component_t *c) { return tui_node_count(c->node) ? tui_node_at(c->node, 0) : NULL; }

static tui_editor_t *field_new(void) {
    tui_editor_t *ed = tui_editor_new();
    ed->base.describe = field_describe;
    ed->base.focus_node = field_node;
    ed->base.node = field_describe(&ed->base);
    return ed;
}
static void field_free(tui_editor_t *ed) {
    tui_node_unref(ed->base.node);
    ed->base.node = NULL;
    tui_component_destroy(&ed->base);
}

static int64_t units(const char *s) {
    int64_t n = 0;
    for (; *s; s++)
        if (((unsigned char)*s & 0xC0) != 0x80) n += (unsigned char)*s >= 0xF0 ? 2 : 1;
    return n;
}
/* an edit as Tern sends it: UTF-16 offsets into the text it shows; `cursor` -1: behind the insertion */
static bool tern_edit(tui_editor_t *ed, int64_t from, int64_t to, const char *text, int64_t cursor) {
    char *now = tui_editor_get_text(ed);
    tui_event_t ev = {.type = TUI_EV_EDIT, .from = from, .to = to, .text = text, .text_len = strlen(text),
                      .cursor = cursor < 0 ? from + units(text) : cursor, .len = units(now)};
    free(now);
    return tui_editor_field_event(ed, &ev);
}
#define FIELD_IS(ed, want, at)                                                      \
    do {                                                                            \
        char *text_ = tui_editor_get_text(ed);                                      \
        CHECK_STR(text_, want);                                                     \
        CHECK(tui_editor_caret(ed) == (size_t)(at));                                \
        CHECK(json_get_int(tui_node_props(field_node(&(ed)->base)), "cursor", -1) >= 0); \
        free(text_);                                                                \
    } while (0)

static size_t field_hidden(void *ud, const char *text) { return *text == '!' ? 1 : 0; }
static char *g_field_sent;
static void field_submit(tui_editor_t *ed, const char *text, void *ud) {
    free(g_field_sent);
    g_field_sent = xstrdup(text);
}

static void test_editor_field(void) {
    tui_editor_t *ed = field_new();
    /* offsets are UTF-16: an emoji is two units, a combining mark one of its own */
    CHECK(tern_edit(ed, 0, 0, "a\xf0\x9f\x98\x80" "e\xcc\x81z", -1));
    FIELD_IS(ed, "a\xf0\x9f\x98\x80" "e\xcc\x81z", 9);
    CHECK(tern_edit(ed, 5, 6, "Z", -1));
    FIELD_IS(ed, "a\xf0\x9f\x98\x80" "e\xcc\x81Z", 9);
    CHECK(tern_edit(ed, 2, 2, "", 2)); /* half a surrogate pair rounds down */
    FIELD_IS(ed, "a\xf0\x9f\x98\x80" "e\xcc\x81Z", 1);
    CHECK(tern_edit(ed, 1, 5, "", -1));
    FIELD_IS(ed, "aZ", 1);
    /* an edit made on another text is refused, whatever it says */
    CHECK(!tui_editor_field_event(ed, &(tui_event_t){.type = TUI_EV_EDIT, .from = 0, .to = 1, .text = "", .len = 7}));
    FIELD_IS(ed, "aZ", 1);
    /* line breaks arrive as one, control characters not at all, the caret behind what is left */
    CHECK(tern_edit(ed, 1, 1, "1\r\n2\r3\x07\n", -1));
    FIELD_IS(ed, "a1\n2\n3\nZ", 7);
    CHECK(tern_edit(ed, 0, 8, "x\ny", 1)); /* a caret inside the insertion */
    FIELD_IS(ed, "x\ny", 1);
    tui_editor_field_event(ed, &(tui_event_t){.type = TUI_EV_UNDO});
    FIELD_IS(ed, "a1\n2\n3\nZ", 7);

    /* raw keys take whole characters, and select: what follows takes the selection's place */
    tui_editor_clear(ed);
    feed(ed, "say e\xcc\x81\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x9a\x80");
    feed(ed, "\x7f");
    FIELD_IS(ed, "say e\xcc\x81", 7);
    feed(ed, "\x7f");
    FIELD_IS(ed, "say ", 4);
    feed(ed, "it\x1b[1;2D\x1b[1;2D"); /* shift+left twice */
    FIELD_IS(ed, "say it", 4);
    feed(ed, "x");
    FIELD_IS(ed, "say x", 5);
    feed(ed, "\x1b[1;2H"); /* shift+home */
    feed(ed, "\x17");      /* a kill takes the selection, too */
    FIELD_IS(ed, "", 0);
    feed(ed, "\x19\x19");
    FIELD_IS(ed, "say xsay x", 10);
    feed(ed, "\x1b[1;2H\t"); /* Tab leaves a selection alone */
    FIELD_IS(ed, "say xsay x", 0);
    tui_editor_insert_atom(ed, "@1", "one", NULL);
    FIELD_IS(ed, "@1 ", 3);
    /* a selection does not come back with its text */
    tui_editor_clear(ed);
    feed(ed, "ab\x1b[1;2D");
    tui_editor_set_text(ed, "other");
    feed(ed, "\x1f");
    FIELD_IS(ed, "ab", 1);
    feed(ed, "-");
    FIELD_IS(ed, "a-b", 2);
    tui_editor_clear(ed);
    tui_editor_insert_atom(ed, "@1", "one", NULL);

    /* an atom moves, goes and comes back as one */
    CHECK(tern_edit(ed, 3, 3, "ab", -1));
    CHECK(tern_edit(ed, 5, 5, "", 1));
    FIELD_IS(ed, "@1 ab", 0); /* from the right: to its left edge */
    CHECK(tern_edit(ed, 0, 0, "", 1));
    FIELD_IS(ed, "@1 ab", 2);
    CHECK(tern_edit(ed, 1, 1, "z", -1)); /* nothing is typed into it */
    FIELD_IS(ed, "@1z ab", 3);
    CHECK(tern_edit(ed, 1, 4, "", -1)); /* deleting into it deletes all of it */
    FIELD_IS(ed, "ab", 0);
    tui_editor_field_event(ed, &(tui_event_t){.type = TUI_EV_UNDO});
    char *sent = tui_editor_get_expanded_text(ed);
    CHECK_STR(sent, "onez ab");
    free(sent);
    tui_editor_clear(ed);
    tui_editor_insert_atom(ed, "#1", "first", NULL);
    tui_editor_insert_atom(ed, "#12", "twelfth", NULL);
    tui_editor_atoms_t atoms = {0};
    char *text = tui_editor_get_text(ed);
    tui_editor_atoms(ed, text, &atoms);
    CHECK(atoms.n == 2 && atoms.v[0].to == 2 && atoms.v[1].from == 3 && atoms.v[1].to == 6 && !strcmp(atoms.v[1].atom->content, "twelfth"));
    vec_free(&atoms);
    free(text);

    /* a hidden sigil: the caret stays behind it, deleting into it takes all of it, replacing everything replaces it */
    tui_editor_clear(ed);
    ed->hidden_fn = field_hidden;
    feed(ed, "!ls\x1b[H");
    FIELD_IS(ed, "!ls", 1);
    CHECK(tern_edit(ed, 0, 0, "", 0));
    FIELD_IS(ed, "!ls", 1);
    feed(ed, "\x7f");
    FIELD_IS(ed, "ls", 0);
    ed->hidden_fn = NULL;

    /* a word typed is one step to undo, a caret move ends it */
    tui_editor_clear(ed);
    feed(ed, "on");
    CHECK(tern_edit(ed, 2, 2, "", 0));
    feed(ed, "ab");
    FIELD_IS(ed, "abon", 2);
    feed(ed, "\x1f");
    FIELD_IS(ed, "on", 0);
    feed(ed, "\x1f");
    FIELD_IS(ed, "", 0);

    /* a send carries its own text; the draft it overtook can be recalled, and the same text keeps its atoms */
    tui_editor_set_on_submit(ed, field_submit, NULL);
    feed(ed, "half");
    tui_editor_field_event(ed, &(tui_event_t){.type = TUI_EV_SEND, .text = "half done", .text_len = 9});
    CHECK_STR(g_field_sent, "half done");
    FIELD_IS(ed, "", 0);
    feed(ed, "\x1b[A\x1b[A");
    FIELD_IS(ed, "half", 4);
    tui_editor_clear(ed);
    tui_editor_insert_atom(ed, "@1", "one", NULL);
    tui_editor_field_event(ed, &(tui_event_t){.type = TUI_EV_SEND, .text = "@1 ", .text_len = 3});
    CHECK_STR(g_field_sent, "one");
    free(g_field_sent);
    g_field_sent = NULL;
    field_free(ed);
}

static void test_select(void) {
    tui_select_list_t *l = tui_select_list_new(3);
    tui_select_list_add(l, "apple", NULL, "fruit");
    tui_select_list_add(l, "banana", NULL, NULL);
    tui_select_list_add(l, "cherry", NULL, NULL);
    tui_select_list_add(l, "date", NULL, NULL);
    strvec_t out = {0};
    tui_component_render(&l->base, 50, &out);
    CHECK(out.n == 4); /* 3 items + scroll status */
    strvec_free(&out);
    tui_key_t k[4];
    size_t n = tui_keys_decode_all("an", 2, k, 4);
    for (size_t i = 0; i < n; i++) {
        tui_component_handle_key(&l->base, &k[i]);
        tui_key_free(&k[i]);
    }
    CHECK(tui_select_list_visible_count(l) == 1);
    CHECK_STR(tui_select_list_selected(l)->value, "banana");
    tui_select_list_set_filter(l, NULL); /* upstream setQuery retains the selected item */
    CHECK_STR(tui_select_list_selected(l)->value, "banana");
    tui_select_list_move(l, -1, true);
    CHECK_STR(tui_select_list_selected(l)->value, "apple");
    tui_select_list_move(l, -1, true); /* wraps */
    CHECK_STR(tui_select_list_selected(l)->value, "date");
    tui_component_destroy(&l->base);
    CHECK(tui_fuzzy_score("mdl", "model") > 0);
    CHECK(tui_fuzzy_score("xz", "model") < 0);
}

/* upstream fuzzy.ts ranking and SelectList layout (setup wizard / overlays) */
static void test_fuzzy_select(void) {
    const char *names[] = {"ChatGPT Plus/Pro (Codex Subscription) openai-codex", "Anthropic (Claude Pro/Max) anthropic",
                           "OpenRouter openrouter", "OpenCode Zen opencode-zen", "vLLM (Local OpenAI-compatible) vllm",
                           "Kimi Code kimi-code"};
    size_t idx[6];
    size_t n = tui_fuzzy_rank("open", names, 6, idx);
    CHECK(n == 4);
    CHECK(idx[0] == 2 && idx[1] == 3); /* whole-word prefix hits first, registry order kept on ties */
    CHECK(tui_fuzzy_rank("", names, 6, idx) == 6 && idx[5] == 5);
    char *norm = tui_fuzzy_normalize("parseHTTPResponse_v2");
    CHECK_STR(norm, "parse http response v2");
    free(norm);
    tui_fuzzy_query_t *q = tui_fuzzy_query_new("gpt4");
    CHECK(tui_fuzzy_query_match(q, "gpt-4o", NULL)); /* compact phrase across the dash */
    tui_fuzzy_query_free(q);

    /* glyph-scene list: cursor + label padded to the 32-col primary column, muted description */
    tui_select_list_t *l = tui_select_list_new(3);
    tui_select_list_add(l, "nerd", "1  Nerd Font", "a b");
    tui_select_list_add(l, "unicode", "2  Unicode", "c d");
    tui_select_list_set_selected(l, 1);
    strvec_t out = {0};
    tui_component_render(&l->base, 80, &out);
    CHECK(out.n == 2); /* no overflow: no search status row, no scrollbar */
    char *r0 = tui_strip_ansi(out.v[0]), *r1 = tui_strip_ansi(out.v[1]);
    CHECK(str_starts(r0, "  1 Nerd Font"));
    CHECK(strstr(r0, "a b") == r0 + 2 + 32); /* sanitized label, description at prefix + 32 */
    CHECK(str_starts(r1, "\xe2\x9d\xaf 2 Unicode"));
    free(r0);
    free(r1);
    strvec_free(&out);
    tui_component_destroy(&l->base);

    /* overflow: scrollbar column + "Type to search" */
    l = tui_select_list_new(2);
    for (int i = 0; i < 5; i++) {
        char v[8];
        snprintf(v, sizeof v, "item%d", i);
        tui_select_list_add(l, v, NULL, NULL);
    }
    tui_component_render(&l->base, 40, &out);
    CHECK(out.n == 3);
    char *bar = tui_strip_ansi(out.v[0]), *st = tui_strip_ansi(out.v[2]);
    CHECK(str_ends(bar, "\xe2\x96\x88")); /* thumb at the top */
    CHECK_STR(st, "  Type to search");
    free(bar);
    free(st);
    strvec_free(&out);
    tui_component_destroy(&l->base);
}

/* ---------- differential renderer ---------- */

static char *drain_fd(int fd) {
    sb_t b = SB_INIT;
    char buf[4096];
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0) sb_appendn(&b, buf, (size_t)r);
    return sb_detach(&b);
}

static void test_renderer(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, 40, 10);
    tui_t *t = tui_new(tm);
    tui_text_t *a = tui_text_new("line one", 0, 0);
    tui_text_t *b = tui_text_new("line two", 0, 0);
    tui_text_t *c = tui_text_new("line three", 0, 0);
    tui_container_add(tui_root(t), &a->base);
    tui_container_add(tui_root(t), &b->base);
    tui_container_add(tui_root(t), &c->base);
    tui_render_now(t);
    char *o1 = drain_fd(pfd[0]);
    CHECK(strstr(o1, "line one") && strstr(o1, "line two") && strstr(o1, "line three"));
    free(o1);

    /* no change: nothing but sync/cursor bookkeeping */
    tui_render_now(t);
    char *o0 = drain_fd(pfd[0]);
    CHECK(!strstr(o0, "line"));
    free(o0);

    /* one-line change: only that line is rewritten */
    tui_text_set(b, "line 2!");
    tui_render_now(t);
    char *o2 = drain_fd(pfd[0]);
    CHECK(strstr(o2, "line 2!") != NULL);
    CHECK(!strstr(o2, "line one") && !strstr(o2, "line three"));
    CHECK(str_count(o2, "\x1b[K") == 1 && !strstr(o2, "\x1b[2K")); /* written, then erased to EOL */
    CHECK(strstr(o2, "\x1b[1A") != NULL); /* moved up one row from the last line */
    CHECK(strlen(o2) < 80);
    free(o2);

    /* append */
    tui_text_t *d = tui_text_new("line four", 0, 0);
    tui_container_add(tui_root(t), &d->base);
    tui_render_now(t);
    char *o3 = drain_fd(pfd[0]);
    CHECK(strstr(o3, "line four") && !strstr(o3, "line three"));
    free(o3);
    CHECK(tui_prev_lines(t)->n == 4);

    /* shrink: trailing lines cleared */
    tui_container_remove(tui_root(t), &d->base);
    tui_component_destroy(&d->base);
    tui_render_now(t);
    char *o4 = drain_fd(pfd[0]);
    CHECK(strstr(o4, "\x1b[2K") != NULL && !strstr(o4, "line"));
    free(o4);
    CHECK(tui_prev_lines(t)->n == 3);

    /* scroll content past the viewport, then change a line in scrollback: committed history is
     * never repainted (omp), so no clear and nothing written */
    for (int i = 0; i < 12; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "extra %d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    tui_render_now(t);
    free(drain_fd(pfd[0]));
    int fulls = tui_full_redraw_count(t);
    tui_text_set(a, "changed first");
    tui_render_now(t);
    char *o5 = drain_fd(pfd[0]);
    CHECK(tui_full_redraw_count(t) == fulls);
    CHECK(!strstr(o5, "\x1b[3J") && !strstr(o5, "changed first"));
    free(o5);

    /* overlay composited over the bottom of the viewport */
    tui_select_list_t *sl = tui_select_list_new(3);
    tui_select_list_add(sl, "opt-a", NULL, NULL);
    tui_select_list_add(sl, "opt-b", NULL, NULL);
    tui_overlay_opts_t oo = {TUI_ANCHOR_BOTTOM, 20, 0, 0, 0};
    tui_overlay_show(t, &sl->base, &oo);
    tui_render_now(t);
    char *o6 = drain_fd(pfd[0]);
    CHECK(strstr(o6, "opt-a") && strstr(o6, "opt-b"));
    free(o6);
    const strvec_t *pl = tui_prev_lines(t);
    char *last = tui_strip_ansi(pl->v[pl->n - 1]);
    CHECK(strstr(last, "opt-b") != NULL);
    CHECK(tui_visible_width(last) <= 40);
    free(last);
    CHECK(tui_focus(t) == &sl->base);
    tui_overlay_hide(t, &sl->base);
    CHECK(tui_focus(t) == NULL);
    tui_render_now(t);
    free(drain_fd(pfd[0]));
    tui_component_destroy(&sl->base);

    /* cursor marker positions the hardware cursor */
    tui_editor_t *ed = tui_editor_new();
    tui_container_add(tui_root(t), &ed->base);
    tui_set_focus(t, &ed->base);
    feed(ed, "abc");
    tui_render_now(t);
    char *o7 = drain_fd(pfd[0]);
    CHECK(strstr(o7, "\x1b[4G") != NULL); /* column after "abc" */
    CHECK(!strstr(o7, "\x1b_pi:c"));
    free(o7);

    /* a size change a frame sees by itself, in the TUI's default `preserve` mode: the screen is repainted
     * from its top row, scrollback is kept */
    tui_term_set_size(tm, 30, 10);
    tui_render_now(t);
    CHECK(tui_full_redraw_count(t) == fulls);
    char *o8 = drain_fd(pfd[0]);
    CHECK(strstr(o8, "\x1b[1;1H") && !strstr(o8, "\x1b[3J"));
    free(o8);

    /* an explicit full request clears screen + scrollback */
    tui_request_full_render(t);
    tui_render_now(t);
    CHECK(tui_full_redraw_count(t) == fulls + 1);
    char *o9 = drain_fd(pfd[0]);
    CHECK(strstr(o9, "\x1b[H\x1b[2J\x1b[3J") != NULL); /* ED2 before ED3 (tmux archives an ED2'd screen) */
    free(o9);

    /* posted callbacks + timers via run_once */
    tui_free(t);
    close(pfd[0]);
}

/* ---------- renderer vs a tiny VT emulator ---------- */

/* Enough of a terminal to replay the renderer's output: printable ASCII (other characters become
 * '?'), CR/LF with scrolling into a scrollback, CUU/CUD/CUF/CUB/CHA/CUP, ED, EL; SGR, private
 * modes, OSC and APC strings are ignored. DECAWM is treated as off (the renderer disables it). */
#define VT_COLS 40
#define VT_ROWS 10
typedef struct {
    char screen[VT_ROWS][VT_COLS + 1];
    int cx, cy;
    strvec_t scrollback;
} vt_t;

static void vt_init(vt_t *v) {
    memset(v, 0, sizeof *v);
    for (int r = 0; r < VT_ROWS; r++) memset(v->screen[r], ' ', VT_COLS);
}

static char *vt_row(const char *row) {
    char *s = xstrdup(row);
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') s[--n] = 0;
    return s;
}

static void vt_lf(vt_t *v) {
    if (v->cy < VT_ROWS - 1) {
        v->cy++;
        return;
    }
    char *top = vt_row(v->screen[0]);
    strvec_push(&v->scrollback, top);
    free(top);
    memmove(v->screen[0], v->screen[1], sizeof v->screen[0] * (VT_ROWS - 1));
    memset(v->screen[VT_ROWS - 1], ' ', VT_COLS);
}

static void vt_feed(vt_t *v, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        if (*p == '\r') v->cx = 0, p++;
        else if (*p == '\n') vt_lf(v), p++;
        else if (*p == 0x1b && (p[1] == ']' || p[1] == '_')) { /* OSC / APC: to BEL or ST */
            p += 2;
            while (*p && *p != 0x07 && !(*p == 0x1b && p[1] == '\\')) p++;
            p += *p == 0x07 ? 1 : *p ? 2 : 0;
        } else if (*p == 0x1b && p[1] == '[') {
            p += 2;
            bool priv = *p == '?';
            if (priv) p++;
            int a[4] = {0, 0, 0, 0}, na = 0;
            while ((*p >= '0' && *p <= '9') || *p == ';') {
                if (*p == ';') na = MIN(na + 1, 3);
                else a[na] = a[na] * 10 + (*p - '0');
                p++;
            }
            char f = (char)*p;
            if (*p) p++;
            if (priv) continue;
            int n1 = a[0] ? a[0] : 1;
            switch (f) {
            case 'A': v->cy = MAX(0, v->cy - n1); break;
            case 'B': v->cy = MIN(VT_ROWS - 1, v->cy + n1); break;
            case 'C': v->cx = MIN(VT_COLS - 1, v->cx + n1); break;
            case 'D': v->cx = MAX(0, v->cx - n1); break;
            case 'G': v->cx = MIN(VT_COLS - 1, n1 - 1); break;
            case 'H': v->cy = MIN(VT_ROWS - 1, n1 - 1), v->cx = MIN(VT_COLS - 1, (a[1] ? a[1] : 1) - 1); break;
            case 'J':
                if (a[0] == 3) strvec_free(&v->scrollback);
                else if (a[0] == 2) for (int r = 0; r < VT_ROWS; r++) memset(v->screen[r], ' ', VT_COLS);
                else {
                    memset(v->screen[v->cy] + v->cx, ' ', VT_COLS - v->cx);
                    for (int r = v->cy + 1; r < VT_ROWS; r++) memset(v->screen[r], ' ', VT_COLS);
                }
                break;
            case 'K':
                if (a[0] == 2) memset(v->screen[v->cy], ' ', VT_COLS);
                else memset(v->screen[v->cy] + v->cx, ' ', VT_COLS - v->cx);
                break;
            default: break;
            }
        } else if (*p == 0x1b) p += p[1] ? 2 : 1;
        else {
            char c = (char)*p;
            if (*p >= 0x80) { /* one UTF-8 sequence -> '?' */
                c = '?';
                p++;
                while ((*p & 0xc0) == 0x80) p++;
            } else p++;
            if (c < 0x20) continue;
            v->screen[v->cy][v->cx] = c;
            if (v->cx < VT_COLS - 1) v->cx++;
        }
    }
}

/* the emulated screen shows the frame's last VT_ROWS rows (or the whole frame from row 0) */
static bool vt_shows_tail(vt_t *v, tui_t *t) {
    const strvec_t *f = tui_prev_lines(t);
    int top = MAX(0, (int)f->n - VT_ROWS);
    bool ok = true;
    for (int r = 0; r < VT_ROWS; r++) {
        char *want = (size_t)(top + r) < f->n ? tui_strip_ansi(f->v[top + r]) : xstrdup("");
        char *got = vt_row(v->screen[r]);
        if (strcmp(want, got)) {
            fprintf(stderr, "screen row %d: want \"%s\" got \"%s\"\n", r, want, got);
            ok = false;
        }
        free(want);
        free(got);
    }
    return ok;
}

static void vt_render(vt_t *v, tui_t *t, int fd) {
    tui_render_now(t);
    char *o = drain_fd(fd);
    vt_feed(v, o);
    free(o);
}

/* a block that may still change while `active`: its rows stay out of scrollback */
typedef struct {
    tui_component_t base;
    int n;
    bool active;
} held_t;

static void held_render(tui_component_t *c, int width, strvec_t *out) {
    held_t *h = (held_t *)c;
    if (h->active) tui_hold_history(c->tui, out->n);
    for (int i = 0; i < h->n; i++) strvec_push_own(out, xasprintf("held %d", i));
}

static const tui_component_vt HELD_VT = {"held", held_render, NULL, NULL, NULL};

static void dock_mark_render(tui_component_t *c, int width, strvec_t *out) { tui_mark_dock(c->tui, out->n); }
static void prompt_mark_render(tui_component_t *c, int width, strvec_t *out) { tui_mark_prompt(c->tui, out->n); }
static const tui_component_vt PROMPTMARK_VT = {"promptmark", prompt_mark_render, NULL, NULL, NULL};
static const tui_component_vt DOCKMARK_VT = {"dockmark", dock_mark_render, NULL, NULL, NULL};

/* a transcript block marked like the chat's (tui_mark_block): its rows, held from `hold` on while it streams (-1:
 * settled) */
typedef struct {
    tui_component_t base;
    strvec_t rows;
    int hold;
} lblock_t;

static void lblock_render(tui_component_t *c, int width, strvec_t *out) {
    lblock_t *b = (lblock_t *)c;
    tui_mark_block(c->tui, out->n, c);
    if (b->hold >= 0) tui_hold_history(c->tui, out->n + (size_t)b->hold);
    for (size_t i = 0; i < b->rows.n; i++) strvec_push(out, b->rows.v[i]);
}

static void lblock_destroy(tui_component_t *c) {
    strvec_free(&((lblock_t *)c)->rows);
    free(c);
}

static const tui_component_vt LBLOCK_VT = {"lblock", lblock_render, NULL, NULL, lblock_destroy};

static lblock_t *lblock_add(tui_t *t, const char *prefix, int n, int hold) {
    lblock_t *b = xcalloc(1, sizeof *b);
    tui_component_init(&b->base, &LBLOCK_VT);
    for (int i = 0; i < n; i++) strvec_push_own(&b->rows, xasprintf("%s%d", prefix, i));
    b->hold = hold;
    tui_container_add(tui_root(t), &b->base);
    return b;
}

static void lblock_set(lblock_t *b, const char *prefix, int n) {
    strvec_free(&b->rows);
    for (int i = 0; i < n; i++) strvec_push_own(&b->rows, xasprintf("%s%d", prefix, i));
}

/* the non-blank rows the terminal holds: scrollback, then the screen */
static void vt_collect(vt_t *v, strvec_t *out) {
    for (size_t i = 0; i < v->scrollback.n; i++)
        if (*v->scrollback.v[i]) strvec_push(out, v->scrollback.v[i]);
    for (int r = 0; r < VT_ROWS; r++) {
        char *s = vt_row(v->screen[r]);
        if (*s) strvec_push(out, s);
        free(s);
    }
}

static bool vt_holds(vt_t *v, const char *const *want, size_t n) {
    strvec_t got = {0};
    vt_collect(v, &got);
    bool ok = got.n == n;
    for (size_t i = 0; ok && i < n; i++) ok = str_eq(got.v[i], want[i]);
    if (!ok)
        for (size_t i = 0; i < MAX(got.n, n); i++)
            fprintf(stderr, "  terminal %-8s want %s\n", i < got.n ? got.v[i] : "-", i < n ? want[i] : "-");
    strvec_free(&got);
    return ok;
}

static tui_t *ledger_tui(int fd, vt_t *v) {
    tui_term_t *tm = tui_term_new(-1, fd);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    vt_init(v);
    return t;
}

static void ledger_dock(tui_t *t) {
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    tui_container_add(tui_root(t), &tui_text_new("composer", 0, 0)->base);
}

/* rows in scrollback are kept by block (omp's history ledger): a block wholly in scrollback that shrinks while the
 * streaming reply below re-lays out its rows clipped above the screen (a table whose columns widen) leaves scrollback
 * as it is, and every row of the reply still reaches the terminal once; a block whose rows in scrollback change after
 * all replays the history */
static void test_renderer_ledger(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    vt_t v;
    tui_t *t = ledger_tui(pfd[1], &v);
    lblock_t *a = lblock_add(t, "a", 6, -1);
    lblock_add(t, "b", 3, -1);
    lblock_t *reply = lblock_add(t, "c", 14, 0);
    ledger_dock(t);
    vt_render(&v, t, pfd[0]);
    lblock_set(a, "a", 3);
    lblock_set(reply, "v", 16);
    reply->hold = -1;
    vt_render(&v, t, pfd[0]);
    static const char *const want[] = {"a0", "a1", "a2", "a3", "a4", "a5", "b0", "b1", "b2", "v0", "v1", "v2", "v3", "v4",
                                       "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "composer"};
    CHECK(vt_holds(&v, want, ARRAY_LEN(want)));
    CHECK(tui_full_redraw_count(t) == 0);
    tui_free(t);
    strvec_free(&v.scrollback);

    t = ledger_tui(pfd[1], &v);
    lblock_add(t, "a", 6, -1);
    reply = lblock_add(t, "c", 20, 12); /* its first 12 rows are finished blocks: they stream into scrollback */
    ledger_dock(t);
    vt_render(&v, t, pfd[0]);
    free(reply->rows.v[1]);
    reply->rows.v[1] = xstrdup("x1");
    reply->hold = -1;
    vt_render(&v, t, pfd[0]);
    CHECK(tui_full_redraw_count(t) == 1);
    static const char *const replayed[] = {"a0",  "a1",  "a2",  "a3",  "a4",  "a5",  "c0",  "x1",  "c2",
                                           "c3",  "c4",  "c5",  "c6",  "c7",  "c8",  "c9",  "c10", "c11",
                                           "c12", "c13", "c14", "c15", "c16", "c17", "c18", "c19", "composer"};
    CHECK(vt_holds(&v, replayed, ARRAY_LEN(replayed)));
    tui_free(t);
    strvec_free(&v.scrollback);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    close(pfd[1]);
}

/* a component that describes itself is drawn by its painter, keeps its node while the kind stays, and may go back to rows */
typedef struct {
    tui_component_t base;
    const char *text, *kind; /* text NULL: rows */
    uint64_t seq;
    int calls;
} selfdesc_t;

static void selfdesc_render(tui_component_t *c, int width, strvec_t *out) { strvec_push(out, "as rows"); }
static uint64_t selfdesc_version(tui_component_t *c, int width) { return ((selfdesc_t *)c)->seq; }
static tui_node_t *selfdesc_describe(tui_component_t *c) {
    selfdesc_t *s = (selfdesc_t *)c;
    s->calls++;
    if (!s->text) return NULL;
    tui_node_t *n = tui_node_new(s->kind);
    if (strcmp(s->kind, "col") == 0) {
        tui_node_t *line = tui_node_new("text");
        tui_node_set_str(line, "text", s->text);
        tui_node_add(n, line);
    } else {
        tui_node_set_str(n, "text", s->text);
    }
    return n;
}

static bool drew(tui_t *t, const char *want) {
    tui_render_now(t);
    const strvec_t *l = tui_prev_lines(t);
    for (size_t i = 0; i < l->n; i++)
        if (strstr(l->v[i], want)) return true;
    return false;
}

static void test_describe(void) {
    static const tui_component_vt VT = {"selfdesc", selfdesc_render, NULL, NULL, NULL};
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    vt_t v;
    tui_t *t = ledger_tui(pfd[1], &v);
    selfdesc_t *s = xcalloc(1, sizeof *s);
    tui_component_init(&s->base, &VT);
    s->base.version = selfdesc_version;
    s->base.describe = selfdesc_describe;
    s->text = "first";
    s->kind = "text";
    s->seq = 1;
    tui_container_add(tui_root(t), &s->base);
    CHECK(drew(t, "first"));
    const tui_node_t *node = s->base.node;
    int calls = s->calls;
    CHECK(drew(t, "first") && s->calls == calls); /* its number holds */
    s->text = "second", s->seq = 2;
    CHECK(drew(t, "second") && s->base.node == node);
    s->kind = "col", s->seq = 3;
    CHECK(drew(t, "second") && s->base.node != node && strcmp(tui_node_kind(s->base.node), "col") == 0);
    s->text = NULL, s->seq = 4;
    CHECK(drew(t, "as rows") && tui_node_canvas_of(s->base.node));
    s->text = "third", s->seq = 5;
    CHECK(drew(t, "third"));
    s->base.hidden = true;
    CHECK(!drew(t, "third"));
    s->base.hidden = false;
    CHECK(drew(t, "third"));
    /* inside a component that draws it as part of its own rows, and without a TUI at all */
    strvec_t rows = {0};
    tui_component_render(&s->base, 20, &rows);
    s->base.tui = NULL;
    tui_component_render(&s->base, 20, &rows);
    s->base.tui = t;
    CHECK(rows.n == 2 && strstr(rows.v[0], "third") && strcmp(rows.v[0], rows.v[1]) == 0);
    strvec_free(&rows);
    tui_free(t);
    strvec_free(&v.scrollback);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    close(pfd[1]);
}

static bool g_flow_held;
static void flow_lay(tui_container_t *c, tui_component_t *child, const strvec_t *rows, strvec_t *out) {
    if (!child) return;
    if (g_flow_held) tui_hold_history(c->base.tui ? c->base.tui : child->tui, 0);
    for (size_t i = 0; i < rows->n; i++) strvec_push(out, rows->v[i]);
}

/* a final block of the transcript keeps its rows only; it is described again for another width, another theme or a new version,
 * and one that may still change keeps its description */
static void test_describe_final(void) {
    static const tui_component_vt VT = {"selfdesc", selfdesc_render, NULL, NULL, NULL};
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    vt_t v;
    tui_t *t = ledger_tui(pfd[1], &v);
    tui_container_t *flow = tui_container_new();
    selfdesc_t *s = xcalloc(1, sizeof *s);
    tui_component_init(&s->base, &VT);
    s->base.version = selfdesc_version;
    s->base.describe = selfdesc_describe;
    s->text = "one two three four", s->kind = "col", s->seq = 1;
    tui_attach(t, &s->base);
    tui_container_add(flow, &s->base);
    tui_container_add(tui_root(t), &flow->base);
    tui_set_transcript(t, flow, flow_lay);
    g_flow_held = true;
    CHECK(drew(t, "one two three four") && tui_node_count(s->base.node) == 1); /* it may still change */
    g_flow_held = false;
    CHECK(drew(t, "one two three four") && tui_node_count(s->base.node) == 0 && s->calls == 1);
    CHECK(drew(t, "one two three four") && s->calls == 1);
    tui_term_set_size(tui_term(t), 12, VT_ROWS);
    CHECK(drew(t, "three four") && !drew(t, "two three") && s->calls == 2 && tui_node_count(s->base.node) == 0);
    tui_component_invalidate(&tui_root(t)->base);
    tui_theme_set(tui_theme_builtin("light", TUI_COLOR_TRUECOLOR));
    CHECK(drew(t, "three four"));
    tui_theme_set(tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR));
    int calls = s->calls;
    s->text = "changed", s->seq++;
    CHECK(drew(t, "changed") && !drew(t, "three four") && s->calls == calls + 1);
    tui_free(t);
    strvec_free(&v.scrollback);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    close(pfd[1]);
}

/* A seeded model session (streaming replies whose held rows re-lay out and settle, settled blocks above changing
 * height or rows, the dock growing and shrinking and held or not): whatever changes, every row of the last frame that
 * scrollback did not already hold in an older form reaches the terminal exactly once. */
static unsigned ledger_seed;
static int ledger_rand(int n) {
    ledger_seed = ledger_seed * 1103515245u + 12345u;
    return (int)((ledger_seed >> 8) % (unsigned)n);
}
static bool ledger_dock_held = true;
static bool ledger_held(void *ud) { return ledger_dock_held; }

static bool ledger_model_run(unsigned seed, int fd, int rfd) {
    enum { BLOCKS = 30 };
    ledger_seed = seed;
    ledger_dock_held = true;
    vt_t v;
    tui_t *t = ledger_tui(fd, &v);
    tui_set_dock_hold(t, ledger_held, NULL);
    lblock_t *blk[BLOCKS];
    for (int i = 0; i < BLOCKS; i++) blk[i] = lblock_add(t, "", 0, -1);
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    lblock_t *dock = lblock_add(t, "", 0, -1);
    strvec_push(&dock->rows, "composer");
    int id = 0, cur = 0;
    blk[0]->hold = 0;
    for (int step = 0; step < 80; step++) {
        lblock_t *live = blk[cur], *b;
        int op = ledger_rand(10), n;
        switch (op) {
        case 0: case 1: case 2: /* the reply streams rows */
            for (n = 1 + ledger_rand(4); n > 0; n--) strvec_push_own(&live->rows, xasprintf("r%d", id++));
            break;
        case 3: /* its held rows re-lay out */
            n = MAX(0, (int)live->rows.n - live->hold + ledger_rand(5) - 2);
            while ((int)live->rows.n > live->hold) free(live->rows.v[--live->rows.n]);
            for (; n > 0; n--) strvec_push_own(&live->rows, xasprintf("r%d", id++));
            break;
        case 4: /* a finished block: the stable head grows */
            live->hold = MAX(live->hold, ledger_rand((int)live->rows.n + 1));
            break;
        case 5: /* it settles, the next reply starts */
            if (cur + 1 < BLOCKS) live->hold = -1, blk[++cur]->hold = 0;
            break;
        case 6: /* the dock changes height */
            strvec_free(&dock->rows);
            for (n = ledger_rand(4); n > 0; n--) strvec_push_own(&dock->rows, xasprintf("d%d", id++));
            strvec_push(&dock->rows, "composer");
            break;
        case 7: /* a settled block above changes height (x rows never reach scrollback when committed meanwhile) */
            if (!cur) break;
            b = blk[ledger_rand(cur)];
            n = b->rows.n ? ledger_rand((int)b->rows.n) : 0;
            if (b->rows.n && ledger_rand(2)) {
                free(b->rows.v[n]);
                memmove(b->rows.v + n, b->rows.v + n + 1, (b->rows.n - n - 1) * sizeof *b->rows.v);
                b->rows.n--;
            } else {
                strvec_push_own(&b->rows, xasprintf("x%d", id++));
                char *x = b->rows.v[b->rows.n - 1];
                memmove(b->rows.v + n + 1, b->rows.v + n, (b->rows.n - n - 1) * sizeof *b->rows.v);
                b->rows.v[n] = x;
            }
            break;
        case 8: ledger_dock_held = !ledger_dock_held; break;
        default: /* a stable head that was not after all */
            if (live->hold > 0) {
                n = ledger_rand(live->hold);
                free(live->rows.v[n]);
                live->rows.v[n] = xasprintf("x%d", id++);
            }
        }
        live->hold = MIN(live->hold, (int)live->rows.n);
        vt_render(&v, t, rfd);
    }
    blk[cur]->hold = -1;
    vt_render(&v, t, rfd);
    strvec_t got = {0};
    vt_collect(&v, &got);
    bool ok = true;
    const strvec_t *f = tui_prev_lines(t);
    for (size_t i = 0; i < f->n && ok; i++) {
        char *s = tui_strip_ansi(f->v[i]);
        int seen = 0;
        for (size_t j = 0; j < got.n; j++) seen += str_eq(got.v[j], s);
        ok = !*s || *s == 'x' || str_eq(s, "composer") || seen == 1;
        if (!ok) fprintf(stderr, "seed %u: row %s on the terminal %d times\n", seed, s, seen);
        free(s);
    }
    strvec_free(&got);
    tui_free(t);
    strvec_free(&v.scrollback);
    return ok;
}

static void test_renderer_ledger_model(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    int bad = 0;
    for (unsigned seed = 1; seed <= 300; seed++) bad += !ledger_model_run(seed, pfd[1], pfd[0]);
    CHECK(bad == 0);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    close(pfd[1]);
}

/* a compaction's replay keeps a dock that reached the screen bottom there, blank rows above it; a plain display reset
 * starts a fresh viewport (omp c1b4efa086) */
static void test_renderer_keep_dock(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    vt_t v;
    vt_init(&v);
    tui_text_t *rows[15];
    for (int i = 0; i < 15; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        rows[i] = tui_text_new(buf, 0, 0);
        tui_container_add(tui_root(t), &rows[i]->base);
    }
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    tui_container_add(tui_root(t), &tui_text_new("dock", 0, 0)->base);
    vt_render(&v, t, pfd[0]);
    for (int i = 3; i < 15; i++) rows[i]->base.hidden = true;
    tui_request_replay_keep_dock(t);
    vt_render(&v, t, pfd[0]);
    char *last = vt_row(v.screen[VT_ROWS - 1]), *mid = vt_row(v.screen[4]), *top = vt_row(v.screen[0]);
    CHECK(str_eq(last, "dock") && str_eq(mid, "") && str_eq(top, "row 0"));
    free(last), free(mid), free(top);
    rows[3]->base.hidden = false; /* growing content fills the gap; the dock stays put */
    vt_render(&v, t, pfd[0]);
    last = vt_row(v.screen[VT_ROWS - 1]);
    char *r3 = vt_row(v.screen[3]);
    CHECK(str_eq(last, "dock") && str_eq(r3, "row 3"));
    free(last), free(r3);
    /* a viewport at the bottom whose content shrinks keeps the dock there with blank rows: no scrolled-off row is
     * pulled back on screen, so none reaches scrollback twice */
    for (int i = 3; i < 15; i++) rows[i]->base.hidden = false;
    vt_render(&v, t, pfd[0]);
    size_t sb = v.scrollback.n;
    for (int i = 10; i < 15; i++) rows[i]->base.hidden = true;
    vt_render(&v, t, pfd[0]);
    last = vt_row(v.screen[VT_ROWS - 1]);
    CHECK(str_eq(last, "dock"));
    free(last);
    for (int i = 10; i < 15; i++) rows[i]->base.hidden = false;
    vt_render(&v, t, pfd[0]);
    for (size_t i = 1; i < v.scrollback.n; i++) CHECK(!str_eq(v.scrollback.v[i], v.scrollback.v[i - 1]) || !*v.scrollback.v[i]);
    CHECK(v.scrollback.n >= sb);
    for (int i = 3; i < 15; i++) rows[i]->base.hidden = true;
    tui_request_full_render(t); /* a display reset: fresh viewport */
    vt_render(&v, t, pfd[0]);
    char *r4 = vt_row(v.screen[3]);
    CHECK(str_eq(r4, "dock"));
    free(r4);
    tui_free(t);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    strvec_free(&v.scrollback);
}

/* a dismissed dock panel (tui_release_dock): the frame that would hold its rows blank over a dock at the bottom replays
 * instead, the dock moving up against the transcript, also when that frame already owes a dock-keeping replay; inside a
 * multiplexer the dock stays held (omp 2e2cb6c3c8, 729203c56b) */
static void test_renderer_release_dock(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    vt_t v;
    vt_init(&v);
    for (int i = 0; i < 6; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    tui_text_t *panel = tui_text_new("panel 0\npanel 1\npanel 2", 0, 0);
    tui_container_add(tui_root(t), &panel->base);
    tui_container_add(tui_root(t), &tui_text_new("dock", 0, 0)->base);
    bool mux = tui_inside_multiplexer();
    for (int pass = 0; pass < 2; pass++) {
        panel->base.hidden = false;
        vt_render(&v, t, pfd[0]);
        vt_render(&v, t, pfd[0]);
        char *last = vt_row(v.screen[VT_ROWS - 1]);
        CHECK(str_eq(last, "dock"));
        free(last);
        panel->base.hidden = true;
        if (pass == 1) tui_request_replay_keep_dock(t); /* a replay already owed (a compaction) */
        tui_release_dock(t);
        vt_render(&v, t, pfd[0]);
        char *r6 = vt_row(v.screen[6]);
        last = vt_row(v.screen[VT_ROWS - 1]);
        CHECK(mux ? str_eq(last, "dock") : str_eq(r6, "dock") && str_eq(last, ""));
        free(r6), free(last);
    }
    tui_free(t);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    strvec_free(&v.scrollback);
}

static bool g_dock_held = true;
static bool dock_held_fn(void *ud) { return g_dock_held; }

/* a dock the app stops holding (tui_set_dock_hold) rises under the transcript, the rows it left blank below it; growing
 * back takes those rows first, the transcript does not scroll (omp d9940e8351) */
static void test_renderer_hold_dock(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    tui_set_dock_hold(t, dock_held_fn, NULL);
    vt_t v;
    vt_init(&v);
    for (int i = 0; i < 12; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "a%d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    tui_text_t *panel = tui_text_new("p0\np1\np2", 0, 0);
    tui_container_add(tui_root(t), &panel->base);
    tui_container_add(tui_root(t), &tui_text_new("dock", 0, 0)->base);
    g_dock_held = true;
    vt_render(&v, t, pfd[0]);
    char *r = vt_row(v.screen[VT_ROWS - 4]);
    CHECK(str_eq(r, "p0"));
    free(r);
    panel->base.hidden = true; /* held (a turn runs): the panel's rows stay blank over the dock */
    vt_render(&v, t, pfd[0]);
    char *a = vt_row(v.screen[VT_ROWS - 5]), *gap = vt_row(v.screen[VT_ROWS - 4]), *last = vt_row(v.screen[VT_ROWS - 1]);
    CHECK(str_eq(a, "a11") && str_eq(gap, "") && str_eq(last, "dock"));
    free(a), free(gap), free(last);
    g_dock_held = false; /* released: the dock rises under the transcript */
    tui_request_render(t);
    vt_render(&v, t, pfd[0]);
    size_t sb = v.scrollback.n;
    a = vt_row(v.screen[VT_ROWS - 5]), gap = vt_row(v.screen[VT_ROWS - 4]), last = vt_row(v.screen[VT_ROWS - 1]);
    CHECK(str_eq(a, "a11") && str_eq(gap, "dock") && str_eq(last, ""));
    free(a), free(gap), free(last);
    tui_text_set(panel, "p0\np1"); /* growing back takes those rows first */
    panel->base.hidden = false;
    vt_render(&v, t, pfd[0]);
    a = vt_row(v.screen[VT_ROWS - 5]), gap = vt_row(v.screen[VT_ROWS - 2]), last = vt_row(v.screen[VT_ROWS - 1]);
    CHECK(str_eq(a, "a11") && str_eq(gap, "dock") && str_eq(last, "") && v.scrollback.n == sb);
    free(a), free(gap), free(last);
    g_dock_held = true; /* held again: the dock keeps the rows it spans now */
    panel->base.hidden = true;
    vt_render(&v, t, pfd[0]);
    gap = vt_row(v.screen[VT_ROWS - 2]);
    CHECK(str_eq(gap, "dock"));
    free(gap);
    tui_free(t);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    strvec_free(&v.scrollback);
}

/* tui.screen: fullscreen: the alternate screen, the dock on the bottom rows, the transcript in a window over them with a
 * scrollbar; PgUp scrolls a page (the window less one row), the end follows the tail again */
static void test_renderer_fullscreen(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    vt_t v;
    vt_init(&v);
    for (int i = 0; i < 25; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        if (i == 5) {
            tui_component_t *pm = xcalloc(1, sizeof *pm);
            tui_component_init(pm, &PROMPTMARK_VT);
            tui_container_add(tui_root(t), pm);
        }
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    tui_component_t *mark = xcalloc(1, sizeof *mark);
    tui_component_init(mark, &DOCKMARK_VT);
    tui_container_add(tui_root(t), mark);
    tui_container_add(tui_root(t), &tui_text_new("dock", 0, 0)->base);
    tui_set_fullscreen(t, true, true, true);
    tui_render_now(t);
    char *o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049h") != NULL);
    vt_feed(&v, o);
    free(o);
    char *last = vt_row(v.screen[VT_ROWS - 1]), *above = vt_row(v.screen[VT_ROWS - 2]);
    CHECK(str_eq(last, "dock") && str_starts(above, "row 24") && str_ends(above, "\xe2\x94\x83") == false);
    free(last), free(above);
    CHECK(v.scrollback.n == 0);
    /* an unchanged frame writes nothing: an idle fullscreen window raises no tmux activity alert (omp 9acd00ae41) */
    tui_request_render(t);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(o == NULL || !*o);
    free(o);
    CHECK(tui_fullscreen_scroll(t, TUI_FS_PAGE, -1));
    vt_render(&v, t, pfd[0]);
    char *top = vt_row(v.screen[0]);
    CHECK(str_starts(top, "row 8")); /* tail top 16, a page of 9 rows less one */
    free(top);
    CHECK(tui_fullscreen_scroll(t, TUI_FS_END, 0));
    vt_render(&v, t, pfd[0]);
    top = vt_row(v.screen[0]);
    CHECK(str_starts(top, "row 16"));
    free(top);
    CHECK(tui_fullscreen_scroll(t, TUI_FS_PROMPT, -1)); /* the previous user prompt */
    vt_render(&v, t, pfd[0]);
    top = vt_row(v.screen[0]);
    CHECK(str_starts(top, "row 5"));
    free(top);
    tui_set_fullscreen(t, false, true, true);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049l") != NULL);
    free(o);
    CHECK(!tui_fullscreen_scroll(t, TUI_FS_PAGE, -1));
    tui_free(t);
    free(drain_fd(pfd[0]));
    close(pfd[0]);
    strvec_free(&v.scrollback);
}

static void test_renderer_viewport(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    vt_t v;
    vt_init(&v);
    tui_text_t *rows[25];
    for (int i = 0; i < 25; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        rows[i] = tui_text_new(buf, 0, 0);
        tui_container_add(tui_root(t), &rows[i]->base);
    }
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 15 && str_eq(v.scrollback.v[14], "row 14"));

    /* an animation above the viewport (same height): nothing is written, no clear */
    tui_text_set(rows[3], "ROW 3!");
    tui_render_now(t);
    char *o = drain_fd(pfd[0]);
    CHECK(!strstr(o, "ROW") && !strstr(o, "row") && !strstr(o, "\x1b[3J"));
    vt_feed(&v, o);
    free(o);
    CHECK(vt_shows_tail(&v, t));

    /* a block above the viewport grows by one row: the rows on screen do not move */
    tui_text_set(rows[5], "row 5\nrow 5b");
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(!strstr(o, "row"));
    vt_feed(&v, o);
    free(o);
    CHECK(vt_shows_tail(&v, t));

    /* ...shrinks again while three rows stream in at the bottom: those scroll the screen and the
     * rows they push into scrollback continue it without a gap or duplicate */
    tui_text_set(rows[5], "row 5");
    for (int i = 0; i < 3; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "tail %d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 18 && str_eq(v.scrollback.v[17], "row 17"));

    /* a change above plus one on screen: the visible row is rewritten in place */
    tui_text_set(rows[2], "two");
    tui_text_set(rows[22], "row 22 edited");
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));

    /* a tall block on screen collapses below the screen top: content is pulled back onto it */
    for (int i = 12; i < 25; i++) tui_text_set(rows[i], "");
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(tui_full_redraw_count(t) == 0);

    /* a few rows at the bottom of a scrolled frame go away (an autocomplete list closes): the frame's
     * tail moves back down to the last screen row instead of floating above blank rows */
    tui_text_t *popup = tui_text_new("p1\np2\np3\np4", 0, 0);
    for (int i = 12; i < 25; i++) tui_text_set(rows[i], "x");
    tui_container_add(tui_root(t), &popup->base);
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    tui_container_remove(tui_root(t), &popup->base);
    tui_component_destroy(&popup->base);
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(tui_full_redraw_count(t) == 0);
    tui_free(t);
    strvec_free(&v.scrollback);

    /* held rows (an unsettled block) never reach scrollback; the screen shows the frame's tail and
     * the block enters scrollback whole once it settles */
    tm = tui_term_new(-1, pfd[1]);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    t = tui_new(tm);
    vt_init(&v);
    for (int i = 0; i < 5; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    held_t *hb = xcalloc(1, sizeof *hb);
    tui_component_init(&hb->base, &HELD_VT);
    hb->n = 20;
    hb->active = true;
    tui_container_add(tui_root(t), &hb->base);
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 5 && str_eq(v.scrollback.v[4], "row 4"));
    hb->n = 23;
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 5);
    hb->active = false;
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 18 && str_eq(v.scrollback.v[5], "held 0") && str_eq(v.scrollback.v[17], "held 12"));
    hb->n = 25; /* settled rows scroll out as usual */
    vt_render(&v, t, pfd[0]);
    CHECK(vt_shows_tail(&v, t));
    CHECK(v.scrollback.n == 20 && str_eq(v.scrollback.v[19], "held 14"));
    CHECK(tui_full_redraw_count(t) == 0);
    tui_free(t);
    strvec_free(&v.scrollback);
    close(pfd[0]);
}

/* ---------- settled resize (tui.resizeScrollback) ---------- */

/* a direct terminal: no multiplexer, Warp or override in the environment */
static void resize_env_direct(void) {
    static const char *vars[] = {"TMUX", "STY", "ZELLIJ", "HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID",
                                 "HERDR_WORKSPACE_ID", "CMUX_WORKSPACE_ID", "CMUX_SURFACE_ID", "CMUX_REMOTE_TRANSPORT",
                                 "WMUX", "WMUX_SURFACE_ID", "TERM_PROGRAM", "PI_TUI_RESIZE_IN_PLACE",
                                 "PI_TUI_RESIZE_SCROLLBACK"};
    for (size_t i = 0; i < sizeof vars / sizeof *vars; i++) unsetenv(vars[i]);
    setenv("TERM", "xterm-256color", 1);
}

/* wait out the 120 ms quiet window and run the settle timer */
static void resize_settle_now(tui_t *t) {
    usleep(160 * 1000);
    tui_run_once(t, 0);
}

static void resize_resize(tui_t *t, tui_term_t *tm, int cols, int rows) {
    usleep(110 * 1000); /* past the 100 ms after a settle in which a new resize starts no transaction */
    tui_term_set_size(tm, cols, rows);
    tui_handle_resize(t);
}

static tui_t *resize_tui(int fd, tui_resize_scrollback_t mode, int nrows) {
    tui_term_t *tm = tui_term_new(-1, fd);
    tui_term_set_size(tm, VT_COLS, VT_ROWS);
    tui_t *t = tui_new(tm);
    tui_set_resize_scrollback(t, mode);
    for (int i = 0; i < nrows; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "row %d", i);
        tui_container_add(tui_root(t), &tui_text_new(buf, 0, 0)->base);
    }
    return t;
}

/* a frame of `n` rows of `w` x's (the rebuild notice needs a replay of at least 7 MiB) */
typedef struct {
    tui_component_t base;
    int n, w;
} bulk_t;

static void bulk_render(tui_component_t *c, int width, strvec_t *out) {
    bulk_t *b = (bulk_t *)c;
    char *row = xmalloc((size_t)b->w + 1);
    memset(row, 'x', (size_t)b->w);
    row[b->w] = 0;
    for (int i = 0; i < b->n; i++) strvec_push(out, row);
    free(row);
}

static const tui_component_vt BULK_VT = {"bulk", bulk_render, NULL, NULL, NULL};

static void test_resize_scrollback(void) {
    resize_env_direct();
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    char *o;

    /* rebuild on a direct terminal: the burst borrows the alternate screen (live rows erased first), a drag
     * that returns to its starting width still rebuilds, and the borrow's exit rides in the rebuild */
    tui_t *t = resize_tui(pfd[1], TUI_RESIZE_REBUILD, 25);
    tui_term_t *tm = tui_term(t);
    vt_t v;
    vt_init(&v);
    vt_render(&v, t, pfd[0]);
    CHECK(v.scrollback.n == 15);
    resize_resize(t, tm, 30, VT_ROWS);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049h") && strstr(o, "row 24") && !strstr(o, "\x1b[3J") && !strstr(o, "\x1b[?1049l"));
    CHECK(strstr(o, "\x1b[J") && strstr(o, "\x1b[?1049h") > strstr(o, "\x1b[J")); /* live viewport erased first */
    vt_feed(&v, o);
    free(o);
    tui_term_set_size(tm, VT_COLS, VT_ROWS); /* back to the starting width within the quiet window */
    tui_handle_resize(t);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(!strstr(o, "\x1b[?1049h") && !strstr(o, "\x1b[3J") && strstr(o, "row 24"));
    vt_feed(&v, o);
    free(o);
    CHECK(tui_full_redraw_count(t) == 0);
    resize_settle_now(t);
    o = drain_fd(pfd[0]);
    CHECK(str_eq(o, "")); /* the exit waits for the rebuild frame */
    free(o);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    char *ex = strstr(o, "\x1b[?1049l"), *clr = strstr(o, "\x1b[H\x1b[2J\x1b[3J");
    CHECK(ex && clr && ex < clr && strstr(o, "\x1b[?2026h") < ex);
    CHECK(tui_full_redraw_count(t) == 1);
    vt_feed(&v, o);
    free(o);
    CHECK(v.scrollback.n == 15 && str_eq(v.scrollback.v[0], "row 0") && str_eq(v.scrollback.v[14], "row 14"));
    CHECK(vt_shows_tail(&v, t));
    /* a height-only grow rewraps nothing: no rebuild; a height shrink does rebuild */
    resize_resize(t, tm, VT_COLS, VT_ROWS + 2);
    tui_render_now(t);
    resize_settle_now(t);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049l") && !strstr(o, "\x1b[3J") && tui_full_redraw_count(t) == 1);
    free(o);
    resize_resize(t, tm, VT_COLS, VT_ROWS);
    tui_render_now(t);
    resize_settle_now(t);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[3J") && tui_full_redraw_count(t) == 2);
    free(o);
    /* resized under a fullscreen page: the rebuild lands when the page closes */
    tui_alt_screen(t, true);
    tui_render_now(t);
    resize_resize(t, tm, 30, VT_ROWS);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(!strstr(o, "\x1b[3J"));
    free(o);
    tui_alt_screen(t, false);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049l") && strstr(o, "\x1b[3J") && tui_full_redraw_count(t) == 3);
    free(o);
    tui_free(t);
    strvec_free(&v.scrollback);
    free(drain_fd(pfd[0]));

    /* preserve: the borrow ends at the settle and only the screen is repainted */
    t = resize_tui(pfd[1], TUI_RESIZE_PRESERVE, 25);
    tm = tui_term(t);
    tui_render_now(t);
    free(drain_fd(pfd[0]));
    resize_resize(t, tm, 30, VT_ROWS);
    tui_render_now(t);
    free(drain_fd(pfd[0]));
    resize_settle_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[?1049l") != NULL);
    free(o);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "row 24") && !strstr(o, "row 0\x1b") && !strstr(o, "\x1b[3J") && tui_full_redraw_count(t) == 0);
    free(o);
    tui_free(t);
    free(drain_fd(pfd[0]));

    /* append: a current-width copy of every row below retained history, no erase */
    t = resize_tui(pfd[1], TUI_RESIZE_APPEND, 25);
    tm = tui_term(t);
    tui_render_now(t);
    free(drain_fd(pfd[0]));
    resize_resize(t, tm, 30, VT_ROWS);
    tui_render_now(t);
    resize_settle_now(t);
    free(drain_fd(pfd[0]));
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "row 0\x1b") && strstr(o, "row 24") && !strstr(o, "\x1b[3J") && tui_full_redraw_count(t) == 0);
    free(o);
    /* a height-only change replays nothing */
    resize_resize(t, tm, 30, VT_ROWS + 3);
    tui_render_now(t);
    resize_settle_now(t);
    free(drain_fd(pfd[0]));
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(!strstr(o, "row 0\x1b") && strstr(o, "row 24"));
    free(o);
    tui_free(t);
    free(drain_fd(pfd[0]));

    /* tmux (rebuild, synchronized output): no borrow, paints wait for the settle, then the rebuild; a held
     * (streaming) block never loses rows: its head stays out of scrollback until it settles */
    setenv("TMUX", "/tmp/tmux-test,1,0", 1);
    t = resize_tui(pfd[1], TUI_RESIZE_REBUILD, 5);
    tm = tui_term(t);
    held_t *hb = xcalloc(1, sizeof *hb);
    tui_component_init(&hb->base, &HELD_VT);
    hb->n = 20;
    hb->active = true;
    tui_container_add(tui_root(t), &hb->base);
    vt_init(&v);
    vt_render(&v, t, pfd[0]);
    CHECK(v.scrollback.n == 5);
    resize_resize(t, tm, 30, VT_ROWS);
    hb->n = 22;
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(str_eq(o, ""));
    free(o);
    resize_settle_now(t);
    tui_render_now(t);
    o = drain_fd(pfd[0]);
    CHECK(strstr(o, "\x1b[3J") && !strstr(o, "1049") && !strstr(o, "Rebuilding"));
    vt_feed(&v, o);
    free(o);
    CHECK(v.scrollback.n == 5 && str_eq(v.scrollback.v[4], "row 4"));
    CHECK(vt_shows_tail(&v, t));
    hb->active = false;
    vt_render(&v, t, pfd[0]);
    CHECK(v.scrollback.n == 17 && str_eq(v.scrollback.v[5], "held 0") && str_eq(v.scrollback.v[16], "held 11"));
    CHECK(vt_shows_tail(&v, t));
    tui_free(t);
    strvec_free(&v.scrollback);
    free(drain_fd(pfd[0]));

    /* a rebuild replay of 7 MiB or more in tmux is preceded by the bottom-row notice, and renews the
     * synchronized update every 16 KiB */
    char *path = xasprintf("%s/omc-test-resize-%d.out", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    tm = tui_term_new(-1, fd);
    tui_term_set_size(tm, 70, VT_ROWS);
    t = tui_new(tm);
    tui_set_resize_scrollback(t, TUI_RESIZE_REBUILD);
    bulk_t *bk = xcalloc(1, sizeof *bk);
    tui_component_init(&bk->base, &BULK_VT);
    bk->n = 110000;
    bk->w = 60;
    tui_container_add(tui_root(t), &bk->base);
    tui_render_now(t);
    off_t start = lseek(fd, 0, SEEK_END);
    resize_resize(t, tm, 60, VT_ROWS);
    resize_settle_now(t);
    tui_render_now(t);
    off_t end = lseek(fd, 0, SEEK_END);
    char *big = xmalloc((size_t)(end - start) + 1);
    CHECK(pread(fd, big, (size_t)(end - start), start) == end - start);
    big[end - start] = 0;
    char *notice = strstr(big, "\x1b" "7\x1b[10;1H\x1b[0m\x1b[2K\xe2\x86\xbb Rebuilding\xe2\x80\xa6");
    CHECK(notice && strstr(big, "\x1b[3J") && notice < strstr(big, "\x1b[3J"));
    CHECK(str_count(big, "\x1b[?2026h") > 400);
    free(big);
    tui_free(t);
    close(fd);
    unlink(path);
    free(path);
    unsetenv("TMUX");
    close(pfd[0]);
}

static int g_posted;
static void post_cb(void *ud) { g_posted += *(int *)ud; }

static void test_loop(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tui_t *t = tui_new(tm);
    int v = 5;
    tui_post(t, post_cb, &v);
    tui_add_timer(t, 1, false, post_cb, &v);
    for (int i = 0; i < 20 && g_posted < 10; i++) tui_run_once(t, 5);
    CHECK(g_posted == 10);
    tui_stop(t, 3);
    CHECK(!tui_run_once(t, 0));
    tui_free(t);
    close(pfd[0]);
}

/* app.* registry, user overrides, fallback keys (app-keybindings.ts KeybindingsManager) */
static bool kb_has(tui_keybindings_t *kb, const char *action, const char *chord) {
    const strvec_t *v = tui_keybindings_get(kb, action);
    return v && strvec_contains(v, chord);
}

static void test_app_keybindings(void) {
    tui_keybindings_t *kb = tui_keybindings_new();
    CHECK(tui_keybindings_action_count() >= 77);
    CHECK_STR(tui_keybindings_action_at(0), "tui.editor.cursorUp");
    CHECK(kb_has(kb, "app.retry", "f5") && kb_has(kb, "app.retry", "alt+r"));
    CHECK(kb_has(kb, "app.model.cycleBackward", "ctrl+shift+p"));
    CHECK(kb_has(kb, "app.message.followUp", "ctrl+q") && kb_has(kb, "app.message.followUp", "ctrl+enter"));
    CHECK(kb_has(kb, "app.message.dequeue", "shift+up"));
    CHECK(tui_keybindings_get(kb, "app.session.new")->n == 0); /* unbound by default */
    CHECK(!kb_has(kb, "tui.input.newLine", "alt+enter"));     /* upstream: shift+enter, ctrl+j */
    CHECK(tui_keybindings_key_bound(kb, "ctrl+d", "tui.editor.deleteCharForward"));

    /* user config replaces an action's keys; ids are lowercased like omp's normalizeKeyId */
    json_t *cfg = json_parse_str("{\"app.retry\": [], \"app.thinking.toggle\": \"CTRL+Y\", \"app.exit\": [\"ctrl+d\", \"ctrl+x\"],"
                                 " \"app.plan.toggle\": \"ctrl+q\", \"app.clear\": 5, \"my.action\": \"alt+z\"}");
    tui_keybindings_set_user(kb, cfg);
    json_free(cfg);
    CHECK(tui_keybindings_get(kb, "app.retry")->n == 0);
    CHECK(kb_has(kb, "app.thinking.toggle", "ctrl+y") && !kb_has(kb, "app.thinking.toggle", "ctrl+t"));
    CHECK(kb_has(kb, "app.exit", "ctrl+x"));
    CHECK(kb_has(kb, "app.clear", "ctrl+c")); /* a non-string value is ignored */
    CHECK(kb_has(kb, "my.action", "alt+z"));
    /* ctrl+q claimed by another action drops out of the follow-up defaults; ctrl+enter stays */
    CHECK(!kb_has(kb, "app.message.followUp", "ctrl+q") && kb_has(kb, "app.message.followUp", "ctrl+enter"));
    CHECK(kb_has(kb, "app.message.dequeue", "shift+up"));
    tui_key_t k[2];
    size_t n = tui_keys_decode_all("\x11", 1, k, 2); /* ctrl+q */
    CHECK(n == 1 && tui_keybindings_matches(kb, &k[0], "app.plan.toggle") &&
          !tui_keybindings_matches(kb, &k[0], "app.message.followUp"));
    tui_key_free(&k[0]);
    tui_keybindings_free(kb);
}

/* emacs kill ring, yank-pop and character jump (editor.ts + kill-ring.ts) */
static void test_kill_ring_jump(void) {
    tui_editor_t *ed = tui_editor_new();
    feed(ed, "one two three");
    feed(ed, "\x17\x17"); /* ctrl+w twice: the kills accumulate into one entry */
    check_text(ed, "one ");
    CHECK(ed->kills.n == 1);
    CHECK_STR(ed->kills.v[0], "two three");
    feed(ed, "X ");
    feed(ed, "\x17"); /* a new entry after typing */
    CHECK(ed->kills.n == 2);
    feed(ed, "\x19"); /* ctrl+y yanks the newest */
    check_text(ed, "one X ");
    feed(ed, "\x1b" "y"); /* alt+y swaps it for the older entry */
    check_text(ed, "one two three");
    feed(ed, "\x1b" "y"); /* and cycles back */
    check_text(ed, "one X ");
    feed(ed, "a\x1b" "y"); /* yank-pop only right after a yank */
    check_text(ed, "one X a");
    /* ctrl+k at the end of a line kills the newline (joins), appended to a preceding forward kill */
    tui_editor_set_text(ed, "ab\ncd");
    feed(ed, "\x1b[A\x05"); /* up, end */
    feed(ed, "\x0b");
    check_text(ed, "abcd");
    CHECK_STR(ed->kills.v[ed->kills.n - 1], "\n");

    /* jump: ctrl+] then a character moves to its next occurrence; ctrl+alt+] backwards */
    tui_editor_set_text(ed, "alpha beta\ngamma");
    feed(ed, "\x1b[A\x01"); /* up, ctrl+a */
    feed(ed, "\x1d" "b");
    CHECK(ed->cl == 0 && ed->cc == 6);
    feed(ed, "\x1d" "g"); /* across lines */
    CHECK(ed->cl == 1 && ed->cc == 0);
    feed(ed, "\x1b\x1d" "a"); /* backwards from line 1 col 0 reaches line 0 */
    CHECK(ed->cl == 0 && ed->cc == 9);
    feed(ed, "\x1d" "z"); /* no match: cursor stays */
    CHECK(ed->cl == 0 && ed->cc == 9);
    feed(ed, "\x1d\x1d" "q"); /* the jump key again cancels; q is typed */
    check_text(ed, "alpha betqa\ngamma");
    /* backwards at column 0 skips the cursor's own character (omp dbca46b6f8) */
    tui_editor_set_text(ed, "ab\nab");
    feed(ed, "\x01"); /* line 1, col 0 */
    feed(ed, "\x1b\x1d" "a");
    CHECK(ed->cl == 0 && ed->cc == 0);
    /* alt+enter is upstream's hard-coded newline fallback */
    tui_editor_set_text(ed, "x");
    feed(ed, "\x1b\r");
    check_text(ed, "x\n");
    tui_editor_remember_draft(ed);
    CHECK(ed->history.n && str_eq(ed->history.v[ed->history.n - 1], "x\n"));
    tui_component_destroy(&ed->base);
}

/* ---------- WP-6: prompt actions, GitHub refs, @ mentions, text attachments ---------- */

static char *g_action, *g_action_prefix;
static void on_action(tui_editor_t *ed, const char *action, const char *prefix, void *ud) {
    free(g_action), free(g_action_prefix);
    g_action = xstrdup(action);
    g_action_prefix = xstrdup(prefix);
    if (!strcmp(action, "undo")) tui_editor_undo_past_transient(ed, prefix);
    else if (!strcmp(action, "cursor-message-start")) tui_editor_move_to_message_start(ed);
}

static tui_ac_default_t *wp6_provider(tui_editor_t *ed) {
    tui_ac_default_t *p = tui_ac_default_new(NULL);
    tui_ac_default_add_action(p, "copy-line", "Copy current line", "Alt+\xe2\x87\xa7L", "copy line clipboard current");
    tui_ac_default_add_action(p, "copy-prompt", "Copy whole prompt", "Alt+\xe2\x87\xa7" "C", "copy prompt clipboard message");
    tui_ac_default_add_action(p, "undo", "Undo", "Ctrl+-/Ctrl+_", "undo revert edit history");
    tui_ac_default_add_action(p, "cursor-message-start", "Move cursor to message start", "Current message",
                              "move cursor message start beginning prompt first top");
    tui_editor_set_autocomplete(ed, tui_ac_default_provider, p);
    ed->on_action = on_action;
    return p;
}

/* allowFileArgs: false (/prewalk): model roles never fall back to file completion, other prompts still complete */
static void test_ac_no_file_args(void) {
    tui_ac_default_t *p = tui_ac_default_new("tests");
    tui_ac_default_add_command(p, "prewalk", "Arm, restart, or cancel a one-shot model handoff");
    tui_ac_default_add_alias(p, "prewalk", "pw");
    strvec_push(&p->no_file_args, "prewalk");
    tui_ac_result_t r;
    memset(&r, 0, sizeof r);
    CHECK(!tui_ac_default_provider(p, "/prewalk restart @pla", true, true, &r) && !r.items.n);
    CHECK(!tui_ac_default_provider(p, "/pw restart te", true, true, &r) && !r.items.n);
    CHECK(tui_ac_default_provider(p, "look at te", true, true, &r) && r.items.n); /* tests/test_*.c */
    tui_ac_result_free(&r);
    tui_ac_default_free(p);
}

static bool g_large_taken;
static bool large_hook(void *ud, tui_editor_t *ed, const char *text, size_t lines) {
    g_large_taken = true;
    tui_editor_insert_text_attachment(ed, text, NULL, "\x1b[31m");
    return true;
}

static void test_wp6_editor(void) {
    /* undo coalescing (#insertCharacter): a whitespace chunk and the word after it are separate units */
    tui_editor_t *ed = tui_editor_new();
    feed(ed, "hello");
    feed(ed, " ");
    feed(ed, "bar");
    feed(ed, "\x1f");
    check_text(ed, "hello ");
    feed(ed, "\x1f");
    check_text(ed, "hello");
    /* redo (Ctrl+^, the prompt only) brings undone edits back; a new edit drops the redo history (omp 0684e54895) */
    feed(ed, "\x1e");
    check_text(ed, "hello"); /* other fields keep no redo key */
    ed->redo_key = true;
    feed(ed, "\x1e");
    check_text(ed, "hello ");
    feed(ed, "\x1e");
    check_text(ed, "hello bar");
    feed(ed, "\x1f");
    feed(ed, "!");
    feed(ed, "\x1e");
    check_text(ed, "hello !");
    tui_component_destroy(&ed->base);

    /* # prompt actions: ranked list, accept runs the action; undo removes the transient token first */
    ed = tui_editor_new();
    tui_ac_default_t *p = wp6_provider(ed);
    feed(ed, "hello");
    feed(ed, " world");
    feed(ed, " #");
    CHECK(tui_editor_autocomplete_open(ed));
    CHECK(ed->ac_list && tui_select_list_visible_count(ed->ac_list) == 4);
    feed(ed, "und");
    const tui_select_item_t *it = tui_select_list_selected(ed->ac_list);
    CHECK(it && !strcmp(it->label, "Undo"));
    feed(ed, "\r");
    CHECK(g_action && !strcmp(g_action, "undo") && !strcmp(g_action_prefix, "#und"));
    check_text(ed, "hello world");
    feed(ed, " #cop");
    it = tui_select_list_selected(ed->ac_list);
    CHECK(it && !strcmp(it->label, "Copy current line"));
    feed(ed, "\r");
    CHECK(!strcmp(g_action, "copy-line") && !strcmp(g_action_prefix, "#cop"));
    check_text(ed, "hello world ");
    feed(ed, "#zzzzq"); /* nothing matches: no popup */
    CHECK(!tui_editor_autocomplete_open(ed));
    tui_editor_clear(ed);

    /* #123 -> pr:// / issue:// (both kinds; a qualifier keeps one) */
    feed(ed, "see #123");
    CHECK(ed->ac_list && tui_select_list_visible_count(ed->ac_list) == 2);
    it = tui_select_list_selected(ed->ac_list);
    CHECK(it && !strcmp(it->label, "PR #123"));
    feed(ed, "\x1b[B\r"); /* down, enter */
    check_text(ed, "see issue://123 ");
    tui_editor_clear(ed);
    feed(ed, "fix pr #7");
    CHECK(ed->ac_list && tui_select_list_visible_count(ed->ac_list) == 1);
    feed(ed, "\r");
    check_text(ed, "fix pr://7 ");
    tui_editor_clear(ed);
    feed(ed, "owner/repo#12"); /* embedded hash: no GitHub ref; the action menu does not match `12` either */
    it = ed->ac_list ? tui_select_list_selected(ed->ac_list) : NULL;
    CHECK(!it || strcmp(it->label, "PR #12"));
    tui_ac_default_free(p);
    tui_component_destroy(&ed->base);

    /* @ mentions: fuzzy project-wide, scopes, listing, quoting */
    char *root = fs_mktempdir("omc-at-");
    const char *files[] = {"src/parser/lexer.c", "src/parser/parser.c", "src/main.c", "docs/my notes.md", "scripts/run.sh",
                           "packages/app/scripts/deploy.sh", "build/out.o", ".hidden/x.txt", "README.md",
                           ".DS_Store", "docs/._my notes.md", "Thumbs.db"};
    for (size_t i = 0; i < ARRAY_LEN(files); i++) {
        char *f = path_join(root, files[i]), *d = path_dirname(f);
        fs_mkdir_p(d, 0755);
        fs_write(f, "x", 1);
        free(f), free(d);
    }
    char *gi = path_join(root, ".gitignore");
    fs_write(gi, "build/\n", 7);
    free(gi);
    tui_ac_result_t r;
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@par", &r));
    CHECK(r.items.n == 2 && !strcmp(r.items.v[0].label, "parser/") && !strcmp(r.items.v[0].value, "@src/parser/") &&
          !strcmp(r.items.v[0].description, "src/parser"));
    CHECK(r.items.n == 2 && !strcmp(r.items.v[1].value, "@src/parser/parser.c "));
    CHECK(r.prefix_len == 4);
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@scri", &r)); /* equal scores: the shallower path first */
    CHECK(r.items.n == 2 && !strcmp(r.items.v[0].description, "scripts") &&
          !strcmp(r.items.v[1].description, "packages/app/scripts"));
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@out", &r) == false); /* gitignored */
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@ds_st", &r) == false && tui_ac_at_suggestions(root, "@thumbs", &r) == false); /* OS junk */
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@my", &r));
    CHECK(r.items.n == 1 && !strcmp(r.items.v[0].value, "@\"docs/my notes.md\" "));
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@", &r)); /* bare @: the cwd listing, directories first, dot entries kept */
    CHECK(r.items.n >= 4 && !strcmp(r.items.v[0].label, ".hidden/") && !strcmp(r.items.v[r.items.n - 1].label, "README.md"));
    tui_ac_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK(tui_ac_at_suggestions(root, "@src/", &r)); /* scoped, empty query: dirs first, shallow first */
    CHECK(r.items.n == 4 && !strcmp(r.items.v[0].value, "@src/parser/") && !strcmp(r.items.v[1].value, "@src/main.c "));
    tui_ac_result_free(&r);
    CHECK(tui_ac_at_prefix_start("look at @src/ma") == 8);
    CHECK(tui_ac_at_prefix_start("x=@a") == 2);
    CHECK(tui_ac_at_prefix_start("mail@host") == -1);
    CHECK(tui_ac_at_prefix_start("see @\"docs/my no") == 4);
    /* dialog editors complete `@` paths (from the cwd) and nothing else: no slash commands */
    char *cwd0 = getcwd(NULL, 0);
    CHECK(chdir(root) == 0);
    tui_editor_t *de = tui_editor_new();
    tui_editor_set_autocomplete(de, tui_ac_at_provider, NULL);
    feed(de, "see @READ");
    CHECK(tui_editor_autocomplete_open(de));
    feed(de, "\t");
    check_text(de, "see @README.md ");
    feed(de, "/he");
    CHECK(!tui_editor_autocomplete_open(de));
    tui_component_destroy(&de->base);
    CHECK(chdir(cwd0) == 0);
    free(cwd0);
    CHECK(fs_rm_rf(root) == 0);
    free(root);

    /* large paste: the host hook takes a marker-sized paste and stages a text attachment chip */
    ed = tui_editor_new();
    tui_editor_set_large_paste_hook(ed, large_hook, NULL);
    sb_t big = SB_INIT;
    for (int i = 1; i <= 12; i++) sb_appendf(&big, "line %d\n", i);
    tui_editor_paste(ed, "short");
    CHECK(!g_large_taken);
    tui_editor_paste(ed, sb_cstr(&big));
    CHECK(g_large_taken && ed->texts.n == 1 && ed->texts.v[0].line_count == 13);
    char *label = xasprintf("short%s #1 ", tui_sym("chip.paste"));
    check_text(ed, label);
    free(label);
    char *exp = tui_editor_get_expanded_text(ed);
    CHECK(str_starts(exp, "shortline 1\n") && strstr(exp, "line 12\n"));
    free(exp);
    tui_editor_clear(ed);
    CHECK(ed->texts.n == 0 && ed->text_counter == 0);
    sb_free(&big);
    tui_component_destroy(&ed->base);
    free(g_action), free(g_action_prefix);
}

/* omp #17820: Enter typed during startup reaches raw mode as LF (ICRNL) */
static void test_cooked_enter(void) {
    char a[] = "hello\n";
    tui_term_restore_cooked_enter(a, strlen(a));
    CHECK_STR(a, "hello\r");
    char b[] = "one\ntwo\n\x1b[12;1R";
    tui_term_restore_cooked_enter(b, strlen(b));
    CHECK_STR(b, "one\ntwo\r\x1b[12;1R");
    char c[] = "win\r\n";
    tui_term_restore_cooked_enter(c, strlen(c));
    CHECK_STR(c, "win\r\n");
    char d[] = "\x1b[1;1R\n";
    tui_term_restore_cooked_enter(d, strlen(d));
    CHECK_STR(d, "\x1b[1;1R\n");
    char e[] = "abc";
    tui_term_restore_cooked_enter(e, strlen(e));
    CHECK_STR(e, "abc");
}

/* omp d9382eb30a: a streaming lone `-` under a paragraph is a bullet being typed, not a setext underline */
static void test_pending_bullet(void) {
    static const char *const CASES[][2] = {
        {"Intro text\n-", "Intro text"},
        {"- **one**\n  more\n  -", "- **one**\n  more"},
        {"> quoted\n> -", "> quoted"},
        {"Intro\n\n-", "Intro\n\n-"},      /* an empty bullet, not an underline */
        {"Title\n--", "Title\n--"},          /* a longer underline is a heading as written */
        {"- a\n-", "- a\n-"},                /* a sibling bullet */
        {"no newline -", "no newline -"},
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        char *t = xstrdup(CASES[i][0]);
        tui_md_hold_pending_bullet(t);
        CHECK_STR(t, CASES[i][1]);
        free(t);
    }
}

/* agent identity colours (omp agent-identity.ts); the titanium palette is the one omp 19.1.0 drew for
 * tests/tui/specs/task.json side by side */
static void test_agent_colors(void) {
    tui_theme_t *ti = tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR);
    CHECK(ti != NULL);
    if (!ti) return;
    uint32_t main_rgb, sub[6];
    size_t n = tui_agent_palette(ti, &main_rgb, sub);
    static const uint32_t WANT[6] = {0x00ff88, 0xf0c040, 0xd06fed, 0x13d1cd, 0xe69dfc, 0x75efea};
    CHECK(n == 6 && main_rgb == tui_theme_rgb(ti, TUI_TC_ACCENT));
    for (size_t i = 0; i < n && i < 6; i++) CHECK(sub[i] == WANT[i]);
    /* a declared subagentN keeps slot N; generated colours fill the rest in order */
    ti->rgb[TUI_TC_SUBAGENT3] = 0x123456;
    n = tui_agent_palette(ti, &main_rgb, sub);
    CHECK(n == 6 && sub[2] == 0x123456 && sub[0] == WANT[0] && sub[1] == WANT[1]);
    ti->rgb[TUI_TC_SUBAGENT3] = -1;
    /* arrival order by creation time, Main is the accent, the seventh subagent reuses the first */
    tui_agent_note_arrival("late", 20);
    tui_agent_note_arrival("early", 10);
    CHECK(tui_agent_color(ti, "early") == WANT[0] && tui_agent_color(ti, "late") == WANT[1]);
    CHECK(tui_agent_color(ti, "Main") == main_rgb);
    for (int i = 0; i < 4; i++) {
        char id[8];
        snprintf(id, sizeof id, "x%d", i);
        tui_agent_color(ti, id);
    }
    CHECK(tui_agent_color(ti, "x4") == WANT[0]);
    tui_theme_free(ti);
}

/* escape sequences in the source are terminal control, not Markdown (omp 962054a8bf, 0b26253e32, 16749997cd): a
 * pre-painted OSC 8 target stays opaque to autolinks and delimiters, a pre-painted color outlives nested styles */
static void test_markdown_escapes(void) {
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    o.hyperlinks = true;
    strvec_t out = {0};
    const char *target = "file:///home/user@host.example/.omp/agent/skills/typescript/SKILL.md";
    char *src = xasprintf("see \x1b]8;;%s\x07\xe2\x9d\xaf typescript\x1b]8;;\x07 for example", target);
    tui_md_render(src, 80, &o, &out);
    char *p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(out.n == 1 && !strcmp(p, "see \xe2\x9d\xaf typescript for example"));
    CHECK(out.n && !strstr(out.v[0], "mailto:") && strstr(out.v[0], target));
    free(p), free(src);
    strvec_free(&out);
    tui_md_render("*before \x1b]8;;file:///home/user/my_skills/a*b/c[1]/SKILL.md\x07" "chip\x1b]8;;\x07 after*", 80, &o, &out);
    p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(out.n == 1 && !strcmp(p, "before chip after"));
    free(p);
    strvec_free(&out);
    tui_md_render("~~gone \x1b]8;;file:///x~~y\x07" "chip\x1b]8;;\x07 too~~ kept", 80, &o, &out);
    p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(out.n == 1 && !strcmp(p, "gone chip too kept"));
    CHECK(out.n && strstr(out.v[0], "\x1b[9m"));
    free(p);
    strvec_free(&out);
    /* a pre-painted color goes back over the prose style after an emphasis closes, and leaves with its reset */
    tui_md_render("\x1b[38;2;255;0;0mred **bold** red\x1b[39m plain", 80, &o, &out);
    const char *row = out.n ? out.v[0] : "";
    const char *after_bold = strstr(row, "bold");
    CHECK(after_bold && strstr(after_bold, "38;2;255;0;0m red"));
    strvec_free(&out);
    tui_md_render("one<br>\x1b[38;2;255;0;0m   a\\_b\x1b[39m two", 80, &o, &out);
    strvec_t plain = {0};
    for (size_t i = 0; i < out.n; i++) strvec_push_own(&plain, tui_strip_ansi(out.v[i]));
    CHECK(plain.n == 2 && !strcmp(plain.v[0], "one") && !strcmp(plain.v[1], "a_b two"));
    strvec_free(&plain);
    strvec_free(&out);
}

/* MarkdownLook.linkUrls (tui.showLinkUrl): off drops ` (href)` only where OSC 8 links the label (omp ce32dc5f17);
 * codeFrame (tui.codeFrame): dashed hairlines with the language, capped at 80 cells (omp #20913, f3e4fa984f) */
static void test_markdown_look(void) {
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    strvec_t out = {0};
    tui_md_set_link_urls(false);
    o.hyperlinks = true;
    tui_md_render("see [docs](https://x.dev/d)", 80, &o, &out);
    char *p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(!strstr(p, "(https://x.dev/d)"));
    free(p);
    strvec_free(&out);
    /* a link with nothing visible to click keeps its URL (omp 8a721272e9) */
    tui_md_render("see [ ](https://x.dev/e) and ![](https://x.dev/i.png)", 80, &o, &out);
    p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(strstr(p, "(https://x.dev/e)") != NULL);
    free(p);
    strvec_free(&out);
    o.hyperlinks = false; /* without OSC 8 the label alone would lose the target */
    tui_md_render("see [docs](https://x.dev/d)", 80, &o, &out);
    p = tui_strip_ansi(out.n ? out.v[0] : "");
    CHECK(strstr(p, "docs (https://x.dev/d)") != NULL);
    free(p);
    strvec_free(&out);
    tui_md_set_link_urls(true);
    tui_md_set_code_frame(true);
    o.code_indent = 2;
    tui_md_render("```c\nint a;\n```", 120, &o, &out);
    char *top = tui_strip_ansi(out.n > 0 ? out.v[0] : ""), *bot = tui_strip_ansi(out.n > 2 ? out.v[2] : "");
    CHECK(out.n == 3 && str_starts(top, "\xe2\x95\x8c\xe2\x95\x8c c \xe2\x95\x8c") && tui_visible_width(top) == 80);
    CHECK(tui_visible_width(bot) == 80 && !strstr(bot, "c"));
    free(top), free(bot);
    strvec_free(&out);
    tui_md_set_code_frame(false);
}

/* tui.imeSafeCursor with the hardware cursor: the box's last input row draws nothing right of its text and its bottom
 * border takes its own row (omp 4747228cdd) */
static void test_ime_safe_box(void) {
    tui_editor_t *ed = tui_editor_new();
    tui_editor_set_composer(ed, "box");
    tui_editor_set_text(ed, "hello");
    ed->use_terminal_cursor = true;
    strvec_t a = {0}, b = {0};
    tui_component_render(&ed->base, 40, &a);
    ed->ime_safe_cursor = true;
    tui_component_render(&ed->base, 40, &b);
    CHECK(b.n == a.n + 1);
    if (b.n >= 2 && b.n == a.n + 1) {
        char *last = tui_strip_ansi(b.v[b.n - 1]), *text = tui_strip_ansi(b.v[b.n - 2]);
        CHECK(str_starts(last, "\xe2\x95\xb0\xe2\x94\x80") && tui_visible_width(last) == 40);
        char *t = str_trim(text);
        CHECK(str_ends(t, "hello"));
        free(t), free(last), free(text);
    }
    strvec_free(&a), strvec_free(&b);
    tui_component_destroy(&ed->base);
}

/* the completion popup's window is budgeted in rows and centred on the selection's row (omp d59197e2f5) */
static void test_popup_window(void) {
    tui_select_list_t *l = tui_select_list_new(10);
    l->layout.popup = true;
    l->filter_enabled = false;
    for (int i = 0; i < 15; i++) {
        char v[16];
        snprintf(v, sizeof v, "item%02d", i);
        tui_select_list_add_item(l, v, v, NULL, NULL, false);
    }
    tui_select_list_move(l, 7, false);
    strvec_t out = {0};
    tui_component_render(&l->base, 60, &out);
    char *p0 = out.n ? tui_strip_ansi(out.v[0]) : xstrdup("");
    CHECK(out.n == 10 && strstr(p0, "item02"));
    free(p0);
    strvec_free(&out);
    tui_component_destroy(&l->base);
}

/* emoji glyph forms per terminal (omp c589710b61): one-cell slots take their text fallback where a bare pictograph
 * spills, icons take U+FE0F (two cells) where the terminal advances it so */
static void test_emoji_forms(void) {
    tui_sym_set_preset("unicode");
    tui_sym_set_emoji(false, false);
    CHECK(!strcmp(tui_sym("status.success"), "\xe2\x9c\x93") && !strcmp(tui_sym("status.warning"), "\xe2\x96\xb2"));
    CHECK(!strcmp(tui_sym("icon.job"), "\xe2\x9a\x99"));
    tui_sym_set_emoji(true, true);
    CHECK(!strcmp(tui_sym("status.success"), "\xe2\x9c\x94") && !strcmp(tui_sym("icon.job"), "\xe2\x9a\x99\xef\xb8\x8f"));
    CHECK(tui_visible_width(tui_sym("icon.job")) == 2 && tui_visible_width("a\xef\xb8\x8f") == 1);
    char *t = tui_truncate_to_width("\xe2\x9a\x99\xef\xb8\x8f ab", 3, "");
    CHECK(tui_visible_width(t) <= 3);
    free(t);
    tui_sym_set_emoji(false, true);
}

/* ---------- the unified mention palette (tui/mention.c) ---------- */

typedef struct {
    int id;
    const char *const *labels; /* items: label|insert pairs */
    size_t n;
    int tier;
    bool loading;
} stub_src_t;

static void stub_sync(mention_source_t *s, const mention_query_t *q, mention_result_t *out) {
    stub_src_t *st = s->ud;
    char *ql = str_lower(q->query);
    for (size_t i = 0; i < st->n; i++) {
        char *ll = str_lower(st->labels[2 * i]);
        bool hit = !*ql || strstr(ll, ql);
        free(ll);
        if (!hit) continue;
        mention_item_t *it = mention_item_new(st->id, *ql ? st->tier : MTIER_MEDIUM);
        it->value = xstrdup(st->labels[2 * i + 1]);
        it->insert = xstrdup(st->labels[2 * i + 1]);
        it->label = xstrdup(st->labels[2 * i]);
        it->description = xstrdup("");
        it->glyph = xstrdup("*");
        it->id = xasprintf("stub:%s", st->labels[2 * i + 1]);
        it->plabel = xstrdup(st->labels[2 * i]);
        vec_push(&out->items, it);
    }
    free(ql);
    out->best_tier = mention_best_tier(&out->items);
    out->total = out->items.n;
    out->available = true;
    out->loading = st->loading;
}

static void stub_free(mention_source_t *s) { free(s); }

static mention_source_t *stub_source(stub_src_t *st, const char *label) {
    mention_source_t *s = xcalloc(1, sizeof *s);
    s->id = st->id;
    s->label = label;
    s->ud = st;
    s->query_sync = stub_sync;
    s->free = stub_free;
    return s;
}

static const char *const FILES_ITEMS[] = {"opus-notes.md", "@opus-notes.md", "main.c", "@main.c", "src/", "@src/"};
static const char *const MODEL_ITEMS[] = {"opus", "^anthropic/opus", "sonnet", "^anthropic/sonnet"};
/* ---------- inline slash commands (autocomplete.ts skills-and-actions, #midPromptSlashSuggestions) ---------- */

static char *g_inline_action;
static void inline_action_t(tui_editor_t *ed, const char *action, const char *prefix, void *ud) {
    free(g_inline_action);
    g_inline_action = xstrdup(action);
}
static int inline_kind_t(void *ud, const char *cmd) { return !strcmp(cmd, "advisor") ? 2 : !strcmp(cmd, "settings") ? 1 : 0; }
static bool inline_args_t(void *ud, const char *cmd, const char *prefix, tui_ac_result_t *out) {
    static const char *const SUBS[] = {"on", "status"};
    for (size_t i = 0; i < 2; i++) {
        if (strncmp(SUBS[i], prefix, strlen(prefix))) continue;
        char *action = xasprintf("slash:%s %s", cmd, SUBS[i]);
        tui_ac_result_add_inline(out, SUBS[i], "", NULL, action, NULL);
        free(action);
    }
    return out->items.n > 0;
}
static int args_t(void *ud, const char *cmd, const char *arg, tui_ac_result_t *out) { return !strcmp(cmd, "settings") ? -1 : 0; }

static void test_inline_slash(void) {
    tui_editor_t *ed = tui_editor_new();
    tui_ac_default_t *p = tui_ac_default_new(NULL);
    tui_ac_default_add_command(p, "advisor", "Advisor: off");
    tui_ac_default_add_command(p, "settings", "Open settings menu");
    tui_ac_default_add_command(p, "plan", "Toggle plan mode");
    p->inline_kind = inline_kind_t;
    p->inline_args = inline_args_t;
    p->args = args_t;
    tui_editor_set_autocomplete(ed, tui_ac_default_provider, p);
    ed->on_action = inline_action_t;
    /* Enter on a bare inline command runs it; only the invocation leaves the draft */
    feed(ed, "fix this /adv");
    feed(ed, "\r");
    CHECK_STR(g_inline_action, "slash:advisor");
    check_text(ed, "fix this ");
    /* Tab spells the name; a command with reviewed choices opens them, and picking one runs it */
    feed(ed, "/adv\t");
    check_text(ed, "fix this /advisor ");
    feed(ed, "st\t");
    CHECK_STR(g_inline_action, "slash:advisor status");
    check_text(ed, "fix this ");
    /* a bare inline command completes without the argument slot */
    feed(ed, "/sett\t");
    check_text(ed, "fix this /settings");
    tui_editor_set_text(ed, "");
    /* no action for a non-inline command, a leading command, or a draft that is a command's argument text */
    free(g_inline_action);
    g_inline_action = NULL;
    feed(ed, "go /pla\r");
    feed(ed, "\x15");
    feed(ed, "/adv\r");
    feed(ed, "\x15");
    feed(ed, "/plan do /adv\r");
    CHECK(!g_inline_action);
    free(g_inline_action);
    g_inline_action = NULL;
    tui_component_destroy(&ed->base);
    tui_ac_default_free(p);
}

static const char *const SSH_ITEMS[] = {"prod", "ssh://prod/", "stage", "ssh://stage/"};

static void test_mentions(void) {
    /* parse: triggers, namespaces, locks, suffixes */
    mention_engine_t *e = mention_engine_new();
    mention_query_t *q = mention_engine_parse(e, "see @m:opus:h", MCAT_NONE);
    CHECK(q && q->trigger == '@' && q->lock == MCAT_MODELS && !strcmp(q->query, "opus") && str_eq(q->effort, "h"));
    CHECK_STR(q ? q->prefix : NULL, "@m:opus:h");
    mention_query_free(q);
    q = mention_engine_parse(e, "^anthropic/opus:", MCAT_NONE);
    CHECK(q && q->trigger == '^' && q->lock == MCAT_MODELS && str_eq(q->effort, "") && !strcmp(q->query, "anthropic/opus"));
    mention_query_free(q);
    q = mention_engine_parse(e, "fix pr #12", MCAT_NONE);
    CHECK(q && q->trigger == '#' && q->sub == MSUB_PR && !strcmp(q->prefix, "pr #12") && !strcmp(q->query, "12"));
    mention_query_free(q);
    q = mention_engine_parse(e, "a#12", MCAT_NONE);
    CHECK(q == NULL);
    mention_query_free(q);
    q = mention_engine_parse(e, "@git:branch:ma", MCAT_NONE);
    CHECK(q && q->lock == MCAT_VCS && q->sub == MSUB_BRANCH && !strcmp(q->query, "ma"));
    mention_query_free(q);
    q = mention_engine_parse(e, "@git:#7", MCAT_NONE);
    CHECK(q && q->sub == MSUB_GITHUB && !strcmp(q->query, "7"));
    mention_query_free(q);
    q = mention_engine_parse(e, "@src/ui/composer.c:42-80", MCAT_NONE);
    CHECK(q && q->lock == MCAT_FILES && str_eq(q->line_suffix, ":42-80") && !strcmp(q->query, "src/ui/composer.c"));
    mention_query_free(q);
    q = mention_engine_parse(e, "@./x", MCAT_NONE);
    CHECK(q && q->lock == MCAT_FILES);
    mention_query_free(q);
    q = mention_engine_parse(e, "@deadbeef1", MCAT_NONE);
    CHECK(q && q->lock == MCAT_VCS);
    mention_query_free(q);
    q = mention_engine_parse(e, "@\"my fi", MCAT_NONE);
    CHECK(q && q->quoted && q->lock == MCAT_FILES && !strcmp(q->query, "my fi"));
    mention_query_free(q);
    q = mention_engine_parse(e, "@foo", MCAT_FILES);
    CHECK(q && q->lock == MCAT_FILES);
    mention_query_free(q);
    CHECK(mention_engine_parse(e, "plain words", MCAT_NONE) == NULL);
    char *typed;
    CHECK(mention_typed_part('@', "@m:opus", &typed) == 1 && !strcmp(typed, "opus"));
    free(typed);
    char *tok = mention_scope_token(MCAT_VCS, "ma");
    CHECK_STR(tok, "@git:ma");
    free(tok);
    tok = mention_scope_token(MCAT_FILES, "x");
    CHECK_STR(tok, "@x");
    free(tok);
    mention_engine_free(e);

    /* arbiter: Files first; a strong other category below it (capped); a clear winner takes the list; namespace rows */
    stub_src_t fs = {MCAT_FILES, FILES_ITEMS, 3, MTIER_STRONG, true}, ms = {MCAT_MODELS, MODEL_ITEMS, 2, MTIER_STRONG, false},
               ss = {MCAT_SSH, SSH_ITEMS, 2, MTIER_STRONG, false};
    e = mention_engine_new();
    mention_engine_add(e, stub_source(&fs, "Files"));
    mention_engine_add(e, stub_source(&ms, "Models"));
    mention_engine_add(e, stub_source(&ss, "SSH"));
    mention_snap_t a, b;
    CHECK(mention_engine_query(e, "@opus", MCAT_NONE, &a, &b));
    CHECK(b.items.n == 2 && b.items.v[0]->category == MCAT_FILES && b.items.v[1]->category == MCAT_MODELS);
    CHECK(b.view.order.n == 4 && b.view.order.v[0].group && b.view.order.v[2].group);
    CHECK(b.view.nscopes == 3 && b.view.scope == MCAT_NONE && !strcmp(b.view.typed, "opus"));
    mention_snap_free(&a), mention_snap_free(&b);
    CHECK(mention_engine_query(e, "@sonn", MCAT_NONE, &a, &b));
    CHECK(b.items.n == 1 && b.view.locked == MCAT_MODELS && b.view.order.n == 1 && !b.view.order.v[0].group);
    mention_snap_free(&a), mention_snap_free(&b);
    CHECK(mention_engine_query(e, "@s", MCAT_NONE, &a, &b)); /* `s` prefixes the ssh namespace */
    bool ns = false;
    for (size_t i = 0; i < b.items.n; i++) ns = ns || (b.items.v[i]->is_ns && !strcmp(b.items.v[i]->insert, "@ssh:"));
    CHECK(ns);
    mention_snap_free(&a), mention_snap_free(&b);
    /* continuity: a loading source narrows the last hits in the Tier 0 frame */
    CHECK(mention_engine_query(e, "@", MCAT_NONE, &a, &b));
    CHECK(b.items.n == 2 && mention_view_scope_entry(&b.view)); /* the loading files source keeps `@s`'s hits */
    mention_snap_free(&a), mention_snap_free(&b);
    CHECK(mention_engine_query(e, "@ma", MCAT_NONE, &a, &b));
    CHECK(a.items.n >= 1 && !strcmp(a.items.v[0]->value, "@main.c"));
    mention_snap_free(&a), mention_snap_free(&b);
    /* a lock lists its category alone */
    CHECK(mention_engine_query(e, "@ssh:", MCAT_NONE, &a, &b));
    CHECK(b.items.n == 2 && b.view.scope == MCAT_SSH && b.view.order.n == 2);
    /* the painter: scope strip, then the rows */
    strvec_t out = {0};
    mention_paint(&b, 0, NULL, false, 10, 60, &out);
    CHECK(out.n == 3);
    char *plain = out.n ? tui_strip_ansi(out.v[0]) : NULL;
    CHECK(plain && strstr(plain, " SSH "));
    free(plain);
    plain = out.n > 1 ? tui_strip_ansi(out.v[1]) : NULL;
    CHECK(plain && str_starts(plain, "\xe2\x9d\xaf * prod"));
    free(plain);
    strvec_free(&out);
    char *ins = mention_completion_text(b.items.v[0], NULL);
    CHECK_STR(ins, "ssh://prod/ ");
    free(ins);
    mention_snap_free(&a), mention_snap_free(&b);

    /* the editor: Tab walks the scopes before anything is typed, Backspace leaves one, Enter accepts */
    tui_editor_t *ed = tui_editor_new();
    tui_ac_default_t *p = tui_ac_default_new(NULL);
    tui_editor_set_autocomplete(ed, tui_ac_default_provider, p);
    tui_editor_set_mentions(ed, e, NULL, NULL);
    feed(ed, "@");
    CHECK(tui_editor_mention_open(ed));
    feed(ed, "\t");
    check_text(ed, "@");
    CHECK(ed->msnap && ed->msnap->view.scope == MCAT_FILES);
    feed(ed, "\t");
    check_text(ed, "@m:");
    feed(ed, "\x1b[Z"); /* Shift+Tab: back to Files */
    check_text(ed, "@");
    feed(ed, "\x1b[Z"); /* around the start: the last scope */
    check_text(ed, "@ssh:");
    feed(ed, "\x7f");
    check_text(ed, "@");
    CHECK(ed->msnap && ed->msnap->view.scope == MCAT_NONE);
    feed(ed, "ssh:st");
    feed(ed, "\r");
    check_text(ed, "ssh://stage/ ");
    CHECK(!tui_editor_mention_open(ed));
    tui_component_destroy(&ed->base);
    tui_ac_default_free(p);
    mention_engine_free(e);

    /* chips */
    mention_chips_t c;
    mention_url_chips("see git://branch/main, pr://12 and issue://x then mcp://srv/a/b.", NULL, NULL, NULL, &c);
    CHECK(c.n == 3);
    if (c.n == 3) {
        char *l0 = xasprintf("%s main", tui_sym("mention.branch")), *l1 = xasprintf("%s #12", tui_sym("mention.pr"));
        CHECK_STR(c.v[0].label, l0);
        CHECK_STR(c.v[0].url, "git://branch/main");
        CHECK(c.v[0].to - c.v[0].from == strlen("git://branch/main") && c.v[0].match_end == c.v[0].to + 1);
        CHECK_STR(c.v[1].label, l1);
        CHECK_STR(c.v[2].url, "mcp://srv/a/b");
        free(l0), free(l1);
    }
    mention_chips_free(&c);
    mention_url_chips("!ls git://diff", NULL, NULL, NULL, &c);
    CHECK(c.n == 0);
    mention_chips_free(&c);
    /* only unbalanced trailing closers leave the chip (omp c94a106bd2) */
    mention_url_chips("[see git://branch/dev] and git://diff/stash@{0}}.", NULL, NULL, NULL, &c);
    CHECK(c.n == 2);
    if (c.n == 2) {
        CHECK_STR(c.v[0].url, "git://branch/dev");
        CHECK_STR(c.v[1].url, "git://diff/stash@{0}");
    }
    mention_chips_free(&c);
    char *g, *l;
    mention_session_head("\xf0\x9f\xa7\xaa PARK: Fix flaky park tests", &g, &l);
    CHECK_STR(g, "\xf0\x9f\xa7\xaa");
    CHECK_STR(l, "PARK: Fix flaky park tests");
    free(g), free(l);
    mention_session_head("Fix: the parser", &g, &l);
    CHECK_STR(l, "Fix: the parser");
    free(g), free(l);
}

/* ---------- the fullscreen pointer and find bar (tui/fsview.c) ---------- */

static char *g_copied;
static int g_scrolled_to = -1;
static void fsh_copy_t(void *ud, const char *text) {
    free(g_copied);
    g_copied = xstrdup(text);
}
static void fsh_scroll_to_t(void *ud, int top) { g_scrolled_to = top; }

static void test_fsview(void) {
    tui_fsview_host_t h = {0};
    h.copy = fsh_copy_t;
    h.scroll_to = fsh_scroll_to_t;
    tui_fsview_t *v = fsv_new(&h);
    strvec_t doc = {0};
    strvec_push(&doc, " see src/tui/render.c now");
    strvec_push(&doc, "");
    strvec_push(&doc, "\x1b[31m second\x1b[0m row");
    for (int i = 0; i < 20; i++) strvec_push(&doc, "filler");
    fsv_window(v, &doc, (int)doc.n, 0, 10, 10, 40, true, true);
    /* double-click a path word: the joiners keep it whole */
    fsv_mouse(v, 0, 8, 0, false, true);
    fsv_mouse(v, 0, 8, 0, true, true);
    fsv_mouse(v, 0, 8, 0, false, true);
    fsv_mouse(v, 0, 8, 0, true, true);
    CHECK_STR(g_copied, "src/tui/render.c");
    /* drag across rows: middle rows whole, ends cut, each trimmed */
    fsv_reset(v);
    fsv_mouse(v, 0, 5, 0, false, true);
    fsv_mouse(v, 32, 4, 2, false, true);
    fsv_mouse(v, 0, 4, 2, true, true);
    CHECK_STR(g_copied, "src/tui/render.c now\n\n seco"); /* the cell under the pointer is in */
    strvec_t win = {0};
    for (int i = 0; i < 10; i++) strvec_push(&win, doc.v[i]);
    fsv_paint(v, &win);
    CHECK(strstr(win.v[0], "\x1b[7m") != NULL && strstr(win.v[2], "\x1b[7m") != NULL);
    char *lane = tui_strip_ansi(win.v[5]);
    CHECK(str_ends(lane, "\xe2\x94\x82") || str_ends(lane, "\xe2\x94\x83"));
    free(lane);
    strvec_free(&win);
    /* a scrollbar click below the thumb scrolls there */
    fsv_reset(v);
    fsv_mouse(v, 0, 40, 9, false, true);
    CHECK(g_scrolled_to > 0);
    fsv_mouse(v, 0, 40, 9, true, true);
    /* find: words joined by whitespace runs, case-insensitive, across rows */
    fsv_search_begin(v, -1);
    CHECK(fsv_search_open(v));
    tui_key_t k[16];
    size_t n = tui_keys_decode_all("ROW", 3, k, 16);
    int top = 0;
    for (size_t i = 0; i < n; i++) fsv_search_key(v, &k[i], &top), tui_key_free(&k[i]);
    int t2 = fsv_search_reveal(v, &doc, (int)doc.n, -1, 10);
    (void)t2;
    char *bar = fsv_search_bar(v, 60, 10), *pb = tui_strip_ansi(bar);
    CHECK(str_starts(pb, "Find: ROW") && strstr(pb, "1/1"));
    free(bar), free(pb);
    char *hl = fsv_search_highlight(v, 2, doc.v[2]);
    CHECK(strstr(hl, "\x1b[7mrow\x1b[27m") != NULL);
    free(hl);
    n = tui_keys_decode_all("\x1b", 1, k, 16);
    CHECK(n == 1 && fsv_search_key(v, &k[0], &top) == 2 && top == -1);
    tui_key_free(&k[0]);
    CHECK(!fsv_search_open(v));
    fsv_free(v);
    strvec_free(&doc);
    free(g_copied);
    g_copied = NULL;
}


/* ---------- LaTeX math (omp 19.4 text/latex*.ts; expectations from packages/tui/test/text/latex*.test.ts) ---------- */

static bool latex_eq(const char *src, const char *want) {
    char *got = tui_latex_to_unicode(src);
    bool ok = !strcmp(got, want);
    if (!ok) fprintf(stderr, "latex %s\n  got  %s\n  want %s\n", src, got, want);
    free(got);
    return ok;
}

/* latexToBlock rows (trailing blanks trimmed when `trim`), each row stripped of SGR when `strip` */
static bool block_eq(const char *src, bool trim, bool strip, const char *const *want) {
    strvec_t rows = {0};
    tui_latex_to_block(src, &rows);
    size_t n = 0;
    while (want[n]) n++;
    bool ok = rows.n == n;
    for (size_t i = 0; i < rows.n; i++) {
        char *r = strip ? tui_strip_ansi(rows.v[i]) : xstrdup(rows.v[i]);
        size_t l = strlen(r);
        while (trim && l && r[l - 1] == ' ') r[--l] = 0;
        if (ok && strcmp(r, want[i])) ok = false;
        free(rows.v[i]);
        rows.v[i] = r;
    }
    if (!ok) {
        fprintf(stderr, "latex block %s:\n", src);
        for (size_t i = 0; i < rows.n; i++) fprintf(stderr, "  |%s|\n", rows.v[i]);
    }
    strvec_free(&rows);
    return ok;
}

#define RED "\x1b[38;2;255;0;0m"
#define W(...) ((const char *const[]){__VA_ARGS__, NULL})

static void test_latex(void) {
    CHECK(latex_eq("\\textcolor{red}{x}", RED "x\x1b[39m"));
    CHECK(latex_eq("\\textcolor[HTML]{C5FFD6}{x}", "\x1b[38;2;197;255;214mx\x1b[39m"));
    CHECK(latex_eq("\\textcolor[RGB]{128,64,32}{x}", "\x1b[38;2;128;64;32mx\x1b[39m"));
    CHECK(latex_eq("\\textcolor{red!50!blue}{x}", "\x1b[38;2;128;0;128mx\x1b[39m"));
    CHECK(latex_eq("{\\color{red}a {\\color{blue}b} c} d", RED "a \x1b[38;2;0;0;255mb" RED " c\x1b[39m d"));
    CHECK(latex_eq("\\colorbox{yellow}{x}", "\x1b[48;2;255;255;0mx\x1b[49m"));
    CHECK(latex_eq("\\fcolorbox{red}{yellow}{x}", RED "[\x1b[39m\x1b[48;2;255;255;0mx\x1b[49m" RED "]\x1b[39m"));
    char *pr = tui_latex_render_in_text("\\textcolor{red}{alert}"), *pp = tui_strip_ansi(pr);
    CHECK(!strcmp(pp, "alert") && strstr(pr, RED));
    free(pr), free(pp);
    CHECK(latex_eq("\\textbf{\\frac{\\textit{ab}}{c}}", "\x1b[1m(\x1b[3mab\x1b[23m)/c\x1b[22m"));
    CHECK(latex_eq("\\textit{x^{\\textcolor{red}{q}}}", "\x1b[3mx^(" RED "q\x1b[39m)\x1b[23m"));
    CHECK(latex_eq("\\color{red}\\xrightarrow[n]{x}", RED "\xe2\x86\x92\xcb\xa3\xe2\x82\x99\x1b[39m"));
    CHECK(latex_eq("\\begin{pmatrix}\\color{red}a\\end{pmatrix}b", "(" RED "a\x1b[39m)b"));
    CHECK(latex_eq("\\textbf{\\textit{A\\textnormal{B}C}}", "\x1b[1m\x1b[3mA\x1b[22m\x1b[23mB\x1b[1m\x1b[3mC\x1b[22m\x1b[23m"));
    CHECK(latex_eq("\\texttt{x}\\textsf{y}", "xy"));
    CHECK(latex_eq("\\textbf{x}", "\x1b[1mx\x1b[22m") && latex_eq("\\textsl{x}", "\x1b[3mx\x1b[23m") &&
          latex_eq("\\emph{x}", "\x1b[3mx\x1b[23m"));
    char *nb = tui_latex_to_unicode("\\textbf{outer \\textbf{inner} outer}"), *nbp = tui_strip_ansi(nb);
    CHECK(!strcmp(nbp, "outer inner outer") && strstr(nb, "\x1b[22m\x1b[1m outer"));
    free(nb), free(nbp);
    CHECK(latex_eq("\\hat{\\textbf{x}}", "\x1b[1mx\xcc\x82\x1b[22m"));
    CHECK(latex_eq("\\frac{\\textbf{a}}{b}", "\x1b[1ma\x1b[22m/b"));
    CHECK(latex_eq("\\sqrt{\\textbf{x}}", "\xe2\x88\x9a\x1b[1mx\x1b[22m"));
    CHECK(latex_eq("\\boxed{\\textcolor{red}{x}}", "[" RED "x\x1b[39m]"));
    CHECK(latex_eq("\\pmod{\\textbf{x}}", "(mod \x1b[1mx\x1b[22m)"));
    CHECK(latex_eq("x_{\\textit{word}}", "x_(\x1b[3mword\x1b[23m)"));
    CHECK(latex_eq("\\textbf{A\\textmd{B}C}", "\x1b[1mA\x1b[22mB\x1b[1mC\x1b[22m"));
    CHECK(latex_eq("\\textit{A\\textup{B}C}", "\x1b[3mA\x1b[23mB\x1b[3mC\x1b[23m"));
    CHECK(latex_eq("\\subseteqq \\supseteqq \\frac{1}{2} \\alpha \\leq \\gamma",
                   "\xe2\xab\x85 \xe2\xab\x86 \xc2\xbd \xce\xb1 \xe2\x89\xa4 \xce\xb3"));
    CHECK(latex_eq("\\sum_{i=1}^{n} i = \\frac{n(n+1)}{2}",
                   "\xe2\x88\x91\xe1\xb5\xa2\xe2\x82\x8c\xe2\x82\x81\xe2\x81\xbf i = (n(n+1))/2"));
    CHECK(latex_eq("\\mathbb{R}^n \\to \\mathbb{R}", "\xe2\x84\x9d\xe2\x81\xbf \xe2\x86\x92 \xe2\x84\x9d"));
    CHECK(latex_eq("x' + f''(x) \\not\\in \\sqrt[3]{x}", "x\xe2\x80\xb2 + f\xe2\x80\xb3(x) \xe2\x88\x89 \xe2\x88\x9bx"));
    /* renderMathInText */
    char *t = tui_latex_render_in_text("Inline math $E = mc^2$ and $\\alpha + \\beta \\leq \\gamma$ in prose.");
    CHECK_STR(t, "Inline math E = mc\xc2\xb2 and \xce\xb1 + \xce\xb2 \xe2\x89\xa4 \xce\xb3 in prose.");
    free(t);
    t = tui_latex_render_in_text("Also \\(a^2 + b^2 = c^2\\) and $$x_1$$ and \\[y^2\\].");
    CHECK_STR(t, "Also a\xc2\xb2 + b\xc2\xb2 = c\xc2\xb2 and x\xe2\x82\x81 and y\xc2\xb2.");
    free(t);
    t = tui_latex_render_in_text("f(x) =\n\\begin{cases}\n1 & x > 0 \\\\\n0 & x \\le 0\n\\end{cases}");
    CHECK(!strstr(t, "\\begin{cases}") && strstr(t, "f(x) =") && !strstr(t, "f(x) =\n"));
    free(t);
    const char *verb = "\\begin{verbatim}\n\\frac{a}{b}\n\\end{verbatim}";
    t = tui_latex_render_in_text(verb);
    CHECK_STR(t, verb);
    free(t);
    t = tui_latex_render_in_text("I paid \\$5 for it.");
    CHECK_STR(t, "I paid $5 for it.");
    free(t);
    t = tui_latex_render_in_text("Costs $5 and $10 today");
    CHECK_STR(t, "Costs $5 and $10 today");
    free(t);
    { /* mathSpanAt: a closer followed by `{` opens the next `${…}` (template, not math); `${` still opens */
        size_t mb, ml, me;
        const char *tpl = "${a}-${b} costs $x$";
        CHECK(!tui_math_span_at(tpl, strlen(tpl), 0, 0, strlen(tpl), &mb, &ml, &me));
        const char *sup = "${}^{14}$C";
        CHECK(tui_math_span_at(sup, strlen(sup), 0, 0, strlen(sup), &mb, &ml, &me) && ml == 7 && !strncmp(sup + mb, "{}^{14}", 7));
    }
    { /* mathSpanAt: words side by side are prose about the delimiter, not TeX */
        static const char *const cases[][2] = {
            {"only with $$ ig, and unlike streaming, only on $$ closure", NULL},
            {"so $it is$ ok", NULL},
            {"$$ \\text{so on} $$", " \\text{so on} "},
            {"$x and y$", "x and y"},
            {"$$ab + cd$$", "ab + cd"},
        };
        for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
            const char *s = cases[i][0];
            size_t n = strlen(s), at = (size_t)(strchr(s, '$') - s), b, bl, e;
            bool ok = tui_math_span_at(s, n, at, 0, n, &b, &bl, &e);
            CHECK(ok == (cases[i][1] != NULL));
            if (ok && cases[i][1]) CHECK(bl == strlen(cases[i][1]) && !memcmp(s + b, cases[i][1], bl));
        }
    }
    /* latexToBlock */
    CHECK(block_eq("\\frac{1}{2}", false, false, W(" 1 ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", " 2 ")));
    CHECK(block_eq("x = \\frac{a+b}{c}", false, false, W("     a+b ", "x = \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "      c  ")));
    CHECK(block_eq("\\frac{\\frac{a}{b}}{c}", false, false,
                   W("  a  ", " \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80 ", "  b  ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "  c  ")));
    CHECK(block_eq("x^2 + y_1 = 0", false, false, W("x\xc2\xb2 + y\xe2\x82\x81 = 0")));
    CHECK(block_eq("\\begin{equation} x = \\frac{a+b}{c} \\end{equation}", false, false,
                   W("     a+b ", "x = \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "      c  ")));
    CHECK(block_eq("e^{i\\pi} + 1 = 0", true, false, W(" i\xcf\x80", "e   + 1 = 0")));
    CHECK(block_eq("\\begin{bmatrix} a & b \\\\ c & d \\end{bmatrix}", false, false,
                   W("\xe2\x8e\xa1 a  b \xe2\x8e\xa4", "\xe2\x8e\xa2      \xe2\x8e\xa5", "\xe2\x8e\xa3 c  d \xe2\x8e\xa6")));
    CHECK(block_eq("\\begin{pmatrix} a & b & c \\end{pmatrix}", false, false, W("(a  b  c)")));
    CHECK(block_eq("\\frac{\\textcolor{red}{a}}{b}", false, true, W(" a ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", " b ")));
    strvec_t none = {0};
    tui_latex_to_block("   ", &none);
    CHECK(none.n == 0);
    CHECK(block_eq("\\begin{bmatrix} \\frac{1}{2} & x \\\\ y & z \\end{bmatrix}", false, false,
                   W("\xe2\x8e\xa1  1     \xe2\x8e\xa4", "\xe2\x8e\xa2 \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80  x \xe2\x8e\xa5",
                     "\xe2\x8e\xa2  2     \xe2\x8e\xa5", "\xe2\x8e\xa2        \xe2\x8e\xa5", "\xe2\x8e\xa3  y   z \xe2\x8e\xa6")));
    CHECK(block_eq("A = \\begin{bmatrix} a \\\\ b \\end{bmatrix}", false, false,
                   W("    \xe2\x8e\xa1 a \xe2\x8e\xa4", "A = \xe2\x8e\xa2   \xe2\x8e\xa5", "    \xe2\x8e\xa3 b \xe2\x8e\xa6")));
    CHECK(block_eq("\\sum_{i=0}^{n} i^2", false, false, W(" n    ", " \xe2\x88\x91  i\xc2\xb2", "i=0   ")));
    CHECK(block_eq("( \\frac{a}{b} )", false, false,
                   W("\xe2\x8e\x9b   a   \xe2\x8e\x9e", "\xe2\x8e\x9c  \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80  \xe2\x8e\x9f", "\xe2\x8e\x9d   b   \xe2\x8e\xa0")));
    CHECK(block_eq("[0, 1)", false, false, W("[0, 1)")));
    CHECK(block_eq("\\binom{n}{k}", false, false, W("\xe2\x8e\x9b n \xe2\x8e\x9e", "\xe2\x8e\x9c   \xe2\x8e\x9f", "\xe2\x8e\x9d k \xe2\x8e\xa0")));
    CHECK(block_eq("\\begin{gather} a = b \\\\ longer = expression \\end{gather}", false, false,
                   W("       a = b       ", "longer = expression")));
    CHECK(block_eq("a \\\\ b", false, false, W("a", "b")));
    CHECK(block_eq("\\mathbf{\\frac{a}{b}}", false, false, W(" \xf0\x9d\x90\x9a ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", " \xf0\x9d\x90\x9b ")));
    CHECK(block_eq("\\begin{array}{lcr} 1 & 22 & 333 \\\\ aaa & b & c \\end{array}", true, false,
                   W("1    22  333", "", "aaa  b     c")));
    CHECK(block_eq("\\left( \\frac{a+b}{c} \\right)^2", true, false,
                   W("\xe2\x8e\x9b  a+b  \xe2\x8e\x9e\xc2\xb2", "\xe2\x8e\x9c \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80 \xe2\x8e\x9f",
                     "\xe2\x8e\x9d   c   \xe2\x8e\xa0")));
    CHECK(block_eq("e^{\\frac{x}{2}}", true, false, W("  x", " \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "  2", "e")));
    CHECK(block_eq("x + \\underbrace{a+b}_{\\text{sum}}", true, false, W("x + a+b", "    \xe2\x95\xb0\xe2\x94\xac\xe2\x95\xaf", "    sum")));
    CHECK(block_eq("\\overbrace{a+b}^{\\text{sum}} + x", true, false, W("sum", "\xe2\x95\xad\xe2\x94\xb4\xe2\x95\xae", "a+b + x")));
    CHECK(block_eq("\\underbrace{a+b+c}", true, false, W("a+b+c", "\xe2\x95\xb0\xe2\x94\x80\xe2\x94\xac\xe2\x94\x80\xe2\x95\xaf")));
    CHECK(block_eq("\\begin{align} f(x) &= x^2 + 1 \\\\ g(x) &= \\frac{x}{2} \\end{align}", true, false,
                   W("f(x) = x\xc2\xb2 + 1", "        x", "g(x) = \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "        2")));
    CHECK(block_eq("f(x) = \\begin{cases} x & x > 0 \\\\ 0 & \\text{otherwise} \\end{cases}", true, false,
                   W("       \xe2\x8e\xa7 x  x > 0", "f(x) = \xe2\x8e\xa8", "       \xe2\x8e\xa9 0  otherwise")));
    CHECK(block_eq("\\int_a^b f(x) dx", false, false, W("\xe2\x88\xab\xe2\x82\x90\xe1\xb5\x87 f(x) dx")));
    CHECK(block_eq("\\int\\limits_a^b f(x) dx", true, false, W("b", "\xe2\x88\xab f(x) dx", "a")));
    CHECK(block_eq("\\sqrt{x}", true, false, W(" \xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80", "\xe2\x95\xb2\xe2\x94\x82 x")));
    CHECK(block_eq("x^q", true, false, W(" q", "x")) && block_eq("x_q^q", true, false, W(" q", "x", " q")));
    CHECK(block_eq("N_{turns} + 1", true, false, W("N      + 1", " turns")) && block_eq("x_i + y_1", false, false, W("x\xe1\xb5\xa2 + y\xe2\x82\x81")));
    CHECK(block_eq("A \\overset{!}{=} B", true, false, W("  !", "A = B")));
    CHECK(block_eq("\\frac{a}\n{b}", false, false, W(" a ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", " b ")));
    CHECK(block_eq("x^\n\\alpha", false, false, W("x\xe1\xb5\x85")));
    CHECK(block_eq("\\frac\\sqrt{a}{b}", false, false,
                   W("  \xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80 ", " \xe2\x95\xb2\xe2\x94\x82 a ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", "  b   ")));
    CHECK(block_eq("y =\n\\frac{1}{2}", false, false, W("y =", " 1 ", "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", " 2 ")));
    CHECK(block_eq("a\n{b+c}", false, false, W("a  ", "b+c")));
    CHECK(block_eq("\\textcolor{red}{\\sum_{i=1}^n}", true, true, W(" n", " \xe2\x88\x91", "i=1")));
    CHECK(block_eq("\\textsl{\\sqrt[n]{x}}", true, true, W("\xe2\x81\xbf \xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80", " \xe2\x95\xb2\xe2\x94\x82 x")));
}

/* omp 4c0007d573 / 00212a772e: DEC 1007 reported reset is ours, set only while the alternate screen is up */
static void test_alternate_scroll(void) {
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    tui_term_t *tm = tui_term_new(-1, pfd[1]);
    tm->started = true;
    CHECK(str_eq(tui_term_alt_scroll_switch(tm, true), "")); /* not owned yet */
    CHECK(tui_term_handle_response(tm, "\x1b[?1007;2$y", 11));
    CHECK(tm->alt_scroll);
    tui_term_flush(tm);
    char buf[256];
    ssize_t n = read(pfd[0], buf, sizeof buf - 1);
    buf[n > 0 ? n : 0] = 0;
    CHECK(str_eq(buf, "\x1b[?1007h")); /* the alternate screen was up when the reply came */
    tm->mouse_capture = true;
    tm->is_tty = true; /* the mouse modes are written only to a live terminal */
    tui_term_set_mouse_mode(tm, 0); /* mouse reporting off on the alternate screen re-asserts it */
    tm->is_tty = false;
    tui_term_flush(tm);
    n = read(pfd[0], buf, sizeof buf - 1);
    buf[n > 0 ? n : 0] = 0;
    CHECK(strstr(buf, "\x1b[?1007h") != NULL);
    CHECK(str_eq(tui_term_alt_scroll_switch(tm, false), "\x1b[?1007l"));
    tm->alt_scroll = false;
    CHECK(tui_term_handle_response(tm, "\x1b[?1007;1$y", 11)); /* the user's own setting is never touched */
    CHECK(!tm->alt_scroll);
    tm->started = false;
    tui_term_free(tm);
    close(pfd[0]);
    close(pfd[1]);
}

int main(void) {
    test_alternate_scroll();
    test_emoji_forms();
    test_latex();
    test_markdown_look();
    test_markdown_escapes();
    test_popup_window();
    test_ime_safe_box();
    test_agent_colors();
    test_cooked_enter();
    test_pending_bullet();
    test_colorful_markdown();
    test_motion_knobs();
    test_keys();
    test_wp6_editor();
    test_ac_no_file_args();
    test_mentions();
    test_inline_slash();
    test_fsview();
    test_app_keybindings();
    test_kill_ring_jump();
    test_ansi();
    test_theme();
    test_markdown();
    test_setext_one_line();
    test_markdown_html();
    test_rich_blocks();
    test_golden();
    test_editor();
    test_editor_chip_label_completion();
    test_editor_field();
    test_select();
    test_fuzzy_select();
    test_renderer();
    test_renderer_viewport();
    test_renderer_keep_dock();
    test_renderer_ledger();
    test_describe();
    test_describe_final();
    test_renderer_ledger_model();
    test_renderer_release_dock();
    test_renderer_hold_dock();
    test_renderer_fullscreen();
    test_resize_scrollback();
    test_loop();
    tui_theme_set(NULL);
    tui_keybindings_set_global(NULL);
    printf("test_tui: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
