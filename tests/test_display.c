/* WP-29 rich rendering and display options: terminal image protocols (Kitty transmit / placement / Unicode
 * placeholders, iTerm2, SIXEL encoder round trip), image fit and fallback text, the tui.hyperlinks policy,
 * the image-protocol resolution and terminal replies, the cache-miss marker and the generation-rate meter.
 * Expected escape shapes are omp v18.14.2's (captured under `script` with PI_FORCE_IMAGE_PROTOCOL). */
#include "coding/reqtrace.h"
#include "coding/tokrate.h"
#include "img/img.h"
#include "tui/termcaps.h"
#include "tui/wtcell.h"
#include "ui/ui.h"
#include "tui/theme.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

static bool eq_free(char *got, const char *want) {
    bool ok = got && want && !strcmp(got, want);
    if (!ok) fprintf(stderr, "  got  [%s]\n  want [%s]\n", got ? got : "(null)", want);
    free(got);
    return ok;
}

static const char *ENV_KEYS[] = {"KITTY_WINDOW_ID", "GHOSTTY_RESOURCES_DIR", "WEZTERM_PANE", "ITERM_SESSION_ID", "VSCODE_PID",
                                 "ALACRITTY_WINDOW_ID", "TERM_PROGRAM", "TERM_PROGRAM_VERSION", "LC_TERMINAL", "TERM",
                                 "TMUX", "TMUX_PANE", "STY", "HERDR_ENV", "PI_NO_HYPERLINKS", "PI_FORCE_HYPERLINKS",
                                 "PASEO_TERMINAL_ID", "PI_FORCE_IMAGE_PROTOCOL", "PI_KITTY_PLACEHOLDERS",
                                 "PI_NO_KITTY_PLACEHOLDERS", "ZELLIJ"};
static void clear_env(void) {
    for (size_t i = 0; i < sizeof ENV_KEYS / sizeof *ENV_KEYS; i++) unsetenv(ENV_KEYS[i]);
}

/* ---- a minimal SIXEL decoder (raster attributes, RGB palette, runs, $ and -) for the round trip ---- */
typedef struct {
    int w, h;
    int *px; /* palette index, -1 transparent */
    int pal[256][3];
} sixel_img_t;

static bool sixel_decode(const char *s, sixel_img_t *o) {
    memset(o, 0, sizeof *o);
    const char *p = strchr(s, 'q');
    if (!p || p[1] != '"') return false;
    p += 2;
    int pan, pad;
    if (sscanf(p, "%d;%d;%d;%d", &pan, &pad, &o->w, &o->h) != 4) return false;
    o->px = malloc(sizeof(int) * (size_t)o->w * (size_t)o->h);
    for (int i = 0; i < o->w * o->h; i++) o->px[i] = -1;
    while (*p && *p != '#' && *p != '-' && *p != '!' && !(*p >= '?' && *p <= '~')) p++;
    int x = 0, y = 0, color = 0;
    while (*p && *p != '\x1b') {
        if (*p == '#') {
            int c = (int)strtol(p + 1, (char **)&p, 10);
            if (*p == ';') {
                int kind, r, g, b;
                sscanf(p, ";%d;%d;%d;%d", &kind, &r, &g, &b);
                o->pal[c][0] = r, o->pal[c][1] = g, o->pal[c][2] = b;
                while (*p == ';' || isdigit((unsigned char)*p)) p++;
            }
            color = c;
        } else if (*p == '$') {
            x = 0, p++;
        } else if (*p == '-') {
            x = 0, y += 6, p++;
        } else {
            int count = 1;
            if (*p == '!') count = (int)strtol(p + 1, (char **)&p, 10);
            int bits = *p++ - 63;
            for (int k = 0; k < count; k++, x++)
                for (int b = 0; b < 6; b++)
                    if ((bits >> b) & 1 && x < o->w && y + b < o->h) o->px[(y + b) * o->w + x] = color;
        }
    }
    return true;
}

