/* test_deck.c - the `<booldeck>` deck in cells (src/ui/forms/swipe_deck.c, swipe_look.c, swipe_faces.c, card_raster.c): against captures of
 * omp (tests/tui/deck.sh record), and omp's own cases (coding-agent/test/ui/forms/swipe-deck.test.tsx). */
#include "ui/forms/swipe_deck.h"

#include "golden.h"
#include "text/regex.h"
#include "tui/keys.h"
#include "tui/symbols.h"

#include <unistd.h>

static int g_fail, g_pass;
#define CHECK(cond, ...)                             \
    do {                                             \
        if (cond) g_pass++;                          \
        else {                                       \
            g_fail++;                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                     \
            printf("\n");                            \
        }                                            \
    } while (0)

static const char DECK[] = "<form><p>Which findings should I fix?</p><input type='hidden' name='run' value='r7'><booldeck yes='Fix' no='Ignore'>"
                           "<card name='n_plus_one'><p>N+1 queries in /orders</p></card><card name='stale_badge'><p>Badge count lags after logout</p></card>"
                           "<card name='flaky'><p>Flaky upload test</p></card></booldeck></form>";

static char *g_sent; /* what the deck gave, NULL: nothing yet */
static int g_released;

static void on_done(void *ud, json_t *data, json_t *notes, bool timed_out) {
    UNUSED(ud), UNUSED(timed_out);
    json_t *all = json_obj();
    json_set(all, "data", data);
    if (notes) json_set(all, "notes", notes);
    free(g_sent);
    g_sent = json_dump(all, 0);
    json_free(all);
}

static void on_release(void *ud) {
    UNUSED(ud);
    g_released++;
}

static deck_t *deck(const char *html, int rows) {
    ui_form_opts_t o = {.term_rows = rows, .done = on_done, .release_keys = on_release};
    free(g_sent);
    g_sent = NULL;
    tui_component_t *c = deck_new(hf_parse(html), &o);
    c->focused = true;
    return (deck_t *)c;
}

static void drop(deck_t *d) {
    d->closed = true; /* nobody waits for a cancel */
    d->base.vt->destroy(&d->base);
}

static bool press(deck_t *d, const char *raw) {
    tui_key_t ks[64];
    size_t n = tui_keys_decode_all(raw, strlen(raw), ks, 64);
    bool taken = true;
    for (size_t i = 0; i < n; i++) {
        taken = d->base.vt->handle_key(&d->base, &ks[i]);
        tui_key_free(&ks[i]);
    }
    return taken;
}

#define RIGHT "\x1b[C"
#define LEFT "\x1b[D"
#define UP "\x1b[A"
#define DOWN "\x1b[B"
#define ESC "\x1b"
#define ALT_H "\x1bh"

/* the rows at the clock `now`, plain */
static char *paint(deck_t *d, int64_t now, bool still) {
    strvec_t rows = {0};
    deck_paint(d, 76, now, still, &rows);
    char *all = strvec_join(&rows, "\n"), *plain = tui_strip_ansi(all);
    strvec_free(&rows);
    free(all);
    return plain;
}

#define SHOWS(now, still, text, want)                                                    \
    do {                                                                                 \
        char *s_ = paint(d, now, still);                                                 \
        CHECK((strstr(s_, text) != NULL) == (want), "%s: %d wanted in\n%s", text, want, s_); \
        free(s_);                                                                        \
    } while (0)

static void golden(deck_t *d, int width, int rows, const char *step) {
    strvec_t got = {0};
    char *path = xasprintf("tests/tui/golden/deck-%dx%d-%s.ansi", width, rows, step);
    deck_paint(d, width, 0, true, &got);
    int bad = golden_diff(path, &got);
    CHECK(bad == 0, "%s: %d rows differ", path, bad);
    strvec_free(&got);
    free(path);
}

