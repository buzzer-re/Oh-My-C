/* test_host.c - what stands between omc's drawn components and a Tern terminal: rows as `rows` and `image` nodes
 * (tui/native/rows.c), the terminal's symbol preset, and the host's choice of a renderer over a pty (tui/host.c). Whole
 * sessions run in tests/e2e/native_tui.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* posix_openpt */
#endif
#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/native/backend.h"
#include "tui/native/rows.h"
#include "tui/render.h"
#include "tui/symbols.h"
#include "tui/termcaps.h"

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, "" __VA_ARGS__);                                                                           \
            fputc('\n', stderr);                                                                                       \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* ---------- rows ---------- */

static void row(const char *in, int width, const char *want, bool shows) {
    strvec_t v = {0};
    strvec_push(&v, in);
    bool any = tsp_rows_clean(&v, width);
    CHECK(strcmp(v.v[0], want) == 0, "`%s` became `%s`", in, v.v[0]);
    CHECK(any == shows, "`%s` %s", in, any ? "shows" : "shows nothing");
    strvec_free(&v);
}

static void test_rows(void) {
    row("plain", 10, "plain", true);
    row("over the edge", 4, "over\x1b[0m", true);
    row("a\nb", 10, "a b", true);
    /* what a row leaves open ends with it */
    row("\x1b[1mbold", 10, "\x1b[1mbold\x1b[0m", true);
    row("\x1b[1mbold\x1b[0m", 10, "\x1b[1mbold\x1b[0m", true);
    /* the caret: the next character in reverse, past the styles before it and with its combining marks; a blank at the end */
    row("ab" TUI_CURSOR_MARKER "cd", 10, "ab\x1b[7mc\x1b[27md\x1b[0m", true);
    row(TUI_CURSOR_MARKER "\x1b[2mghost", 10, "\x1b[2m\x1b[7mg\x1b[27mhost\x1b[0m", true);
    row(TUI_CURSOR_MARKER "e\xcc\x81x", 10, "\x1b[7me\xcc\x81\x1b[27mx\x1b[0m", true);
    row("ab" TUI_CURSOR_MARKER, 10, "ab\x1b[7m \x1b[27m\x1b[0m", true);
    /* a component that draws its caret itself keeps it */
    row("a" TUI_CURSOR_MARKER "\x1b[7mb\x1b[0m", 10, "a\x1b[7mb\x1b[0m", true);
    /* nothing to see, but a background is */
    row("  ", 10, "  ", false);
    row("", 10, "", false);
    row(" \x1b[0m", 10, " \x1b[0m", false);
    row("\x1b[48;5;1m  ", 10, "\x1b[48;5;1m  \x1b[0m", true);
}

static void test_images(void) {
    static const unsigned char GIF[] = "GIF89a\x02\0\x03\0\x80\0\0\0\0\0\xff\xff\xff,\0\0\0\0\x02\0\x03\0\0\x02\x02\x84\x51\0;";
    char *b64 = base64_encode(GIF, sizeof GIF - 1);
    strvec_t rows = {0};
    strvec_push(&rows, "above");
    strvec_push(&rows, "");
    tui_image_set_native(true);
    tui_image_render(b64, "image/gif", "k", "a;b\n", 40, NULL, "", &rows);
    strvec_push(&rows, "below");
    CHECK(rows.n == 4 && tui_is_image_line(rows.v[2]) && !tui_is_image_line(rows.v[0]), "one row stands for the image");
    CHECK(tsp_rows_clean(&rows, 40) && tsp_rows_have_images(&rows), "images are found");
    tui_node_t *col = tui_node_new("col");
    tui_node_set_bool(col, "hidden", true);
    tsp_rows_describe(col, &rows, 40);
    CHECK(tui_node_count(col) == 3 && tui_node_hidden(col), "%zu children", tui_node_count(col));
    const tui_node_t *im = tui_node_at(col, 1), *text = tui_node_at(col, 0);
    CHECK(strcmp(tui_node_kind(im), "image") == 0 && tui_node_canvas_of(text), "an image between two canvases");
    const json_t *p = tui_node_props(im);
    CHECK(json_get_int(p, "w", 0) == 2 && json_get_int(p, "h", 0) == 3 && str_eq(json_get_str(p, "alt"), "a;b "), "alt `%s`", json_get_str(p, "alt"));
    CHECK(json_get_str(p, "blob") && strlen(json_get_str(p, "blob")) == 64, "a blob");
    CHECK(json_get_int(tui_node_props(text), "cols", 0) == 40, "the canvas names its width");
    /* described again without the image: the same node goes on */
    uint64_t id = tui_node_id(text);
    rows.n = 3;
    char *image = rows.v[2];
    rows.v[2] = rows.v[3];
    rows.v[3] = image;
    tsp_rows_describe(col, &rows, 40);
    CHECK(tui_node_count(col) == 1 && tui_node_id(tui_node_at(col, 0)) == id, "%zu children", tui_node_count(col));
    rows.n = 4;
    strvec_free(&rows);
    tui_node_unref(col);
    tui_image_set_native(false);
    CHECK(tui_image_protocol() != TUI_IMG_NATIVE, "cells again");
    free(b64);
}