static void test_images(void) {
    clear_env();
    /* fitImage: 48x24 px into 98 columns x 20 rows */
    tui_image_box_t b = tui_image_fit(48, 24, 98, 20, 9, 18, 9, 18);
    CHECK(b.cols == 80 && b.rows == 20);
    b = tui_image_fit(48, 24, 98, 20, 16, 32, 16, 32);
    CHECK(b.cols == 80 && b.rows == 20);
    b = tui_image_fit(48, 24, 0, 0, 9, 18, 9, 18);
    CHECK(b.cols == 6 && b.rows == 2 && b.w_px == 48 && b.h_px == 24);
    /* the width shrinks to whole columns and the height with it (omp 19.4.11 encoders.test.ts) */
    b = tui_image_fit(95, 200, 80, 5, 10, 20, 10, 20);
    CHECK(b.cols == 4 && b.rows == 5 && b.w_px == 40 && b.h_px == 84);
    /* laid out in displayed 16x20 cells, rasters in the 10x20 cells the terminal stretches to them */
    b = tui_image_fit(160, 160, 0, 0, 16, 20, 10, 20);
    CHECK(b.cols == 10 && b.rows == 8 && b.w_px == 100 && b.h_px == 160);
    b = tui_image_fit(100, 100, 10, 8, 16, 20, 10, 20);
    CHECK(b.cols == 10 && b.rows == 8 && b.w_px == 100 && b.h_px == 160);
    b = tui_image_fit(100, 100, 20, 5, 16, 20, 10, 20);
    CHECK(b.cols == 6 && b.rows == 5 && b.w_px == 60 && b.h_px == 96);
    /* an exact fit keeps its cells */
    b = tui_image_fit(90, 36, 0, 0, 9, 18, 9, 18);
    CHECK(b.cols == 10 && b.rows == 2);
    CHECK(eq_free(tui_image_fallback("image/png", 48, 24, NULL), "[Image: [image/png] 48x24]"));
    CHECK(eq_free(tui_image_fallback("image/jpeg", 0, 0, "a.jpg"), "[Image: a.jpg [image/jpeg]]"));
    tui_image_opts_t o = tui_image_default_opts(40, 100, 20);
    CHECK(o.max_cols == 100 && o.max_rows == 20);
    o = tui_image_default_opts(20, 100, 20);
    CHECK(o.max_rows == 12);
    o = tui_image_default_opts(40, 100, 0);
    CHECK(o.max_rows == 24);

    /* Kitty: transmit (chunked past 4096), direct placement, delete-all, placeholder grid */
    CHECK(eq_free(tui_kitty_transmit("QUJD", 7), "\x1b_Ga=t,f=100,q=2,i=7;QUJD\x1b\\"));
    char big[5001];
    memset(big, 'A', 5000);
    big[5000] = 0;
    char *tx = tui_kitty_transmit(big, 9);
    CHECK(str_starts(tx, "\x1b_Ga=t,f=100,q=2,i=9,m=1;AAAA"));
    CHECK(strstr(tx, "\x1b\\\x1b_Gq=2,m=0;AAAA") != NULL);
    free(tx);
    CHECK(eq_free(tui_kitty_placement(7, 1, 80, 20), "\x1b_Ga=p,q=2,C=1,i=7,p=1,c=80,r=20\x1b\\"));
    CHECK(eq_free(tui_kitty_encode("QUJD", 4, 2), "\x1b_Ga=T,f=100,q=2,C=1,c=4,r=2;QUJD\x1b\\"));
    CHECK(eq_free(tui_kitty_delete_all(), "\x1b_Ga=d,d=A,q=2\x1b\\"));
    strvec_t g = {0};
    tui_kitty_placeholder_lines(0x010203, 0x010203, 2, 2, &g);
    CHECK(g.n == 2);
    CHECK(g.n == 2 && !strcmp(g.v[0], "\x1b_Ga=p,U=1,q=2,i=66051,p=66051,c=2,r=2\x1b\\\x1b[38;2;1;2;3m\x1b[58:2::1:2:3m"
                                      "\xf4\x8e\xbb\xae\xcc\x85\xcc\x85\xf4\x8e\xbb\xae\xcc\x85\xcc\x8d\x1b[39;59m"));
    CHECK(g.n == 2 && !strcmp(g.v[1], "\x1b[38;2;1;2;3m\x1b[58:2::1:2:3m\xf4\x8e\xbb\xae\xcc\x8d\xcc\x85\xf4\x8e\xbb\xae\xcc\x8d"
                                      "\xcc\x8d\x1b[39;59m"));
    CHECK(g.n == 2 && tui_visible_width(g.v[1]) == 2);
    strvec_free(&g);
    /* inside tmux the APC rides the DCS passthrough envelope */
    setenv("TMUX", "/tmp/x,1,0", 1);
    CHECK(eq_free(tui_kitty_placement(7, 1, 2, 2), "\x1bPtmux;\x1b\x1b_Ga=p,q=2,C=1,i=7,p=1,c=2,r=2\x1b\x1b\\\x1b\\"));
    unsetenv("TMUX");

    CHECK(eq_free(tui_iterm2_encode("QUJD", 80, 20, true), "\x1b]1337;File=inline=1;width=80;height=20:QUJD\a"));

    /* SIXEL: a 12x12 image, left half red, right half blue; header, bands and pixels survive a decode */
    img_t im;
    CHECK(img_alloc(&im, 12, 12) == 0);
    for (int y = 0; y < 12; y++)
        for (int x = 0; x < 12; x++) {
            uint8_t *p = im.px + (y * 12 + x) * 4;
            p[0] = x < 6 ? 255 : 0, p[1] = 0, p[2] = x < 6 ? 0 : 255, p[3] = 255;
        }
    size_t pl = 0;
    uint8_t *png = img_png_encode(&im, -1, &pl);
    char *six = tui_sixel_encode(png, pl, 12, 12, 0);
    CHECK(six && str_starts(six, "\x1bP9;1;0q\"1;1;12;12#0;2;"));
    CHECK(six && str_ends(six, "$-\x1b\\"));
    sixel_img_t d;
    if (six && sixel_decode(six, &d)) {
        CHECK(d.w == 12 && d.h == 12);
        int l = d.px[0], rr = d.px[11];
        CHECK(l >= 0 && rr >= 0 && d.pal[l][0] == 100 && d.pal[l][2] == 0 && d.pal[rr][2] == 100 && d.pal[rr][0] == 0);
        bool full = true;
        for (int i = 0; i < 144; i++) full &= d.px[i] >= 0;
        CHECK(full);
        free(d.px);
    } else CHECK(false);
    free(six);
    /* a 7 px tall image keeps whole 6 px bands only (band_rows) */
    six = tui_sixel_encode(png, pl, 12, 7, 0);
    CHECK(six && str_starts(six, "\x1bP9;1;0q\"1;1;12;6#"));
    free(six);
    free(png);
    img_free(&im);
    CHECK(eq_free(tui_sixel_ensure_raster_width(xstrdup("\x1bP9;1;0q\"1;1;5;12#0;2;0;0;0-#0~\x1b\\")),
                  "\x1bP9;1;0q\"1;1;5;12#0;2;0;0;0!5?$-#0~\x1b\\"));
    CHECK(eq_free(tui_sixel_ensure_raster_width(xstrdup("\x1bP9;1;0q\"1;1;5;6#0;2;0;0;0#0~$-\x1b\\")),
                  "\x1bP9;1;0q\"1;1;5;6#0;2;0;0;0#0~$-\x1b\\"));

    /* image lines and the placement lift */
    tui_set_image_protocol(TUI_IMG_KITTY);
    CHECK(tui_is_image_line("\x1b" "7\x1b[19A\x1b_Ga=p,q=2,C=1,i=1\x1b\\\x1b" "8"));
    CHECK(tui_is_image_line("\x1b[38;2;1;2;3m\xf4\x8e\xbb\xae\xcc\x85"));
    CHECK(!tui_is_image_line("plain \x1b[1mtext"));
    CHECK(tui_image_lift("\x1b" "7\x1b[19A\x1b_G") == 19 && tui_image_lift("abc") == 0);
    tui_set_image_protocol(TUI_IMG_SIXEL);
    CHECK(tui_is_image_line("\x1bP9;1;0q\"1;1;2;6#0~\x1b\\"));
    tui_set_image_protocol(TUI_IMG_ITERM2);
    CHECK(tui_is_image_line("\x1b]1337;File=inline=1:QQ\a"));
    tui_set_image_protocol(TUI_IMG_NONE);
    CHECK(!tui_is_image_line("\x1b]1337;File=inline=1:QQ\a"));
    /* without a protocol an image renders its fallback text */
    strvec_t rows = {0};
    tui_image_render("iVBORw0KGgo=", "image/png", "k", NULL, 80, NULL, "", &rows);
    CHECK(rows.n == 1 && !strcmp(rows.v[0], "[Image: [image/png]]"));
    strvec_free(&rows);
}