/* the steps of tests/tui/deck.sh */
static void test_goldens(void) {
    static const int SIZES[][2] = {{100, 40}, {60, 30}, {24, 30}, {80, 18}};
    char *html = fs_read("tests/tui/fixtures/deck.html", NULL);
    CHECK(html, "no fixture");
    for (size_t i = 0; html && i < ARRAY_LEN(SIZES); i++) {
        int w = SIZES[i][0], h = SIZES[i][1];
        deck_t *d = deck(html, h);
        golden(d, w, h, "open");
        press(d, RIGHT UP "list only \xc3\xbcn\xc3\xaf \xe6\xbc\xa2");
        golden(d, w, h, "note");
        press(d, "\r" LEFT DOWN);
        golden(d, w, h, "revisit");
        press(d, ALT_H);
        golden(d, w, h, "hidden");
        press(d, ALT_H RIGHT "syn");
        golden(d, w, h, "tally");
        drop(d);
    }
    free(html);
}

static void test_answers(void) {
    deck_t *d = deck(DECK, 40);
    CHECK(!press(d, RIGHT "\r") && !g_sent, "sent with cards undecided");
    press(d, "y\x7f" LEFT "s\r");
    CHECK(str_eq(g_sent, "{\"data\":{\"run\":\"r7\",\"n_plus_one\":true,\"stale_badge\":false}}"), "sent %s", g_sent);
    CHECK(deck_tally(d, DECK_YES) == 1 && deck_tally(d, DECK_NO) == 1 && deck_tally(d, DECK_SKIP) == 1, "tally");
    drop(d);
    /* the letters type into an open note; Escape keeps the saved one, a blank save removes one */
    d = deck(DECK, 40);
    press(d, UP "only list ones\r" RIGHT UP "x");
    press(d, ESC);
    press(d, "ky\r" UP "\x7f\r" LEFT UP "needs repro\r\x7fss\r");
    CHECK(str_eq(g_sent, "{\"data\":{\"run\":\"r7\",\"n_plus_one\":true},\"notes\":[{\"name\":\"n_plus_one\",\"question\":\"N+1 queries in /orders\","
                         "\"option\":\"Fix\",\"value\":true,\"text\":\"only list ones\"},{\"name\":\"flaky\",\"question\":\"Flaky upload test\","
                         "\"option\":\"Skip\",\"text\":\"needs repro\"}]}"), "sent %s", g_sent);
    drop(d);
    /* a held key decides one card only; keys the deck does not bind pass */
    d = deck(DECK, 40);
    press(d, "\x1b[1;1:1C\x1b[1;1:2C\x1b[1;1:2C");
    CHECK(d->verdicts[0] == DECK_YES && !d->verdicts[1] && d->current == 1, "current %d", d->current);
    CHECK(!press(d, "x") && !press(d, "\x0f"), "took a key it does not bind");
    /* hidden, only Enter and the key that hid it bring it back; Escape gives the keys to the composer */
    press(d, ALT_H);
    CHECK(d->hidden && !press(d, RIGHT) && d->current == 1, "decided while hidden");
    CHECK(press(d, "\r") && !d->hidden, "still hidden");
    g_released = 0;
    press(d, ESC);
    press(d, "\t");
    CHECK(g_released == 2, "released %d", g_released);
    drop(d);
}

static size_t letters(const char *s, const char *of) {
    size_t n = 0;
    for (; *s; s++) n += strchr(of, *s) != NULL;
    return n;
}