static void test_preset(void) {
    const char *dot = tui_sym_in("nerd", "icon.model"), *plain = tui_sym_in("ascii", "icon.model");
    CHECK(tui_sym_set_preset("ascii") && str_eq(tui_sym("icon.model"), plain), "ascii");
    tui_sym_set_terminal_preset("nerd");
    CHECK(str_eq(tui_sym("icon.model"), dot), "the terminal's own");
    CHECK(tui_sym_set_preset("unicode") && !tui_sym_set_preset("no such") && str_eq(tui_sym_preset(), "nerd"), "a setting does not undo it");
    tui_sym_set_terminal_preset(NULL);
    CHECK(str_eq(tui_sym_preset(), "unicode"), "the setting is back: %s", tui_sym_preset());
}

static void test_wake(void) {
    setenv("TERN_HIBERNATE_RESUME", "1", 1);
    tui_capture_hibernation_wake();
    CHECK(!getenv("TERN_HIBERNATE_RESUME"), "no child sees it");
    CHECK(tui_take_hibernation_wake() && !tui_take_hibernation_wake(), "only the first taker was woken");
    setenv("TERN_HIBERNATE_RESUME", "0", 1);
    tui_capture_hibernation_wake();
    CHECK(!tui_take_hibernation_wake() && !getenv("TERN_HIBERNATE_RESUME"), "not woken");
}

/* ---------- the renderer, over a pty ---------- */

#ifndef _WIN32
typedef struct {
    int fd;
    const char *answer; /* written once the program asked for the cursor's row, its last probe that matters */
    sb_t got;
    pthread_mutex_t mu;
} terminal_t;

static void *terminal_main(void *ud) {
    terminal_t *t = ud;
    char buf[4096];
    bool answered = false;
    for (;;) {
        ssize_t n = read(t->fd, buf, sizeof buf);
        if (n <= 0) return NULL;
        pthread_mutex_lock(&t->mu);
        sb_appendn(&t->got, buf, (size_t)n);
        bool ask = !answered && strstr(t->got.s, "\x1b[6n");
        pthread_mutex_unlock(&t->mu);
        if (!ask) continue;
        answered = true;
        for (size_t at = 0, len = strlen(t->answer); at < len;) {
            ssize_t w = write(t->fd, t->answer + at, len - at);
            if (w <= 0) return NULL;
            at += (size_t)w;
        }
    }
}

static bool wrote(terminal_t *t, const char *s) {
    pthread_mutex_lock(&t->mu);
    bool yes = t->got.len && strstr(t->got.s, s);
    pthread_mutex_unlock(&t->mu);
    return yes;
}

static sb_t g_keys;
static int g_changes;

static bool take_key(tui_t *t, const tui_key_t *k, void *ud) {
    if (tui_key_text(k)) sb_append(&g_keys, tui_key_text(k));
    return true;
}
static void changed(void *ud) { g_changes++; }