/* omp 3aa0569c83 italicsDefault: screen* terminfo draws SGR 3 as reverse video */
static void test_italics(void) {
    unsetenv("TMUX");
    unsetenv("STY");
    unsetenv("BYOBU_TERM");
    setenv("TERM", "xterm-256color", 1);
    CHECK(tui_italics_detect());
    setenv("TERM", "screen-256color", 1);
    CHECK(!tui_italics_detect());
    setenv("TERM", "screen", 1);
    CHECK(!tui_italics_detect());
    setenv("TERM", "screenx", 1);
    CHECK(tui_italics_detect());
    setenv("TERM", "tmux-256color", 1);
    CHECK(tui_italics_detect());
    setenv("BYOBU_TERM", "screen-256color", 1);
    CHECK(tui_italics_detect()); /* BYOBU_TERM counts only inside tmux/screen */
    setenv("TMUX", "/tmp/x,1,0", 1);
    CHECK(!tui_italics_detect());
    unsetenv("TMUX");
    unsetenv("BYOBU_TERM");
    unsetenv("TERM");
    tui_set_italics(false);
    char *s = tui_italic("x");
    CHECK(!strcmp(s, "x"));
    free(s);
    tui_set_italics(true);
    s = tui_italic("x");
    CHECK(!strcmp(s, "\x1b[3mx\x1b[23m"));
    free(s);
}