static void test_motion(void) {
    /* the top card is dealt askew, its words broken across rows, and they line up as it settles */
    deck_t *d = deck(DECK, 40);
    char *dealt = paint(d, 1, false), *settled = paint(d, 5001, false), *later = paint(d, 7301, false);
    CHECK(!strstr(dealt, " N+1 queries in /orders "), "%s", dealt);
    CHECK(strstr(settled, " N+1 queries in /orders "), "%s", settled);
    CHECK(letters(dealt, "Nqueries") == letters(settled, "Nqueries"), "letters lost: %zu, %zu", letters(dealt, "Nqueries"), letters(settled, "Nqueries"));
    /* the resting deck sways, its question on one line */
    CHECK(strcmp(settled, later) && strstr(later, " N+1 queries in /orders "), "%s", later);
    free(dealt), free(settled), free(later);
    strvec_t rows = {0};
    int resting = deck_paint(d, 76, 7400, false, &rows);
    /* a decided card flies off stamped while the next one rises */
    press(d, RIGHT);
    int flying = deck_paint(d, 76, 8000, false, &rows), hidden, still = deck_paint(d, 76, 8000, true, &rows);
    SHOWS(8000, false, "FIX", true);
    SHOWS(13000, false, "FIX", false);
    SHOWS(13000, false, " Badge count lags after logout ", true);
    press(d, ALT_H);
    hidden = deck_paint(d, 76, 13000, false, &rows);
    press(d, ALT_H);
    CHECK(resting == 80 && flying == 50 && !still && !hidden, "next frames in %d, %d, %d, %d ms", resting, flying, still, hidden);
    strvec_free(&rows);
    /* and back over the deck with its stamp */
    press(d, "\x7f");
    SHOWS(13000, false, " Badge count lags after logout ", true);
    SHOWS(13300, false, "FIX", true);
    SHOWS(18000, false, "FIX", true);
    SHOWS(18000, false, " N+1 queries in /orders ", true);
    SHOWS(18000, false, " Badge count lags after logout ", false);
    drop(d);
    d = deck(DECK, 40);
    char *a = paint(d, 1, true), *b = paint(d, 7300, true);
    CHECK(!strcmp(a, b), "moves without motion");
    free(a), free(b);
    drop(d);
}

/* any size, any content: no row is wider than the terminal, and nothing outside the faces is touched (ASan) */
static void test_extremes(void) {
    static const char HTML[] = "<form><p>\xe6\xbc\xa2\xe5\xad\x97</p><booldeck yes='\xc3\xbc\xc3\x9f \xd0\xb6' no='A very long label for this side of the card, truly'>"
                               "<card name=a><p>\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb e\xcc\x81 \xe6\xbc\xa2\xe5\xad\x97\xe6\xbc\xa2\xe5\xad\x97</p><img src='data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7'></card>"
                               "<card name=b></card><card name=c><img src='nope.png' alt='gone'><ol><li>x<li></ol><pre>\ta\x1b[31mb\n\n</pre></card></booldeck></form>";
    for (int width = 1; width < 90; width += width < 30 ? 1 : 7)
        for (int height = 1; height < 60; height += height < 12 ? 1 : 9) {
            deck_t *d = deck(HTML, height);
            strvec_t rows = {0};
            for (int step = 0; step < 6; step++) {
                deck_paint(d, width, 100 + step * 130, false, &rows);
                press(d, step == 0 ? RIGHT : step == 1 ? DOWN : step == 2 ? LEFT : step == 3 ? UP "\xe6\xbc\xa2\xe5\xad\x97 note" : step == 4 ? "\r" RIGHT : "l");
            }
            for (size_t i = 0; i < rows.n; i++)
                if (tui_visible_width(rows.v[i]) > width) {
                    CHECK(false, "%dx%d: %d cells: %s", width, height, tui_visible_width(rows.v[i]), rows.v[i]);
                    break;
                }
            strvec_free(&rows);
            drop(d);
        }
    deck_t *d = deck(HTML, 40);
    press(d, RIGHT DOWN);
    SHOWS(0, true, "\xc3\x9cSS \xd0\x96", true); /* the stamp's toUpperCase() */
    press(d, "sss");
    SHOWS(0, true, "gone \xe2\x80\x94 couldn't load", false); /* the tally */
    drop(d);
}

int main(void) {
    const char *td = getenv("TMPDIR");
    char *dir = xasprintf("%s/omc-deck-XXXXXX", td && *td ? td : "/tmp"), *err = NULL;
    if (mkdtemp(dir)) {
        setenv("HOME", dir, 1);
        setenv("OMC_CODING_AGENT_DIR", dir, 1);
    }
    tui_theme_t *th = tui_theme_load("titanium", TUI_COLOR_TRUECOLOR, &err);
    CHECK(th, "%s", err);
    if (th) tui_theme_set(th);
    test_goldens();
    test_answers();
    test_motion();
    test_extremes();
    rmdir(dir);
    free(dir), free(g_sent), free(err);
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