/* starts a UI on a terminal that answers `answer`; `check` looks at it after its first rounds */
static void on_terminal(const char *program, const char *answer, void (*check)(tui_t *t, terminal_t *term)) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0, "a pty");
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    terminal_t term = {.fd = master, .answer = answer, .mu = PTHREAD_MUTEX_INITIALIZER};
    pthread_t th;
    pthread_create(&th, NULL, terminal_main, &term);
    setenv("TERM_PROGRAM", program, 1);
    sb_clear(&g_keys);
    g_changes = 0;
    tui_term_t *tm = tui_term_new(slave, slave);
    tui_term_set_size(tm, 40, 10);
    tui_t *t = tui_new(tm);
    tui_container_add(tui_root(t), &tui_text_new("the first line", 0, 0)->base);
    tui_set_key_hook(t, take_key, NULL);
    tui_set_host(t, &(tui_host_opts_t){.title = "omp", .role = "omp.session", .dark = true, .on_change = changed});
    tui_start(t);
    for (int i = 0; i < 5; i++) tui_run_once(t, 20);
    check(t, &term);
    tui_free(t);
    close(slave);
    pthread_join(th, NULL);
    close(master);
    sb_free(&term.got);
}

/* Tern's hello reply is longer than any other reply to the probes, and comes ahead of the cursor's row */
#define FILL "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
#define HELLO(v) "\x1b_tsp;r;{\"r\":\"hello\",\"v\":" #v ",\"term\":\"tern\",\"kinds\":[\"rows\",\"col\",\"" FILL FILL FILL FILL FILL FILL FILL FILL FILL FILL \
                 "\"],\"features\":[],\"apc\":65536,\"credits\":2,\"cols\":40}\x1b\\"

static void drawn_natively(tui_t *t, terminal_t *term) {
    CHECK(tui_native_rendering() && g_changes == 1, "native, told %d times", g_changes);
    CHECK(wrote(term, "tsp;o;") && wrote(term, "tsp;f;") && wrote(term, "the first line"), "no frame");
    CHECK(!wrote(term, "\x1b[?2026h") && !wrote(term, "\x1b[K"), "cells were drawn");
    CHECK(str_eq(g_keys.s, "ab"), "keys typed meanwhile: %s", g_keys.s);
    CHECK(!wrote(term, "tsp;x;"), "closed");
    tui_shutdown(t);
    CHECK(!tui_native_rendering(), "still native");
    usleep(50000);
    CHECK(wrote(term, "tsp;x;{\"id\":\"s:"), "not closed");
}

static void drawn_as_cells(tui_t *t, terminal_t *term) {
    CHECK(!tui_native_rendering(), "native");
    CHECK(!wrote(term, "tsp;o;"), "a surface was opened");
    CHECK(tui_frame_row_at(t, 5) == 0 && tui_frame_row_at(t, 4) == -1, "the first row is on screen row 5, not where %d is", tui_frame_row_at(t, 1));
    CHECK(str_eq(g_keys.s, "ab"), "keys typed meanwhile: %s", g_keys.s ? g_keys.s : "");
}

static void test_choice(void) {
    static const char *const CLEAR[] = {"TMUX", "STY", "ZELLIJ", "HERDR_ENV", "CMUX_WORKSPACE_ID", "PI_TUI_NATIVE", "TERN_TSP", "DEVENV_RELOAD_FILE"};
    for (size_t i = 0; i < ARRAY_LEN(CLEAR); i++) unsetenv(CLEAR[i]);
    setenv("TERM", "xterm-256color", 1);
    on_terminal("tern", "a" HELLO(1) "b\x1b[?62c\x1b[5;1R", drawn_natively);
    on_terminal("other", "a" HELLO(1) "\x1b[?62c\x1b[5;1Rb", drawn_natively);
    /* cells start where the cursor is, however much came before its report */
    on_terminal("other", "a" HELLO(2) "b\x1b[?62c\x1b[5;1R", drawn_as_cells);
    on_terminal("tern", "ab\x1b[?62c\x1b[5;1R" HELLO(1), drawn_as_cells);
}
#endif

int main(void) {
    test_rows();
    test_images();
    test_preset();
    test_wake();
#ifndef _WIN32
    test_choice();
    sb_free(&g_keys);
#endif
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else printf("test_host: ok\n");
    return failures != 0;
}