static void test_protocols(void) {
    clear_env();
    CHECK(tui_resolve_image_protocol("kitty", true) == TUI_IMG_KITTY);
    CHECK(tui_resolve_image_protocol("rex", false) == TUI_IMG_KITTY); /* omp c76e737a: Kitty transport, other caps stay unassumed */
    CHECK(tui_hyperlinks_detect("rex")); /* omp 5d7135364c: Rex renders OSC 8 links */
    CHECK(tui_resolve_image_protocol("ghostty", false) == TUI_IMG_KITTY);
    CHECK(tui_resolve_image_protocol("iterm2", true) == TUI_IMG_ITERM2);
#ifdef _WIN32
    CHECK(tui_resolve_image_protocol("warp", true) == TUI_IMG_NONE);
#else
    if (!getenv("WSL_DISTRO_NAME") && !getenv("WSL_INTEROP")) /* omp 8db89d5b52: Warp draws iTerm2 images */
        CHECK(tui_resolve_image_protocol("warp", true) == TUI_IMG_ITERM2);
#endif
    CHECK(tui_resolve_image_protocol("vscode", true) == TUI_IMG_NONE);
    CHECK(tui_resolve_image_protocol("base", true) == TUI_IMG_NONE);
    setenv("TERM", "xterm-ghostty", 1);
    CHECK(tui_resolve_image_protocol("base", true) == TUI_IMG_KITTY);
    CHECK(tui_resolve_image_protocol("base", false) == TUI_IMG_NONE);
    unsetenv("TERM");
    setenv("PASEO_TERMINAL_ID", "1", 1);
    CHECK(tui_resolve_image_protocol("kitty", true) == TUI_IMG_NONE);
    unsetenv("PASEO_TERMINAL_ID");
    CHECK(tui_kitty_placeholders_detect("kitty") && tui_kitty_placeholders_detect("ghostty"));
    CHECK(!tui_kitty_placeholders_detect("wezterm"));
    setenv("PI_NO_KITTY_PLACEHOLDERS", "1", 1);
    CHECK(!tui_kitty_placeholders_detect("kitty"));
    unsetenv("PI_NO_KITTY_PLACEHOLDERS");
    setenv("PI_KITTY_PLACEHOLDERS", "1", 1);
    CHECK(tui_kitty_placeholders_detect("wezterm"));
    unsetenv("PI_KITTY_PLACEHOLDERS");

    /* terminal replies: cell size, SIXEL attribute in DA1 */
    bool changed = false;
    tui_set_image_protocol(TUI_IMG_KITTY);
    CHECK(tui_termcaps_response("\x1b[6;32;16t", 11, &changed) && changed);
    int w, h;
    tui_cell_dims(&w, &h);
    CHECK(w == 16 && h == 32);
    CHECK(tui_termcaps_response("\x1b[48;40;100;800;900t", 20, &changed));
    tui_cell_dims(&w, &h);
    CHECK(w == 9 && h == 20);
    tui_set_image_protocol(TUI_IMG_NONE);
    CHECK(!tui_termcaps_response("\x1b[?1;2;4c", 9, &changed) && changed && tui_image_protocol() == TUI_IMG_SIXEL);
    tui_set_image_protocol(TUI_IMG_NONE);
    CHECK(!tui_termcaps_response("\x1b[?1;2c", 7, &changed) && !changed && tui_image_protocol() == TUI_IMG_NONE);
    CHECK(tui_termcaps_response("\x1b[?2;0;1000;1000S", 17, &changed) && changed && tui_image_protocol() == TUI_IMG_SIXEL);
    tui_set_image_protocol(TUI_IMG_NONE);
}

static void test_hyperlinks(void) {
    clear_env();
    CHECK(tui_hyperlinks_detect("kitty") && tui_hyperlinks_detect("vscode"));
    CHECK(!tui_hyperlinks_detect("warp") && !tui_hyperlinks_detect("base"));
    setenv("STY", "1.pts", 1);
    CHECK(!tui_hyperlinks_detect("kitty"));
    unsetenv("STY");
    setenv("TMUX", "/tmp/x", 1);
    setenv("TERM_PROGRAM", "tmux", 1);
    setenv("TERM_PROGRAM_VERSION", "3.4", 1);
    CHECK(tui_hyperlinks_detect("kitty"));
    setenv("TERM_PROGRAM_VERSION", "3.3a", 1);
    CHECK(!tui_hyperlinks_detect("kitty"));
    clear_env();
    setenv("TERM", "screen-256color", 1);
    CHECK(!tui_hyperlinks_detect("kitty"));
    setenv("PI_FORCE_HYPERLINKS", "1", 1);
    CHECK(tui_hyperlinks_detect("base"));
    setenv("PI_NO_HYPERLINKS", "1", 1);
    CHECK(!tui_hyperlinks_detect("kitty"));
    clear_env();
    tui_hyperlinks_apply_setting("off");
    CHECK(!tui_hyperlinks_enabled());
    tui_hyperlinks_apply_setting("always");
    CHECK(tui_hyperlinks_enabled());
    tui_hyperlinks_apply_setting("bogus"); /* unknown keeps the last policy */
    CHECK(tui_hyperlinks_enabled());
}

static void test_cache_marker(void) {
    json_t *prev = json_parse_str("{\"input\":10,\"cacheRead\":50000,\"cacheWrite\":0}");
    json_t *cold = json_parse_str("{\"input\":900,\"cacheRead\":0,\"cacheWrite\":50000}");
    json_t *warm = json_parse_str("{\"input\":10,\"cacheRead\":50000,\"cacheWrite\":200}");
    json_t *implicit = json_parse_str("{\"input\":50000,\"cacheRead\":0,\"cacheWrite\":0}");
    json_t *small = json_parse_str("{\"input\":10,\"cacheRead\":1000,\"cacheWrite\":0}");
    CHECK(ui_detect_cache_invalidation(prev, cold) == 50900);
    CHECK(ui_detect_cache_invalidation(prev, warm) == 0);
    CHECK(ui_detect_cache_invalidation(prev, implicit) == 0);
    CHECK(ui_detect_cache_invalidation(small, cold) == 0);
    CHECK(ui_detect_cache_invalidation(NULL, cold) == 0);
    /* a cold turn can still read the shared system block back: under half of what the previous turn read is a miss */
    json_t *wide = json_parse_str("{\"input\":10,\"cacheRead\":300000,\"cacheWrite\":0}");
    json_t *shared = json_parse_str("{\"input\":100,\"cacheRead\":15000,\"cacheWrite\":285000}");
    json_t *half = json_parse_str("{\"input\":100,\"cacheRead\":150000,\"cacheWrite\":150000}");
    CHECK(ui_detect_cache_invalidation(wide, shared) == 285100);
    CHECK(ui_detect_cache_invalidation(wide, half) == 0);
    json_free(wide);
    json_free(shared);
    json_free(half);
    char *row = ui_cache_miss_divider(50900, 80);
    char *plain = tui_strip_ansi(row);
    CHECK(eq_free(plain, "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                         "\xe2\x94\x80\xe2\x94\x80 \xe2\x8a\x98 cache miss \xc2\xb7 51K tokens"));
    free(row);
    row = ui_cache_miss_divider(50900, 20); /* too narrow to frame: the bare label */
    plain = tui_strip_ansi(row);
    CHECK(eq_free(plain, "\xe2\x8a\x98 cache miss \xc2\xb7 51K tokens"));
    free(row);
    json_free(prev), json_free(cold), json_free(warm), json_free(implicit), json_free(small);
}

static size_t count_words(const char *text, size_t len) {
    size_t n = 0;
    bool in = false;
    for (size_t i = 0; i < len; i++) {
        bool sp = text[i] == ' ' || text[i] == '\n';
        if (!sp && !in) n++;
        in = !sp;
    }
    return n;
}

/* `per` words every 100 ms from `from` to `to` */
static void tokrate_stream(tokrate_t *m, double from, double to, int per, bool thinking) {
    char buf[64] = {0};
    for (int i = 0; i < per; i++) memcpy(buf + 2 * i, "w ", 2);
    for (double t = from; t < to; t += 100) tokrate_push(m, buf, (size_t)(2 * per), thinking, t);
}

/* three turns of 60 s thinking streaming 20 tok/s while 140 tok/s is billed, each closed by a 2 s 100-token tool call */
static double tokrate_thinking_turns(tokrate_t *m) {
    double clock = 0;
    for (int i = 0; i < 3; i++) {
        tokrate_begin(m, clock);
        tokrate_stream(m, clock, clock + 60000, 2, true);
        tokrate_stream(m, clock + 60000, clock + 62000, 5, false);
        clock += 62000;
        tokrate_end(m, 60 * 140 + 100, clock);
        clock += 3000;
    }
    return clock;
}

/* omp 9ac5bc87cb: the hidden-token rate is credited only while a message thinks */
static void test_tokrate_hidden_phase(void) {
    tokrate_t m;
    tokrate_init(&m);
    m.count = count_words;
    double clock = tokrate_thinking_turns(&m);
    tokrate_begin(&m, clock);
    tokrate_stream(&m, clock, clock + 30000, 2, true);
    CHECK(tokrate_rate(&m, clock + 30000) > 110); /* the visible summary alone is 20 tok/s */
    tokrate_destroy(&m);

    tokrate_init(&m);
    m.count = count_words;
    clock = tokrate_thinking_turns(&m);
    tokrate_begin(&m, clock); /* a 5-minute write streaming 140 tok/s of tool-call args, nothing hidden */
    double peak = 0;
    for (double t = 0; t < 300000; t += 100) {
        tokrate_push(&m, "w w w w w w w w w w w w w w ", 28, false, clock + t);
        if (t >= 30000) peak = fmax(peak, tokrate_rate(&m, clock + t));
    }
    CHECK(peak < 150);
    tokrate_end(&m, 42000, clock + 300000);
    CHECK(fabs(tokrate_rate(&m, clock + 300000) - 140) < 10);
    tokrate_destroy(&m);
}

static void test_tokrate(void) {
    tokrate_t m;
    tokrate_init(&m);
    CHECK(tokrate_rate(&m, 0) < 0);
    /* ~100 tok/s streamed for 5 s (39-byte deltas every 100 ms, ~10 estimated tokens each), billed exactly */
    tokrate_begin(&m, 1000);
    for (int i = 0; i < 50; i++) tokrate_push(&m, "abcd abcd abcd abcd abcd abcd abcd abcd", 39, false, 1000 + i * 100);
    double live = tokrate_rate(&m, 6000);
    CHECK(live > 80 && live < 120);
    tokrate_end(&m, 500, 6000);
    double r = tokrate_rate(&m, 6000);
    CHECK(fabs(r - 100) < 5);
    /* between messages the reading holds (tool time is not stream time) */
    CHECK(fabs(tokrate_rate(&m, 60000) - r) < 1e-9);
    tokrate_reset(&m);
    CHECK(tokrate_rate(&m, 6000) < 0);
    /* seed: a short finished turn reads at once */
    tokrate_seed(&m, 50, 1000);
    CHECK(fabs(tokrate_rate(&m, 0) - 50) < 1e-6);
    tokrate_seed(&m, 0, 1000);
    CHECK(tokrate_rate(&m, 0) < 0);
    tokrate_destroy(&m);
}

/* ---- Windows Terminal's displayed cell (omp 19.4.11 windows-terminal.test.ts) ---- */
static bool near(double a, double b) { return fabs(a - b) < 1e-6; }

static double aspect_of(const char *settings_json, const char *profile) {
    json_t *s = json_parse_str(settings_json);
    double a = tui_wt_cell_aspect_from_settings(s, profile);
    json_free(s);
    return a;
}

#ifndef _WIN32 /* the WSL lookup runs off Windows only */
static json_t *g_fake_fs; /* {path: {text, mtime}} */
static strvec_t g_fake_reads;
static char *fake_read(const char *path, size_t *n) {
    strvec_push(&g_fake_reads, path);
    const char *t = json_get_str(json_get_obj(g_fake_fs, path), "text");
    if (!t) return NULL;
    *n = strlen(t);
    return xstrdup(t);
}
static int fake_list(const char *dir, strvec_t *names) {
    size_t dl = strlen(dir);
    const char *k;
    json_t *v;
    json_obj_foreach(g_fake_fs, i, k, v) {
        if (strncmp(k, dir, dl) || k[dl] != '/') continue;
        char *name = xstrndup(k + dl + 1, strcspn(k + dl + 1, "/"));
        if (!strvec_contains(names, name)) strvec_push(names, name);
        free(name);
    }
    return names->n ? 0 : -1;
}
static int64_t fake_mtime(const char *path) { return (int64_t)json_get_num(json_get_obj(g_fake_fs, path), "mtime", 0); }
static const tui_wt_io_t FAKE_IO = {fake_read, fake_list, fake_mtime};

static void fake_file(const char *path, const char *text, double mtime) {
    json_t *e = json_obj();
    json_set_str(e, "text", text);
    json_set_num(e, "mtime", mtime);
    json_set(g_fake_fs, path, e);
}
#endif

#define GUID "{61C54BBD-C2C6-5271-96E7-009A87FF44BF}"
#define GUID_LC "{61c54bbd-c2c6-5271-96e7-009a87ff44bf}"

static void test_wt_cell(void) {
    char *saved_path = getenv("PATH") ? xstrdup(getenv("PATH")) : NULL, *saved_user = getenv("USER") ? xstrdup(getenv("USER")) : NULL;
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"face\":\"X\",\"size\":8,\"cellWidth\":\"0.66\",\"cellHeight\":\"0.8\"}},"
                         "\"list\":[]}}", NULL), 0.825));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"0.66\",\"cellHeight\":\"0.8\"}},\"list\":[{\"guid\":\"" GUID
                         "\",\"font\":{\"cellWidth\":\"0.5\",\"cellHeight\":\"1\"}}]}}", GUID_LC), 0.5));
    CHECK(near(aspect_of("{\"defaultProfile\":\"Ubuntu\",\"profiles\":{\"list\":[{\"name\":\"Ubuntu\",\"font\":{\"cellWidth\":\"1\",\"cellHeight\":\"1\"}}]}}", NULL), 1));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"8px\",\"cellHeight\":\"12pt\"}}}}", NULL), 0.5));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"50%\",\"cellHeight\":\"1ch\"}}}}", NULL), 0.5 / 0.6));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"3em\",\"cellHeight\":\"1\"}}}}", NULL), 0.6));
    CHECK(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"size\":10}}}}", NULL) == 0);
    CHECK(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"-1\",\"cellHeight\":\"0\"}}}}", NULL) == 0);
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"6px\"}},\"list\":[{\"guid\":\"" GUID "\",\"fontSize\":9}]}}", GUID),
               6 / 14.4));
    CHECK(near(aspect_of("{\"profiles\":[{\"guid\":\"" GUID "\",\"font\":{\"cellWidth\":\"6px\"}}]}", GUID), 6 / 19.2));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"size\":12,\"cellHeight\":\"1\"}},\"list\":[{\"guid\":\"" GUID
                         "\",\"fontSize\":9,\"font\":{\"cellWidth\":\"8px\"}}]}}", GUID), 0.5));
    CHECK(near(aspect_of("{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"0.66 \",\"cellHeight\":\" 1\"}}}}", NULL), 0.6));

#ifndef _WIN32
    /* WSL: the settings file naming the running profile wins over a newer one; JSON5 with comments, unquoted keys */
    setenv("WSL_DISTRO_NAME", "Ubuntu", 1);
    setenv("WT_PROFILE_ID", GUID, 1);
    unsetenv("LOCALAPPDATA");
    setenv("PATH", "/usr/bin", 1);
    setenv("USER", "adam", 1);
    g_fake_fs = json_obj();
    fake_file("/proc/mounts", "C:\\134 /win/c 9p rw,noatime,dirsync,aname=drvfs;path=C:\\134;uid=1000;gid=1000 0 0\n", 0);
    fake_file("/win/c/Users/adam/AppData/Local/Packages/Microsoft.WindowsTerminal_8wekyb3d8bbwe/LocalState/settings.json",
              "// comment\n{ profiles: { defaults: {}, list: [{ guid: \"" GUID_LC "\", font: { cellWidth: \"0.66\", cellHeight: \"0.8\", size: 8 } },] } }",
              1);
    fake_file("/win/c/Users/adam/AppData/Local/Packages/Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe/LocalState/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"1\",\"cellHeight\":\"1\"}},\"list\":[{\"guid\":\"{other}\"}]}}", 2);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 0.825));
    json_free(g_fake_fs);
    /* a Windows LOCALAPPDATA goes through its drive mount (no /proc/mounts entry: /mnt/<drive>) */
    g_fake_fs = json_obj();
    fake_file("/mnt/d/Local/Microsoft/Windows Terminal/settings.json", "{\"profiles\":{\"defaults\":{\"font\":{\"cellHeight\":\"0.6\"}}}}", 1);
    setenv("LOCALAPPDATA", "D:\\Local", 1);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 1));
    unsetenv("LOCALAPPDATA");
    json_free(g_fake_fs);
    /* the account named like the Linux user wins over a newer one; else the only account with settings (Public and
     * Default never read); several: none */
    g_fake_fs = json_obj();
    fake_file("/mnt/c/Users/Adam/AppData/Local/Packages/Microsoft.WindowsTerminal_8wekyb3d8bbwe/LocalState/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"1\",\"cellHeight\":\"1\"}},\"list\":[{\"guid\":\"" GUID "\"}]}}", 1);
    fake_file("/mnt/c/Users/other/AppData/Local/Packages/Microsoft.WindowsTerminal_8wekyb3d8bbwe/LocalState/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"0.5\",\"cellHeight\":\"1\"}},\"list\":[{\"guid\":\"" GUID "\"}]}}", 2);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 1));
    /* WSL's interop PATH names the Windows account when the Linux name differs */
    setenv("USER", "agradzki", 1);
    setenv("PATH", "/usr/bin:/mnt/c/WINDOWS/system32:/mnt/c/Users/Adam/AppData/Local/Microsoft/WindowsApps", 1);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 1));
    setenv("PATH", "/usr/bin", 1);
    CHECK(tui_wt_cell_aspect_io(&FAKE_IO) == 0); /* two guessed accounts with settings */
    json_free(g_fake_fs);
    g_fake_fs = json_obj();
    fake_file("/mnt/c/Users/AdamW/AppData/Local/Microsoft/Windows Terminal/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"0.5\",\"cellHeight\":\"1\"}}}}", 1);
    fake_file("/mnt/c/Users/Public/AppData/Local/Microsoft/Windows Terminal/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"1\",\"cellHeight\":\"1\"}}}}", 2);
    fake_file("/mnt/c/Users/Default/AppData/Local/Microsoft/Windows Terminal/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"1\",\"cellHeight\":\"1\"}}}}", 3);
    strvec_free(&g_fake_reads);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 0.5));
    for (size_t i = 0; i < g_fake_reads.n; i++) CHECK(!strstr(g_fake_reads.v[i], "/Users/Public/") && !strstr(g_fake_reads.v[i], "/Users/Default/"));
    strvec_free(&g_fake_reads);
    json_free(g_fake_fs);
    /* malformed settings are skipped; nothing readable: none */
    g_fake_fs = json_obj();
    setenv("LOCALAPPDATA", "/mnt/c/Users/adam/AppData/Local", 1);
    fake_file("/mnt/c/Users/adam/AppData/Local/Packages/Microsoft.WindowsTerminal_8wekyb3d8bbwe/LocalState/settings.json", "{ profiles: ", 2);
    fake_file("/mnt/c/Users/adam/AppData/Local/Microsoft/Windows Terminal/settings.json",
              "{\"profiles\":{\"defaults\":{\"font\":{\"cellWidth\":\"0.5\",\"cellHeight\":\"1\"}}}}", 1);
    CHECK(near(tui_wt_cell_aspect_io(&FAKE_IO), 0.5));
    json_free(g_fake_fs);
    g_fake_fs = json_obj();
    CHECK(tui_wt_cell_aspect_io(&FAKE_IO) == 0);
    json_free(g_fake_fs);
    g_fake_fs = NULL;
    /* outside WSL (and Windows) nothing is read */
    unsetenv("WSL_DISTRO_NAME");
    CHECK(tui_wt_cell_aspect_io(&FAKE_IO) == 0);
    unsetenv("LOCALAPPDATA");
    unsetenv("WT_PROFILE_ID");
    if (saved_user) setenv("USER", saved_user, 1);
    if (saved_path) setenv("PATH", saved_path, 1);
#endif
    free(saved_path);
    free(saved_user);

    /* layoutCell: the reported 10x20 cell shown 0.8 wide as tall lays a square out in 10x8 cells, encoded 100x160 */
    tui_set_cell_dims(10, 20);
    CHECK(tui_set_cell_aspect(0.8) && !tui_set_cell_aspect(0.8));
    double lw, lh;
    tui_layout_cell(&lw, &lh);
    CHECK(near(lw, 16) && near(lh, 20));
    tui_image_box_t b = tui_image_fit(160, 160, 0, 0, lw, lh, 10, 20);
    CHECK(b.cols == 10 && b.rows == 8 && b.w_px == 100 && b.h_px == 160);
    tui_set_cell_aspect(0);
    tui_set_cell_dims(9, 18);
}

/* the connection line (request-line.tsx) over a trace fed through its request observer */
static char *line_text_after(reqtrace_t *t, bool content, int64_t now, int64_t delay) {
    rt_row_t head = {0};
    if (!reqtrace_line(t, content, now, delay, &head, NULL)) return NULL;
    char *s = rt_row_text(&head);
    rt_row_free(&head);
    return s;
}

/* display.requestStatusDelaySeconds: 20 */
static char *line_text(reqtrace_t *t, bool content, int64_t now) { return line_text_after(t, content, now, 20000); }

static void test_request_line(void) {
    ai_model_t m = {.id = "mock-1", .provider = "mock", .base_url = "http://127.0.0.1:9/v1"};
    reqmon_t *mon = reqmon_new();
    reqtrace_t *t = reqtrace_ref(reqmon_begin(mon, &m));
    const ai_observer_t *o = reqtrace_observer(t);
    int64_t t0 = now_ms();
    char *s = line_text(t, false, t0 + 19000);
    CHECK(s == NULL); /* the delay */
    CHECK(eq_free(line_text(t, false, t0 + 25500), "waiting for a response 25s"));
    /* the default delay is a minute (omp 85fd5c730a) */
    CHECK(line_text_after(t, false, t0 + 25500, REQTRACE_DEFAULT_DELAY_MS) == NULL);
    CHECK(eq_free(line_text_after(t, false, t0 + 61500, REQTRACE_DEFAULT_DELAY_MS), "waiting for a response 1m1s"));
    http_headers_t h = {0};
    http_headers_add(&h, "Request-Id", "req_1");
    http_headers_add(&h, "Set-Cookie", "x=1");
    o->on_response(o->ud, 200, &h, false);
    http_headers_free(&h);
    s = line_text(t, false, now_ms() + 21000);
    CHECK(s && strstr(s, "200 \xc2\xb7 waiting for the first event 2"));
    free(s);
    o->on_frame(o->ud, NULL, 10, NULL);
    s = line_text(t, true, t0 + 21000); /* content alone does not hide a silent stream */
    CHECK(s && strstr(s, "no data 2"));
    free(s);
    sleep_ms(5);
    o->on_frame(o->ud, NULL, 0, "keep-alive");
    int64_t fr = now_ms();
    s = line_text(t, true, fr + 31000);
    CHECK(s && strstr(s, "no data 3") && strstr(s, " \xc2\xb7 ping 3"));
    free(s);
    /* a reply showing content stays clean until its stream has been silent for the whole delay */
    CHECK(line_text_after(t, true, fr + 31000, REQTRACE_DEFAULT_DELAY_MS) == NULL);
    ai_provider_retry_t r = {.at = t0 + 25000, .attempt = 3, .max_attempts = 11, .status = 529, .reason = "Overloaded", .delay_ms = 18000};
    o->on_retry(o->ud, &r);
    CHECK(eq_free(line_text(t, true, t0 + 25000), "529 \xc2\xb7 retry 3/10 in 18s"));
    /* the next attempt starts clean */
    CHECK(eq_free(line_text(t, false, t0 + 45000), "attempt 2 \xc2\xb7 waiting for a response 2s"));
    CHECK(reqtrace_restart(t));
    CHECK(!reqtrace_restart(t));
    CHECK(eq_free(line_text(t, false, t0 + 45000), "aborting to retry\xe2\x80\xa6"));
    rt_rows_t rows = {0};
    reqtrace_report_rows(t, t0 + 45000, &rows);
    bool host = false, rid = false, cookie = false, retry = false;
    for (size_t i = 0; i < rows.n; i++) {
        char *x = rt_row_text(&rows.v[i]);
        host |= !strcmp(x, "mock \xc2\xb7 mock-1 \xc2\xb7 127.0.0.1:9 \xc2\xb7 attempt 2"); /* provider and model lead the details (omp b7b95a5d88) */
        rid |= !strcmp(x, "  request-id: req_1");
        cookie |= strstr(x, "set-cookie") != NULL;
        retry |= !strcmp(x, "retry 3/10 \xc2\xb7 529 Overloaded \xc2\xb7 waited 18.0s");
        free(x);
    }
    rt_rows_free(&rows);
    CHECK(host && !rid && !cookie && retry); /* the retry dropped the attempt's response (and its headers) */
    /* message_end stamps the retries on the reply; its settled note names them */
    json_t *msg = json_obj();
    reqmon_finish(mon, msg);
    CHECK(reqtrace_ended(t));
    CHECK(line_text(t, false, t0 + 90000) == NULL);
    CHECK(json_len(json_get(msg, "providerRetries")) == 1);
    CHECK(eq_free(reqtrace_note(msg), "1 provider retry (529)"));
    json_set_int(msg, "ttft", 65000);
    json_set_int(msg, "longestSilenceMs", 61000);
    CHECK(eq_free(reqtrace_note(msg), "1 provider retry (529) \xc2\xb7 first token after 1m5s \xc2\xb7 stream silent 1m1s"));
    json_free(msg);
    msg = json_obj();
    json_set_int(msg, "ttft", 59000);
    CHECK(reqtrace_note(msg) == NULL);
    json_free(msg);
    reqtrace_unref(t);
    reqmon_free(mon);
}

int main(void) {
    test_images();
    test_protocols();
    test_italics();
    test_hyperlinks();
    test_cache_marker();
    test_tokrate();
    test_tokrate_hidden_phase();
    test_wt_cell();
    test_request_line();
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
