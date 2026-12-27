/* test_paint.c - the terminal painters and widgets of the built-in kinds (src/tui/term/). Expected rows follow omp's painters
 * (packages/tui/src/term/painters) and the edge cases its tests pin (test/term, test/chrome, test/status, test/editor). */
#include "tui/ansi.h"
#include "tui/keyhint.h"
#include "tui/markdown.h"
#include "tui/term/kinds.h"
#include "tui/termcaps.h"

#include <limits.h>

static int failures;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* ---------- helpers ---------- */

/* {"k": kind, "p": props, "key": key, "c": children} as nodes */
static tui_node_t *build(const json_t *j) {
    tui_node_t *n = tui_node_new(json_get_str(j, "k"));
    const json_t *c;
    if (json_get(j, "p")) tui_node_set_props(n, json_clone(json_get(j, "p")));
    if (json_get_str(j, "key")) tui_node_set_key(n, json_get_str(j, "key"));
    json_arr_foreach(json_get(j, "c"), i, c) tui_node_add(n, build(c));
    return n;
}

static tui_node_t *node(const char *json) {
    json_t *j = json_parse_str(json);
    if (!j) {
        fprintf(stderr, "bad json in test: %s\n", json);
        exit(1);
    }
    tui_node_t *n = build(j);
    json_free(j);
    return n;
}

static char *plain_of(const tui_block_t *b) {
    sb_t s = SB_INIT;
    for (size_t i = 0; i < b->rows.n; i++) {
        char *p = tui_strip_ansi(b->rows.v[i]);
        sb_appendf(&s, "%s%s", i ? "\n" : "", p);
        free(p);
    }
    return sb_detach(&s);
}

typedef struct {
    int64_t now;
    int spinner, height; /* 0: the defaults */
    bool still;
    const tui_node_t *focus;
} look_t;

/* the rows without escapes, joined by newlines */
static char *paint_as(tui_node_t *n, int width, look_t o) {
    tui_paint_env_t *env = tui_paint_env_new();
    tui_paint_env_set_now(env, o.now);
    tui_paint_env_set_focus(env, o.focus);
    if (o.spinner || o.still) tui_paint_env_set_motion(env, o.still, MAX(0, o.spinner));
    char *s = plain_of(tui_paint_node(env, n, width, o.height ? o.height : -1));
    tui_paint_env_free(env);
    return s;
}

/* checks what `json` draws at `width` */
#define ROWS(width_, json_, ...) ROWS_AS(width_, ((look_t){0}), json_, __VA_ARGS__)
#define ROWS_AS(width_, look_, json_, ...)                                                                             \
    do {                                                                                                               \
        tui_node_t *n_ = node(json_);                                                                                  \
        char *got_ = paint_as(n_, width_, look_), *want_ = xasprintf(__VA_ARGS__);                                     \
        CHECK(str_eq(got_, want_), "%s at %d\n--- got\n%s\n--- want\n%s", json_, width_, got_, want_);                 \
        free(got_);                                                                                                    \
        free(want_);                                                                                                   \
        tui_node_unref(n_);                                                                                            \
    } while (0)

/* events as "type:detail" words */
static sb_t g_log;

static bool log_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    static const char *const NAMES[] = {"toggle", "select", "activate", "range", "action", "change", "edit", "undo", "send", "hold", "focus"};
    char *json = ev->json ? json_dump(ev->json, 0) : NULL;
    sb_appendf(&g_log, "%s%s", g_log.len ? " " : "", NAMES[ev->type]);
    if (ev->act) sb_appendf(&g_log, ":%s", ev->act);
    if (ev->item) sb_appendf(&g_log, ":%s", ev->item);
    if (ev->value) sb_appendf(&g_log, "=%s", ev->value);
    if (json) sb_appendf(&g_log, "=%s", json);
    if (ev->has_on || ev->type == TUI_EV_TOGGLE) sb_appendf(&g_log, "=%s", ev->on ? "on" : "off");
    free(json);
    return true;
}

/* a key by its id, `text` what it types */
static tui_key_t key(const char *id, const char *text) {
    static const struct {
        const char *name;
        tui_key_kind_t kind;
    } NAMES[] = {{"enter", TUI_KEY_ENTER}, {"tab", TUI_KEY_TAB}, {"escape", TUI_KEY_ESCAPE}, {"backspace", TUI_KEY_BACKSPACE},
                 {"delete", TUI_KEY_DELETE}, {"up", TUI_KEY_UP}, {"down", TUI_KEY_DOWN}, {"left", TUI_KEY_LEFT}, {"right", TUI_KEY_RIGHT},
                 {"home", TUI_KEY_HOME}, {"end", TUI_KEY_END}, {"pageup", TUI_KEY_PAGEUP}, {"pagedown", TUI_KEY_PAGEDOWN}};
    static const struct {
        const char *name;
        unsigned mod;
    } MODS[] = {{"ctrl+", TUI_MOD_CTRL}, {"alt+", TUI_MOD_ALT}, {"shift+", TUI_MOD_SHIFT}, {"super+", TUI_MOD_SUPER}};
    tui_key_t k = {.kind = TUI_KEY_CHAR, .text = (char *)text, .text_len = text ? strlen(text) : 0};
    for (size_t i = 0; i < ARRAY_LEN(MODS); i++)
        while (str_starts(id, MODS[i].name)) {
            k.mods |= MODS[i].mod;
            id += strlen(MODS[i].name);
            i = 0;
        }
    if (str_eq(id, "space")) k.codepoint = ' ';
    else k.codepoint = (unsigned char)*id;
    for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
        if (str_eq(id, NAMES[i].name)) k.kind = NAMES[i].kind, k.codepoint = 0;
    return k;
}

static bool press(tui_node_t *n, const char *id, const char *text) {
    tui_key_t k = key(id, text);
    const tui_widget_t *w = tui_widget_for(n);
    return w && w->key && w->key(n, &k, NULL, 10);
}

/* presses `keys` (separated by spaces) on a new node and returns the events sent; owned */
static char *events_of(const char *json, const char *keys) {
    tui_node_t *n = node(json);
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = log_event});
    strvec_t ids = str_split(keys, " ");
    sb_clear(&g_log);
    for (size_t i = 0; i < ids.n; i++) press(n, ids.v[i], strlen(ids.v[i]) == 1 ? ids.v[i] : NULL);
    strvec_free(&ids);
    tui_node_unref(n);
    return xstrdup(sb_cstr(&g_log));
}

#define EVENTS(json_, keys_, want_)                                                                                    \
    do {                                                                                                               \
        char *got_ = events_of(json_, keys_);                                                                          \
        CHECK(str_eq(got_, want_), "%s on %s: got `%s`, want `%s`", keys_, json_, got_, want_);                        \
        free(got_);                                                                                                    \
    } while (0)

/* an SGR mouse report on the last hit named `item` (NULL: one without a name) of `n` painted at a size */
static void mouse(tui_node_t *n, int width, int height, const char *item, const char *report) {
    tui_paint_env_t *env = tui_paint_env_new();
    const tui_block_t *b = tui_paint_node(env, n, width, height);
    const tui_hit_t *hit = NULL;
    for (size_t i = 0; i < b->hits.n; i++)
        if (item ? str_eq(b->hits.v[i].item, item) : !b->hits.v[i].item) hit = &b->hits.v[i];
    CHECK(hit, "nothing to hit under %s", item ? item : "the sheet");
    char raw[32];
    snprintf(raw, sizeof raw, "\x1b[<%s", report);
    tui_key_t k = {.kind = TUI_KEY_MOUSE, .text = raw, .text_len = strlen(raw)};
    const tui_widget_t *w = tui_widget_for(n);
    if (hit && w && w->mouse) w->mouse(n, &k, 0, 0, hit, NULL);
    tui_paint_env_free(env);
}
#define PRESS "0;1;1M"
#define RELEASE "0;1;1m"
#define MOVE "35;1;1M"
#define DRAG "32;1;1M"
#define WHEEL_UP "64;1;1M"
#define WHEEL_DOWN "65;1;1M"

static void bind_keys(const char *json) {
    json_t *j = json_parse_str(json);
    tui_keybindings_set_user(tui_keybindings_global(), j);
    json_free(j);
}

/* ---------- simple kinds ---------- */

static const char LIST[] = "{\"k\":\"list\",\"p\":{\"selected\":\"a\",\"max\":2},\"c\":["
                           "{\"k\":\"item\",\"key\":\"a\",\"p\":{\"label\":\"alpha\",\"detail\":\"first\",\"value\":\"1\"}},"
                           "{\"k\":\"item\",\"key\":\"b\",\"p\":{\"label\":\"beta\"}},{\"k\":\"item\",\"key\":\"c\",\"p\":{\"label\":\"gamma\"}}]}";
static const char TREE[] = "{\"k\":\"tree\",\"p\":{\"nodes\":[{\"id\":\"src\",\"label\":\"src\",\"open\":true,\"children\":[{\"id\":\"a\",\"label\":\"a.ts\"}]},"
                           "{\"id\":\"test\",\"label\":\"test\",\"children\":[{\"id\":\"b\",\"label\":\"b.ts\"}]}]}}";
static const char JSON[] = "{\"k\":\"json\",\"p\":{\"open\":1,\"value\":{\"libraries\":[{\"id\":\"/facebook/react\",\"stars\":230000},"
                           "{\"id\":\"/vercel/next.js\",\"stars\":130000}],\"ok\":true}}}";
static const char TABLE[] = "{\"k\":\"table\",\"p\":{\"cols\":[{\"id\":\"name\",\"head\":\"Name\",\"grow\":1},"
                            "{\"id\":\"size\",\"head\":\"Size\",\"align\":\"end\",\"priority\":-1}],\"rows\":["
                            "{\"id\":\"1\",\"cells\":{\"name\":\"packages/tui/src/term/painters/table.ts\",\"size\":\"4K\"}},"
                            "{\"id\":\"2\",\"cells\":{\"name\":\"a\",\"size\":\"12K\"}}]}}";
static const char KV[] = "{\"k\":\"kv\",\"p\":{\"items\":[{\"k\":\"model\",\"v\":\"a very long value that has to wrap across rows\"},"
                         "{\"k\":\"cost\",\"v\":\"$0.01\"}]}}";
static const char MENU[] = "{\"k\":\"menu\",\"p\":{\"text\":\"More\",\"open\":true,\"active\":\"b\",\"items\":[\"Section\",{\"id\":\"a\",\"label\":\"Alpha\","
                           "\"keys\":[\"ctrl\",\"a\"]},{\"id\":\"b\",\"label\":\"Beta\",\"checked\":false,\"detail\":\"the second\"},\"-\",{\"id\":\"c\",\"disabled\":true}]}}";
static const char PICKER[] =
    "{\"k\":\"picker\",\"p\":{\"title\":\"Models\",\"query\":\"\",\"placeholder\":\"Search\",\"selected\":\"a\",\"items\":[{\"id\":\"a\",\"label\":\"Alpha\","
    "\"detail\":\"first\\none\"},{\"id\":\"b\",\"label\":\"Beta\"},{\"id\":\"c\",\"label\":\"Gamma\"}],\"actions\":[{\"id\":\"close\",\"label\":\"Close\","
    "\"keys\":[\"esc\"],\"end\":true}],\"term\":{\"labelWidth\":10}},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"about Alpha\"}}]}";

static void test_widths(void) {
    static const char *const KINDS[] = {
        "{\"k\":\"badge\",\"p\":{\"text\":\"truncated\",\"tone\":\"warning\"}}", "{\"k\":\"icon\",\"p\":{\"name\":\"folder\"}}",
        "{\"k\":\"kbd\",\"p\":{\"keys\":[\"ctrl\",\"o\"]}}", KV, LIST, TABLE, TREE, JSON, MENU,
        "{\"k\":\"progress\",\"p\":{\"value\":0.42,\"label\":\"indexing\"}}",
        "{\"k\":\"meter\",\"p\":{\"value\":0.74,\"label\":\"74%\",\"total\":\"200K\",\"thresholds\":{\"warn\":0.7}}}",
        "{\"k\":\"rate\",\"p\":{\"value\":42.34,\"unit\":\"tok\"}}", "{\"k\":\"elapsed\",\"p\":{\"age\":4200}}",
        "{\"k\":\"spinner\",\"p\":{\"label\":\"working\"}}", "{\"k\":\"shimmer\",\"p\":{\"text\":\"thinking\"}}",
        "{\"k\":\"tabs\",\"p\":{\"active\":\"a\",\"items\":[{\"id\":\"a\",\"label\":\"Alpha\"},{\"id\":\"b\",\"label\":\"Beta\"}]}}",
        "{\"k\":\"button\",\"p\":{\"text\":\"Save\",\"keys\":[\"ctrl\",\"s\"]}}",
        "{\"k\":\"buttons\",\"c\":[{\"k\":\"button\",\"p\":{\"text\":\"Approve\"}},{\"k\":\"button\",\"p\":{\"text\":\"Cancel\"}}]}",
        "{\"k\":\"overlay\",\"p\":{\"head\":\"Sheet\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"Body text that wraps across the sheet\"}}]}",
        "{\"k\":\"toast\",\"p\":{\"text\":\"Copied to clipboard\",\"sub\":\"3 files\",\"action\":\"undo\"}}",
        "{\"k\":\"card\",\"p\":{\"head\":\"A head longer than the row\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"body \xe7\x95\x8c\xe7\x95\x8c text\"}}]}",
        "{\"k\":\"section\",\"p\":{\"head\":\"Files\",\"took\":65000},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"one two three\"}}]}",
        "{\"k\":\"tool\",\"p\":{\"title\":\"Read\",\"target\":\"a/long/path.c\",\"status\":\"done\"},\"c\":[{\"k\":\"ansi\",\"p\":{\"text\":\"out\\nput\"}}]}",
        "{\"k\":\"agent\",\"p\":{\"name\":\"Seq\",\"agent\":\"task\",\"status\":\"running\",\"retry\":{\"attempt\":1,\"max\":3,\"error\":\"429\"}},"
        "\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"what it does\"}}]}",
        "{\"k\":\"checklist\",\"p\":{\"phases\":[{\"title\":\"One\",\"items\":[{\"text\":\"read the code\",\"status\":\"active\"}]},"
        "{\"title\":\"Two\",\"items\":[{\"text\":\"b\",\"status\":\"done\"}]}]}}",
        "{\"k\":\"chart\",\"p\":{\"kind\":\"bars\",\"series\":[{\"value\":1},{\"value\":2},{\"value\":3}],\"summary\":\"three values\"}}",
        "{\"k\":\"code\",\"p\":{\"text\":\"int main(void) {\\n\\treturn 0;\\n}\",\"lang\":\"c\",\"numbers\":true,\"wrap\":true}}",
        "{\"k\":\"doc\",\"p\":{\"text\":\"# Title\\n\\ntext\",\"comments\":[{\"quote\":\"text\",\"note\":\"why?\"}]}}",
        "{\"k\":\"md\",\"p\":{\"text\":\"# Title\\n\\n- a **bold** item\"}}", "{\"k\":\"web\",\"p\":{\"url\":\"https://example.com/page\"}}",
        "{\"k\":\"image\",\"p\":{\"alt\":\"a picture\"}}", "{\"k\":\"input\",\"p\":{\"text\":\"abcdefghij\"}}",
        "{\"k\":\"editor\",\"p\":{\"text\":\"alpha beta \xe7\x95\x8c\xe7\x95\x8c\"}}", PICKER};
    static const int WIDTHS[] = {1, 5, 8, 20, 80};
    for (size_t i = 0; i < ARRAY_LEN(KINDS); i++) {
        tui_node_t *n = node(KINDS[i]);
        tui_paint_env_t *env = tui_paint_env_new();
        for (size_t w = 0; w < ARRAY_LEN(WIDTHS); w++) {
            const tui_block_t *b = tui_paint_node(env, n, WIDTHS[w], -1);
            /* one cell cannot hold an indent, a gutter or a wide character; omp's rows are wider there too */
            const char *kind = tui_node_kind(n);
            bool loose = WIDTHS[w] == 1 && (str_eq(kind, "agent") || str_eq(kind, "code") || str_eq(kind, "editor"));
            for (size_t r = 0; r < b->rows.n && !loose; r++)
                CHECK(tui_visible_width(b->rows.v[r]) <= WIDTHS[w], "%s at %d: row %zu is %d cells", tui_node_kind(n), WIDTHS[w], r,
                      tui_visible_width(b->rows.v[r]));
            if (WIDTHS[w] == 80) CHECK(b->rows.n > 0, "%s draws nothing", tui_node_kind(n));
        }
        tui_paint_env_free(env);
        tui_node_unref(n);
    }
}

static void test_facts(void) {
    ROWS(30, LIST, "❯ alpha  first               1\n… 2 more");
    ROWS(30, "{\"k\":\"list\",\"c\":[{\"k\":\"item\",\"p\":{\"label\":\"one\"}}]}", "• one");
    ROWS(30, "{\"k\":\"list\",\"p\":{\"empty\":\"nothing here\"}}", "nothing here");
    ROWS(30, TREE, "├─ ▾ src\n│  └─ a.ts\n└─ ▸ test");
    ROWS(60, JSON, "└ • libraries [2]\n    ├─ 0: {id: \"/facebook/react\", stars: 230000}\n"
                   "    └─ 1: {id: \"/vercel/next.js\", stars: 130000}\n  • ok: true");
    ROWS(30, KV, "model  a very long value that\n       has to wrap across rows\ncost   $0.01");
    ROWS(60, "{\"k\":\"kv\",\"p\":{\"layout\":\"inline\",\"items\":[{\"k\":\"a\",\"v\":\"1\"},{\"k\":\"b\",\"v\":\"2\"}]}}", "a 1 · b 2");
    /* the widest column shrinks; too narrow for both, the lower priority goes */
    ROWS(20, TABLE, "Name            Size\n────────────────────\npackages/tui/…    4K\na                12K");
    ROWS(5, TABLE, "Name\n─────\npack…\na");
    ROWS(20, "{\"k\":\"badge\",\"p\":{\"text\":\"3\"}}", "[3]");
    ROWS(20, "{\"k\":\"kbd\",\"p\":{\"keys\":[\"ctrl\",\"o\"]}}", "ctrl+o");
    ROWS(20, "{\"k\":\"web\",\"p\":{\"title\":\"Docs\",\"url\":\"https://x.test\"}}", "▣ Docs");
    ROWS(20, "{\"k\":\"image\"}", "[Image]");
    ROWS(20, "{\"k\":\"rate\",\"p\":{\"value\":42.34,\"unit\":\"tok\"}}", "42.3 tok/s");
    ROWS(20, "{\"k\":\"rate\",\"p\":{\"value\":120.6}}", "121/s");
    ROWS(20, "{\"k\":\"rate\",\"p\":{\"value\":42}}", "42/s");
    ROWS_AS(10, ((look_t){.now = 1000}), "{\"k\":\"elapsed\",\"p\":{\"age\":4200}}", "4.2s");
    ROWS(10, "{\"k\":\"elapsed\",\"p\":{\"age\":0,\"stopped\":65000,\"format\":\"clock\"}}", "1:05");
    ROWS(10, "{\"k\":\"elapsed\",\"p\":{\"age\":0,\"stopped\":7380000,\"format\":\"clock\"}}", "2:03:00");
    ROWS(10, "{\"k\":\"elapsed\",\"p\":{\"age\":0,\"stopped\":3725000}}", "1h 2m");

    /* elapsed counts on from the age it first painted; another age starts over */
    tui_node_t *n = node("{\"k\":\"elapsed\",\"p\":{\"age\":4200}}");
    tui_paint_env_t *env = tui_paint_env_new();
    static const struct {
        int64_t now;
        int age;
        const char *want;
    } STEPS[] = {{1000, 4200, "4.2s"}, {3000, 4200, "6.2s"}, {3000, 500, "500ms"}, {4000, 500, "1.5s"}};
    for (size_t i = 0; i < ARRAY_LEN(STEPS); i++) {
        tui_node_set_int(n, "age", STEPS[i].age);
        tui_paint_env_set_now(env, STEPS[i].now);
        char *s = plain_of(tui_paint_node(env, n, 10, -1));
        CHECK(str_eq(s, STEPS[i].want), "elapsed step %zu: %s", i, s);
        CHECK(tui_paint_env_tick(env) > 0, "a running duration asks for ticks");
        free(s);
    }
    tui_paint_env_free(env);
    tui_node_unref(n);
}

static void test_gauges(void) {
    ROWS(80, "{\"k\":\"progress\",\"p\":{\"value\":0.42,\"label\":\"indexing\"}}", "██████████░░░░░░░░░░░░░░ 42%% indexing");
    ROWS_AS(12, ((look_t){.still = true}), "{\"k\":\"progress\",\"p\":{\"value\":null}}", "███░");
    ROWS_AS(12, ((look_t){.now = 400}), "{\"k\":\"progress\",\"p\":{\"value\":null}}", "░███");
    ROWS(80, "{\"k\":\"meter\",\"p\":{\"value\":0.74,\"label\":\"74%\",\"total\":\"200K\"}}", "████████████░░░░ 74%%/200K");
    ROWS(80, "{\"k\":\"meter\",\"p\":{\"value\":0.74,\"style\":\"ring\"}}", "◕");
    ROWS(80, "{\"k\":\"meter\",\"p\":{\"value\":0.74,\"style\":\"blocks\"}}", "▰▰▰▰▰▰▱▱");
    ROWS(80, "{\"k\":\"meter\",\"p\":{\"style\":\"wave\",\"size\":\"sm\",\"peaks\":[0,0.5,1]}}", "▁▁▁▄▄▄██");
    ROWS(80, "{\"k\":\"meter\",\"p\":{\"size\":\"sm\",\"parts\":[{\"value\":0.25},{\"value\":0.25,\"hatch\":true}],\"marks\":[{\"at\":0.5}]}}", "██▒▒│░░░");
    ROWS(80, "{\"k\":\"chart\",\"p\":{\"kind\":\"spark\",\"series\":[{\"value\":0},{\"value\":1},{\"value\":2},{\"value\":4}]}}", "▁▃▅█");
    ROWS(2, "{\"k\":\"chart\",\"p\":{\"kind\":\"spark\",\"series\":[{\"value\":1},{\"value\":4},{\"value\":2},{\"value\":3}]}}", "█▇");
    ROWS(80, "{\"k\":\"chart\",\"p\":{\"kind\":\"bars\",\"size\":\"sm\",\"series\":[{\"value\":1},{\"value\":2}],\"marks\":[{\"value\":2}],\"summary\":\"sum\"}}",
         "┄█\n▄█\n██\nsum");
    ROWS(80, "{\"k\":\"chart\",\"p\":{\"kind\":\"heatmap\",\"rows\":[\"Mo\"],\"cols\":[{\"at\":0,\"label\":\"Jan\"}],\"cells\":[[0,0.3,0.6,1]]}}",
         "   Jan\nMo ░▒▓█");
}

static void test_motion(void) {
    const char *const *frames;
    size_t count = tui_sym_spinner("status", &frames);
    ROWS_AS(10, ((look_t){.now = 240}), "{\"k\":\"spinner\"}", "%s", frames[3 % count]);
    ROWS_AS(10, ((look_t){.now = 500, .spinner = 250}), "{\"k\":\"spinner\"}", "%s", frames[2 % count]);
    ROWS_AS(10, ((look_t){.now = 240, .spinner = -1}), "{\"k\":\"spinner\",\"p\":{\"label\":\"wait\"}}", "%s wait", frames[0]);
    ROWS_AS(10, ((look_t){.now = 160}), "{\"k\":\"spinner\",\"p\":{\"style\":\"orbit\"}}", "◝");

    /* 14 cells travelled: the band is centred on the fifth character */
    tui_node_t *n = node("{\"k\":\"shimmer\",\"p\":{\"text\":\"thinking\"}}");
    tui_paint_env_t *env = tui_paint_env_new();
    tui_paint_env_set_now(env, 700);
    const tui_block_t *b = tui_paint_node(env, n, 20, -1);
    char *a = tui_fgs(NULL, TUI_TC_MUTED, "th"), *lit = tui_fgs(NULL, TUI_TC_ACCENT, "inkin"), *z = tui_fgs(NULL, TUI_TC_MUTED, "g");
    char *want = xasprintf("%s\x1b[1m%s\x1b[22m%s", a, lit, z);
    CHECK(b->rows.n == 1 && str_eq(b->rows.v[0], want), "classic shimmer: %s, want %s", b->rows.n ? b->rows.v[0] : "nothing", want);
    CHECK(tui_paint_env_tick(env) == 50, "a shimmer ticks at 20 Hz");
    free(a), free(lit), free(z), free(want);
    tui_paint_env_set_motion(env, true, 80);
    tui_paint_env_set_now(env, 800);
    b = tui_paint_node(env, n, 20, -1);
    CHECK(b->rows.n == 1 && str_eq(b->rows.v[0], "thinking") && tui_paint_env_tick(env) == 0, "reduced motion draws still text");
    tui_paint_env_free(env);
    tui_node_unref(n);
}

/* ---------- containers ---------- */

static void test_containers(void) {
    ROWS(20, "{\"k\":\"card\",\"p\":{\"head\":\"Head\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"body\"}}]}",
         "╭─ Head ───────────╮\n│ body             │\n╰──────────────────╯");
    ROWS(20, "{\"k\":\"card\",\"p\":{\"head\":\"H\",\"variant\":\"bare\",\"collapsible\":true,\"collapsed\":true,\"preview\":{\"lines\":1}},"
             "\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"one\\ntwo\\nthree\"}}]}",
         "%s H\none\n… 2 more lines", tui_sym("nav.expand"));
    ROWS(20, "{\"k\":\"card\",\"p\":{\"head\":\"H\",\"variant\":\"bare\",\"collapsed\":true},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"one\"}}]}", "H");
    ROWS(20, "{\"k\":\"section\",\"p\":{\"head\":\"Files\",\"collapsible\":true,\"took\":65000},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"a.c\"}}]}",
         "%s Files 1m5s\n  a.c", tui_sym("nav.collapse"));
    ROWS(20, "{\"k\":\"section\",\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"a.c\"}}]}", "a.c");
    ROWS(80, "{\"k\":\"tool\",\"p\":{\"title\":\"Read\",\"target\":\"a\\r\\nb\",\"meta\":[\"3 lines\",\"\",\"2 files\"],\"badges\":[{\"text\":\"new\"}],"
             "\"note\":\"n\",\"exit\":2,\"status\":\"done\",\"frame\":\"inline\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"out\"}}]}",
         "%s Read a b 3 lines%s2 files %snew%s n exit 2\n  out", tui_sym("status.success"), tui_sym("sep.dot"), tui_sym("format.bracketLeft"),
         tui_sym("format.bracketRight"));
    ROWS(24, "{\"k\":\"tool\",\"p\":{\"title\":\"Bash\",\"status\":\"error\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"no\"}}]}",
         "╭─ %s Bash ─────────────╮\n│ no                   │\n╰──────────────────────╯", tui_sym("status.error"));
    ROWS(60, "{\"k\":\"agent\",\"p\":{\"name\":\"Seq\",\"agent\":\"task\",\"status\":\"done\",\"badges\":[{\"text\":\"bg\"}],\"task\":\"audit\","
             "\"stats\":{\"requests\":3,\"tokens\":1500,\"took\":9000},\"retry\":{\"attempt\":1,\"max\":3,\"error\":\"429\"}},"
             "\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"body\"}}]}",
         "%s Seq ⟦task⟧ [bg] audit 3 req · 1.5k tok · 9.0s\n  retry 1/3 · 429\n  body", tui_sym("status.success"));
    ROWS(60, "{\"k\":\"agent\",\"p\":{\"name\":\"Seq\",\"status\":\"idle\",\"collapsed\":true,\"tool\":{\"name\":\"bash\",\"intent\":\"build\"}},"
             "\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"body\"}}]}",
         "%s Seq bash: build", tui_sym("status.success"));
    /* no gap for a child without rows, and the stable head runs through whole stable children only */
    ROWS(20, "{\"k\":\"col\",\"p\":{\"gap\":\"sm\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"a\"}},{\"k\":\"text\",\"p\":{\"text\":\"\"}},{\"k\":\"text\",\"p\":{\"text\":\"b\"}}]}",
         "a\n\nb");
    ROWS(12, "{\"k\":\"row\",\"p\":{\"justify\":\"between\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"ab\"}},{\"k\":\"text\",\"p\":{\"text\":\"cd\"}}]}", "ab        cd");
    ROWS(12, "{\"k\":\"rule\",\"p\":{\"label\":\"now\"}}", "─── now ────");

    ROWS(12, "{\"k\":\"overlay\",\"p\":{\"head\":\"Title\"},\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"Hi\"}}]}", "╭─ Title ──╮\n│ Hi       │\n╰──────────╯");
    ROWS_AS(12, ((look_t){.height = 5}), "{\"k\":\"overlay\",\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"Hi\"}}]}",
            "╭──────────╮\n│ Hi       │\n│          │\n│          │\n╰──────────╯");
    /* the caret and the hits of what is inside move with the frame */
    tui_node_t *n = node("{\"k\":\"overlay\",\"c\":[{\"k\":\"input\",\"p\":{\"text\":\"ab\"}},{\"k\":\"button\",\"p\":{\"text\":\"Go\"}}]}");
    tui_paint_env_t *env = tui_paint_env_new();
    tui_paint_env_set_focus(env, tui_node_at(n, 0));
    const tui_block_t *b = tui_paint_node(env, n, 20, -1);
    CHECK(b->cursor_row == 1 && b->cursor_col == 4, "caret in an overlay at %d,%d", b->cursor_row, b->cursor_col);
    CHECK(b->hits.n == 1 && b->hits.v[0].row == 2 && b->hits.v[0].col == 2 && b->hits.v[0].node == tui_node_at(n, 1), "button in an overlay");
    tui_paint_env_free(env);
    tui_node_unref(n);
}

static void test_checklist(void) {
    static const char TWO[] = "{\"k\":\"checklist\",\"p\":{%s\"phases\":[{\"title\":\"One\",\"items\":[{\"text\":\"a\",\"status\":\"done\"},{\"text\":\"b\","
                              "\"status\":\"blocked\",\"note\":\"why\"}]},{\"title\":\"Empty\",\"items\":[]},{\"title\":\"Two\",\"collapsed\":true,\"items\":["
                              "{\"text\":\"c\",\"status\":\"active\"}]}]}}";
    const char *on = tui_sym("checkbox.checked"), *off = tui_sym("checkbox.unchecked");
    char *full = xasprintf(TWO, ""), *hud = xasprintf(TWO, "\"mode\":\"hud\","), *reminder = xasprintf(TWO, "\"mode\":\"reminder\",\"note\":\"reminder 1/3\",");
    ROWS(40, full, "I. One  1/2\n  ├─ %s a\n  ├─ %s b\n  └─   why\nII. Two  0/1", on, off);
    ROWS(40, hud, "%s 1/3 c", on);
    ROWS(40, reminder, "reminder 1/3\n├─ %s b\n└─ %s c", off, off);
    ROWS(10, "{\"k\":\"checklist\",\"p\":{\"phases\":[{\"title\":\"One\",\"items\":[{\"text\":\"alpha beta gamma\"},{\"text\":\"z\"}]}]}}",
         "├─ %s alpha\n│  beta\n│  gamma\n└─ %s z", off, off);
    free(full), free(hud), free(reminder);
}

/* ---------- text kinds ---------- */

/* fills the stack the next call uses, so that a state it forgets to clear shows in its output */
static __attribute__((noinline)) void dirty_stack(void) {
    volatile char junk[16384];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = i % 97 ? 'j' : 0;
}

/* plain output that has to be replayed carries no style and no link */
static void test_ansi_clean(void) {
    strvec_t out = {0};
    dirty_stack();
    pt_ansi_lines("one\rtwo\n\x1b[31mred\x1b[0m\n", &out);
    CHECK(out.n == 3 && !strcmp(out.v[0], "two") && strstr(out.v[1], "red") && !strstr(out.v[1], "\x1b]8;"), "replayed: %s / %s", out.v[0], out.n > 1 ? out.v[1] : "");
    strvec_free(&out);
}

static void test_text_kinds(void) {
    ROWS(20, "{\"k\":\"code\",\"p\":{\"text\":\"a\\u001b]52;c;ZXZpbA==\\u0007b\\n\\u001b[2Jc\\u001b]8;;https://x.test\\u0007d\"}}", "ab\ncd");
    ROWS(20, "{\"k\":\"code\",\"p\":{\"text\":\"a\\nb\\nc\",\"numbers\":true,\"nums\":[9,10,20],\"marks\":[{\"line\":10}]}}",
         "  9 a\n*10 b\n  … \n 20 c");
    ROWS(9, "{\"k\":\"code\",\"p\":{\"text\":\"one two\\nthree four\",\"numbers\":true,\"wrap\":true}}", " 1 one\n   two\n 2 three\n   four");
    ROWS(6, "{\"k\":\"code\",\"p\":{\"text\":\"one two\"}}", "one t…");

    /* what a terminal would show: overwrites, erases, cursor moves; half a wide character overwritten blanks the rest */
    ROWS(40, "{\"k\":\"ansi\",\"p\":{\"text\":\"10%\\r20%\\r30%\\ndone \\u001b[31mred\\u001b[0m\\n\\n\"}}", "30%%\ndone red");
    ROWS(40, "{\"k\":\"ansi\",\"p\":{\"text\":\"long line\\rok\\u001b[K\\none\\ntwo\\u001b[A\\u001b[1GONE\"}}", "ok\nONE\ntwo");
    ROWS(40, "{\"k\":\"ansi\",\"p\":{\"text\":\"\xe7\x95\x8cx\\r1\"}}", "1 x");
    ROWS(40, "{\"k\":\"ansi\",\"p\":{\"text\":\"1\\n2\\n3\\n4\",\"preview\":{\"lines\":2}}}", "1\n2\n… 2 more lines");
    ROWS(40, "{\"k\":\"ansi\",\"p\":{\"text\":\"1\\n2\\n3\\n4\",\"preview\":{\"lines\":2},\"follow\":true}}", "… 2 more lines\n3\n4");

    ROWS(40, "{\"k\":\"diff\",\"p\":{\"text\":\"@@ -1,2 +1,2 @@\\n a\\n-b\\n+c\\n@@ -9 +9 @@\\n-x\"}}", "   1│a\n  -2│b\n   +│c\n…\n  -9│x");
    /* a line with its own break wraps beside the gutter; `wrap` false cuts it */
    ROWS(12, "{\"k\":\"diff\",\"p\":{\"hunks\":[{\"oldStart\":1,\"newStart\":1,\"lines\":[\"+one two three\"]}]}}", "  +1│one two\n    │three");
    ROWS(12, "{\"k\":\"diff\",\"p\":{\"wrap\":false,\"hunks\":[{\"oldStart\":1,\"newStart\":1,\"lines\":[\"+one two three\"]}]}}", "  +1│one tw…");
    ROWS(40, "{\"k\":\"doc\",\"p\":{\"comments\":[{\"quote\":\"some\\n text\",\"note\":\"why?\"}]}}", "\n%s some text\n  ✎ why?", tui_sym("md.quoteBorder"));
    ROWS(20, "{\"k\":\"text\",\"p\":{\"text\":\"one two three four five six\",\"lines\":1}}", "one two three four…");
    ROWS(12, "{\"k\":\"text\",\"p\":{\"text\":\"one two three\",\"wrap\":\"none\"}}", "one two thr…");
}

/* `md` draws what the renderer draws, and the rows it calls stable are those of the finished text */
static void test_md(void) {
    static const char DOC[] =
        "# Title\n\nSome **bold** text and [a link](https://e.com/x), then\nmore of it.\n\n- one\n\n- two\n  - nested\n\n    deep\n\n1. a\n\n2. b\n\n"
        "7 is no item\n\n```c\nint x;\n\nint y;\n```\n\n    indented\n\n    code\n\n| a | b |\n|---|---|\n| 1 | 2 |\n| longer cell | 3 |\n\n> quote\n> more\n\n"
        "$$\nx = 1\n\ny = 2\n$$\n\n---\n\nSetext\n===\n\nThe end.";
    tui_md_opts_t opts;
    tui_md_opts_default(&opts);
    strvec_t whole = {0};
    tui_md_render(DOC, 40, &opts, &whole);
    tui_node_t *n = node("{\"k\":\"md\",\"p\":{\"stream\":true}}");
    tui_paint_env_t *env = tui_paint_env_new();
    int stable = 0;
    for (size_t len = 1; len < sizeof DOC; len++) {
        char *head = xstrndup(DOC, len);
        tui_node_set_str(n, "text", head);
        const tui_block_t *b = tui_paint_node(env, n, 40, -1);
        for (int r = 0; r < b->stable; r++) {
            if ((size_t)r < whole.n && str_eq(b->rows.v[r], whole.v[r])) continue;
            CHECK(false, "stable row %d changed later, after `...%s`: %s", r, head + (len > 20 ? len - 20 : 0), b->rows.v[r]);
            break;
        }
        stable = b->stable;
        free(head);
    }
    CHECK(stable == (int)whole.n - 1, "all but the last paragraph is stable: %d of %zu", stable, whole.n);
    tui_node_set_bool(n, "stream", false);
    const tui_block_t *b = tui_paint_node(env, n, 40, -1);
    bool same = b->rows.n == whole.n && b->stable == 0;
    for (size_t i = 0; same && i < whole.n; i++) same = str_eq(b->rows.v[i], whole.v[i]);
    CHECK(same, "a finished md is the rendered text, nothing of it stable");
    strvec_free(&whole);

    /* an open fence's finished lines are stable, the one being written is not */
    static const struct {
        const char *text;
        int stable;
    } CASES[] = {{"```c\nint x;\nint y", 2}, {"a\n\nb", 2}, {"a\nb", 0}, {"- a\n\nb", 2}, {"- a\n\n", 0}, {"- a\n\n-", 0}, {"$$\nx\n\ny", 0},
                 {"```c\ni", 0}, {"a\n\n```diff\n-a\n+b\n+c", 2}};
    tui_node_set_bool(n, "stream", true);
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        tui_node_set_str(n, "text", CASES[i].text);
        b = tui_paint_node(env, n, 40, -1);
        CHECK(b->stable == CASES[i].stable, "`%s`: %d stable rows, want %d", CASES[i].text, b->stable, CASES[i].stable);
    }
    tui_node_set_str(n, "text", " \n ");
    CHECK(tui_paint_node(env, n, 40, -1)->rows.n == 0, "blank text draws nothing");
    tui_paint_env_free(env);
    tui_node_unref(n);
}

/* ---------- chrome ---------- */

static void test_chrome(void) {
    static const char TABS[] = "{\"k\":\"tabs\",\"p\":{\"active\":\"a\",\"items\":[{\"id\":\"a\",\"label\":\"Alpha\"},{\"id\":\"m\",\"label\":[{\"t\":\"Mu\",\"s\":\"muted\"}]},"
                               "{\"id\":\"b\",\"label\":\"Beta\"}]}}";
    ROWS(40, "{\"k\":\"tabs\",\"p\":{\"active\":\"a\",\"items\":[{\"id\":\"a\",\"label\":\"Alpha\"},{\"id\":\"b\",\"label\":\"Beta\"}]}}", " Alpha    Beta ");
    ROWS(10, "{\"k\":\"tabs\",\"p\":{\"active\":\"a\",\"items\":[{\"id\":\"a\",\"label\":\"Alpha\"},{\"id\":\"b\",\"label\":\"Beta\"}]}}", " Alpha   \n Beta ");
    EVENTS(TABS, "right left tab shift+tab", "select:b select:b select:b select:b"); /* past the muted one, wrapping */

    ROWS(20, "{\"k\":\"button\",\"p\":{\"text\":\"Go\",\"actions\":{\"click\":\"go\"}}}", "[ Go ]");
    ROWS(20, "{\"k\":\"button\",\"p\":{\"text\":\"Save\",\"keys\":[\"ctrl\",\"s\"]}}", "[ Save ^S ]");
    ROWS(20, "{\"k\":\"button\"}", "[  ]");
    EVENTS("{\"k\":\"button\",\"p\":{\"text\":\"Go\",\"actions\":{\"click\":\"go\"}}}", "enter space x", "action:go action:go");
    EVENTS("{\"k\":\"button\",\"p\":{\"text\":\"Go\",\"disabled\":true}}", "enter", "");
    static const char GROUP[] = "{\"k\":\"buttons\",\"c\":[{\"k\":\"button\",\"p\":{\"text\":\"One\",\"actions\":{\"click\":\"one\"}}},"
                                "{\"k\":\"button\",\"p\":{\"text\":\"Two\",\"actions\":{\"click\":\"two\"}}}]}";
    ROWS(40, GROUP, "[ One ] [ Two ]");
    EVENTS(GROUP, "right enter right enter left enter", "action:two action:one action:two");

    ROWS(30, "{\"k\":\"menu\",\"p\":{\"text\":\"More\",\"caret\":true,\"items\":[]}}", "[ More ▾ ]");
    ROWS(24, MENU,
         "[ More ]\n╭──────────────────────╮\n│ Section              │\n│ Alpha             ^A │\n│   Beta               │\n│   the second         │\n"
         "├──────────────────────┤\n│ c                    │\n╰──────────────────────╯");
    EVENTS("{\"k\":\"menu\",\"p\":{\"text\":\"More\"}}", "x enter down", "toggle=off toggle=off");
    EVENTS(MENU, "down up enter escape", "select:a select:a action:b=on toggle=on");
    tui_node_t *n = node(MENU);
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = log_event});
    sb_clear(&g_log);
    mouse(n, 24, -1, "", PRESS);
    mouse(n, 24, -1, "a", PRESS);
    mouse(n, 24, -1, "a", RELEASE);
    CHECK(str_eq(sb_cstr(&g_log), "toggle=on action:a"), "menu clicks: %s", sb_cstr(&g_log));
    tui_node_unref(n);

    n = node("{\"k\":\"toast\",\"p\":{\"text\":\"Saved\",\"action\":\"open-file\"}}");
    tui_paint_env_t *env = tui_paint_env_new();
    const tui_block_t *b = tui_paint_node(env, n, 30, -1);
    char *s = plain_of(b);
    CHECK(str_eq(s, "Saved  [ Open file ]") && b->hits.n == 1 && str_eq(b->hits.v[0].act, "open-file") && b->hits.v[0].col == 7, "toast: %s", s);
    free(s);
    b = tui_paint_node(env, n, 12, -1);
    CHECK(b->rows.n == 1 && b->hits.n == 0, "no room for the button");
    tui_paint_env_free(env);
    tui_node_unref(n);
}

static void test_status(void) {
    static const char BAR[] =
        "{\"k\":\"status\",\"c\":[{\"k\":\"seg\",\"p\":{\"side\":\"left\",\"priority\":5,\"spans\":[{\"t\":\"alpha\"}]}},"
        "{\"k\":\"seg\",\"p\":{\"side\":\"left\",\"priority\":9,\"min\":{\"w\":\"6ch\"},\"spans\":[{\"t\":\"/very/long/path\"}],\"term\":{\"truncate\":\"start\"}}},"
        "{\"k\":\"seg\",\"p\":{\"side\":\"left\",\"priority\":4,\"spans\":[{\"t\":\"beta\"}]}},"
        "{\"k\":\"seg\",\"p\":{\"side\":\"right\",\"priority\":3,\"min\":{\"w\":\"6ch\"},\"spans\":[{\"t\":\"session title\"}]}},"
        "{\"k\":\"seg\",\"p\":{\"side\":\"right\",\"priority\":1,\"spans\":[{\"t\":\"cost\"}]}}]}";
    ROWS(70, BAR, " alpha · /very/long/path · beta                  session title · cost ");
    ROWS(50, BAR, " alpha · /very/long/path · beta   session… · cost ");
    ROWS(42, BAR, " alpha · /very/long/path · beta    sessi… ");
    ROWS(30, BAR, " alpha · …ry/long/path · beta ");
    ROWS(18, BAR, " alpha · …/path ");
    ROWS(9, BAR, " …/path ");
    ROWS(5, "{\"k\":\"seg\",\"p\":{\"spans\":[{\"t\":\"documents\"}]}}", "docu…");
    ROWS(40, "{\"k\":\"seg\",\"p\":{\"icon\":\"folder\",\"spans\":[{\"t\":\"documents\"}]}}", "%s documents", tui_sym_icon("folder"));
}

/* ---------- editor, input ---------- */

typedef struct {
    tui_node_t *node;
    int undos;
} field_t;

static bool field_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    field_t *f = ud;
    const char *text = json_get_str(tui_node_props(n), "text");
    if (ev->type == TUI_EV_UNDO) f->undos++;
    if (ev->type != TUI_EV_EDIT || ev->len != pt_utf16_at(text, strlen(text))) return true;
    size_t from = pt_byte_at(text, ev->from), to = pt_byte_at(text, ev->to);
    char *s = xasprintf("%.*s%.*s%s", (int)from, text, (int)ev->text_len, ev->text, text + to);
    tui_node_set_str(n, "text", s);
    tui_node_set_int(n, "cursor", ev->cursor);
    free(s);
    return true;
}

static void field_open(field_t *f, const char *kind, const char *text, int cursor) {
    *f = (field_t){tui_node_new(kind), 0};
    tui_node_set_str(f->node, "text", text);
    tui_node_set_int(f->node, "cursor", cursor >= 0 ? cursor : pt_utf16_at(text, strlen(text)));
    tui_node_set_handlers(f->node, &(tui_handlers_t){.on_event = field_event, .ud = f});
}

static const char *field_text(const field_t *f) { return json_get_str(tui_node_props(f->node), "text"); }
static int field_cursor(const field_t *f) { return (int)json_get_int(tui_node_props(f->node), "cursor", -1); }

static void field_keys(field_t *f, const char *keys) {
    strvec_t ids = str_split(keys, " ");
    for (size_t i = 0; i < ids.n; i++) press(f->node, ids.v[i], strlen(ids.v[i]) == 1 ? ids.v[i] : NULL);
    strvec_free(&ids);
}

static void field_paste(field_t *f, const char *s) { tui_widget_for(f->node)->paste(f->node, s, strlen(s), NULL); }

#define TEXT_IS(want_, what_) CHECK(str_eq(field_text(&f), want_), "%s: `%s`, want `%s`", what_, field_text(&f), want_)

static void text_after(field_t *f, const char *keys, const char *want) {
    char *before = xstrdup(field_text(f));
    field_keys(f, keys);
    CHECK(str_eq(field_text(f), want), "%s on `%s`: `%s`, want `%s`", keys, before, field_text(f), want);
    free(before);
}

static void caret_after(field_t *f, const char *keys, int want) {
    int before = field_cursor(f);
    field_keys(f, keys);
    CHECK(field_cursor(f) == want, "%s from %d in `%s`: %d, want %d", keys, before, field_text(f), field_cursor(f), want);
}

static void field_rows(const field_t *f, int width, const char *want) {
    char *got = paint_as(f->node, width, (look_t){.focus = f->node});
    CHECK(str_eq(got, want), "field at %d\n--- got\n%s\n--- want\n%s", width, got, want);
    free(got);
}

static void test_fields(void) {
    field_t f;
    field_open(&f, "editor", "alpha beta gamma", 16);
    field_rows(&f, 11, "alpha beta\ngamma▏");
    tui_node_unref(f.node);
    field_open(&f, "editor", "abcdefgh", 8);
    field_rows(&f, 3, "abc\ndef\ngh▏");
    tui_node_unref(f.node);

    field_open(&f, "editor", "hi", -1);
    field_rows(&f, 10, "hi▏");
    field_keys(&f, "home");
    tui_paint_env_t *env = tui_paint_env_new();
    tui_paint_env_set_focus(env, f.node);
    const tui_block_t *b = tui_paint_node(env, f.node, 10, -1);
    CHECK(strstr(b->rows.v[0], "\x1b[7mh\x1b[27m") && b->cursor_row == 0 && b->cursor_col == 0, "caret on a character: %s", b->rows.v[0]);
    tui_paint_env_free(env);
    tui_node_unref(f.node);

    field_open(&f, "editor", "1\n2\n3\n4\n5", 9);
    tui_node_set_int(f.node, "maxLines", 2);
    field_rows(&f, 10, "4\n5▏");
    tui_node_unref(f.node);
    field_open(&f, "input", "abcdefghij", -1);
    field_rows(&f, 5, "ghij▏");
    tui_node_unref(f.node);
    field_open(&f, "input", "", -1);
    tui_node_set_str(f.node, "placeholder", "Search");
    field_rows(&f, 12, "▏     Search"); /* flush right */
    tui_node_unref(f.node);

    /* terminal-only looks: a label in place of its range while the caret is outside, a link */
    field_open(&f, "editor", "[paste 1] ok", -1);
    tui_node_set(f.node, "term", json_parse_str("{\"decor\":[{\"from\":0,\"to\":9,\"label\":\"P1\"},{\"from\":10,\"to\":12,\"href\":\"file:///x\"}]}"));
    field_rows(&f, 30, "P1 ok▏");
    env = tui_paint_env_new();
    tui_hyperlinks_apply_setting("always");
    CHECK(strstr(tui_paint_node(env, f.node, 30, -1)->rows.v[0], "\x1b]8;;file:///x\aok\x1b]8;;\a"), "a linked range");
    tui_paint_env_free(env);
    field_keys(&f, "home");
    field_rows(&f, 30, "[paste 1] ok");
    tui_node_unref(f.node);

    /* words; deleting at a line's edge only joins the lines */
    field_open(&f, "editor", "one_two rock’n’roll\n三字abc", 0);
    caret_after(&f, "alt+f", 7);
    caret_after(&f, "alt+f", 19);
    text_after(&f, "alt+d", "one_two rock’n’roll三字abc");
    caret_after(&f, "alt+f", 21);
    caret_after(&f, "alt+b", 19);
    text_after(&f, "ctrl+w", "one_two 三字abc");
    tui_node_unref(f.node);
    field_open(&f, "editor", "first\nsecond", 6);
    text_after(&f, "ctrl+w", "firstsecond");
    text_after(&f, "ctrl+y", "first\nsecond");
    tui_node_unref(f.node);

    /* kills merge, yank and yank-pop cycle */
    field_open(&f, "editor", "alpha beta gamma", -1);
    text_after(&f, "ctrl+w ctrl+w", "alpha ");
    text_after(&f, "ctrl+y", "alpha beta gamma");
    text_after(&f, "ctrl+a ctrl+k ctrl+y alt+y", "beta gamma");
    text_after(&f, "alt+y", "alpha beta gamma");
    tui_node_unref(f.node);
    field_open(&f, "editor", "ab\ncd", 3);
    text_after(&f, "ctrl+u", "abcd");
    tui_node_unref(f.node);
    field_open(&f, "editor", "ab\ncd", 2);
    text_after(&f, "ctrl+k", "abcd");
    tui_node_unref(f.node);

    /* selections */
    field_open(&f, "editor", "hello", 0);
    field_keys(&f, "shift+right shift+right");
    CHECK(tui_field_anchor(f.node) == 0, "the selection's other end: %d", (int)tui_field_anchor(f.node));
    press(f.node, "shift+y", "Y");
    TEXT_IS("Yllo", "typing over a selection");
    CHECK(tui_field_anchor(f.node) == -1, "typing ends the selection");
    field_keys(&f, "shift+left");
    tui_node_set_str(f.node, "text", "other"); /* the program replaced the draft */
    CHECK(tui_field_anchor(f.node) == -1, "a new draft has no selection");
    tui_node_unref(f.node);
    field_open(&f, "editor", "ab\ncd", 1);
    field_keys(&f, "super+a");
    env = tui_paint_env_new();
    b = tui_paint_node(env, f.node, 10, -1);
    CHECK(b->rows.n == 2 && strstr(b->rows.v[0], "\x1b[7mab\x1b[27m") && strstr(b->rows.v[1], "\x1b[7mcd\x1b[27m"), "all selected: %s", b->rows.v[0]);
    tui_paint_env_free(env);
    text_after(&f, "x y", "xy");
    tui_node_unref(f.node);
    field_open(&f, "input", "abcd", -1);
    field_keys(&f, "super+a");
    field_paste(&f, "e\nf");
    TEXT_IS("e f", "pasting over everything");
    text_after(&f, "super+a delete", "");
    tui_node_unref(f.node);
    field_open(&f, "editor", "", -1);
    field_paste(&f, "a\tb\x1b[49;5u\r\nc\x07\x1b[31md");
    TEXT_IS("a\tb\ncd", "a paste without controls");
    tui_node_unref(f.node);

    /* rows and pages keep a column; past the edges the line's start and end */
    field_open(&f, "editor", "first\nsecond\nx", 14);
    free(paint_as(f.node, 20, (look_t){0}));
    static const struct {
        const char *keys;
        int at;
    } MOVES[] = {{"up", 7}, {"up", 1}, {"end down", 11}, {"down", 14}, {"down", 14}, {"ctrl+a up up up", 0}};
    for (size_t i = 0; i < ARRAY_LEN(MOVES); i++) caret_after(&f, MOVES[i].keys, MOVES[i].at);
    tui_node_unref(f.node);
    field_open(&f, "editor", "abc\ndef\nghi\njkl\nmno", 1);
    tui_node_set_int(f.node, "maxLines", 3);
    free(paint_as(f.node, 20, (look_t){0}));
    static const struct {
        const char *keys;
        int at;
    } PAGES[] = {{"pageup", 1}, {"pagedown", 9}, {"pagedown", 17}, {"pagedown", 17}};
    for (size_t i = 0; i < ARRAY_LEN(PAGES); i++) caret_after(&f, PAGES[i].keys, PAGES[i].at);
    tui_node_unref(f.node);

    field_open(&f, "editor", "a", -1);
    text_after(&f, "shift+enter ctrl+j ctrl+enter", "a\n\n\n");
    CHECK(!press(f.node, "enter", NULL), "Enter is the program's");
    field_keys(&f, "ctrl+-");
    CHECK(f.undos == 1, "undo is the program's");
    tui_node_unref(f.node);
    field_open(&f, "input", "", -1);
    CHECK(!press(f.node, "shift+enter", NULL), "an input has one line");
    tui_node_unref(f.node);
    field_open(&f, "editor", "abc", -1);
    tui_node_set_bool(f.node, "readonly", true);
    CHECK(!press(f.node, "a", "a"), "a readonly field takes no text");
    caret_after(&f, "left", 2);
    tui_node_unref(f.node);

    bind_keys("{\"tui.editor.cursorLeft\":[\"ctrl+h\"],\"tui.editor.deleteWordBackward\":[\"alt+w\"],\"tui.input.newLine\":[\"ctrl+o\"]}");
    field_open(&f, "editor", "one two", -1);
    CHECK(!press(f.node, "left", NULL), "a rebound motion leaves its old key");
    caret_after(&f, "ctrl+h", 6);
    text_after(&f, "ctrl+shift+h X", "one tXo");
    text_after(&f, "ctrl+w alt+w", "one o");
    text_after(&f, "ctrl+j ctrl+o alt+enter", "one \n\no");
    tui_node_unref(f.node);
    bind_keys("{}");
}

/* ---------- picker ---------- */

static void test_picker(void) {
    static const int WINDOWS[][4] = {{20, 10, -1, 8}, {20, 0, -1, 0}, {20, 19, -1, 15}, {3, 2, -1, 0}, {20, 4, 0, 0}, {20, 5, 0, 1},
                                     {20, 3, 1, 1},   {20, 0, 1, 0},  {20, 12, 0, 8},   {8, 7, 6, 3}};
    for (size_t i = 0; i < ARRAY_LEN(WINDOWS); i++) {
        const int *w = WINDOWS[i];
        int start, end;
        pt_scroll_window(w[0], w[1], 5, w[2], &start, &end);
        CHECK(start == w[3] && end == MIN(w[0], start + 5), "window of %d at %d from %d: %d", w[0], w[1], w[2], start);
    }
    char *esc = tui_key_hint("esc");
    ROWS(48, PICKER,
         "╭─ Models ─────────────────────────────────────╮\n│ > Search                                     │\n│ ❯ Alpha     first one                        │\n"
         "│   Beta                                       │\n│   Gamma                                      │\n│                                              │\n"
         "│ about Alpha                                  │\n│ %s close                                      │\n╰──────────────────────────────────────────────╯",
         esc);
    free(esc);
    /* upserts, removals and `order` with a group; a scrollbar; spans keep their styles in `rows`; notes; no title */
    ROWS(24, "{\"k\":\"picker\",\"p\":{\"title\":\"T\",\"selected\":\"c\",\"items\":[{\"id\":\"a\",\"label\":\"A\"},{\"id\":\"b\",\"label\":\"B\"},{\"id\":\"c\",\"label\":\"C\"}],"
             "\"itemsAdd\":[{\"id\":\"a\",\"label\":\"A2\"},{\"id\":\"d\",\"label\":\"D\"}],\"itemsDel\":[\"b\"],\"order\":[\"d\",{\"group\":\"g\",\"label\":\"Group\"},\"b\",\"c\",\"a\"],"
             "\"term\":{\"title\":null,\"maxRows\":3,\"rows\":{\"c\":[{\"t\":\"own \"},{\"t\":\"row\",\"s\":\"dim\"}]},\"notes\":[\"\",\"a note\"]}}}",
         "╭──────────────────────╮\n│ Group              │ │\n│ ❯ own row          █ │\n│   A2               █ │\n│                      │\n│ a note               │\n╰──────────────────────╯");
    ROWS(20, "{\"k\":\"picker\",\"p\":{\"state\":\"loading\"}}", "╭──────────────────╮\n│   Loading…       │\n╰──────────────────╯");
    ROWS(40, "{\"k\":\"picker\",\"p\":{\"selected\":\"a\",\"current\":[\"a\"],\"items\":[{\"id\":\"a\",\"label\":\"A\",\"detail\":\"d\"}],\"term\":{\"layout\":\"inline\",\"hint\":\"go\"}}}",
         "╭──────────────────────────────────────╮\n│ ❯ A (current)  d                     │\n│ go                                   │\n╰──────────────────────────────────────╯");

    EVENTS(PICKER, "down up home end pagedown", "select:b select:c select:c select:c");
    EVENTS(PICKER, "enter escape", "activate:a action:close");
    EVENTS("{\"k\":\"picker\",\"p\":{\"selected\":\"a\",\"items\":[{\"id\":\"a\"},{\"id\":\"b\"}],\"term\":{\"wrap\":false}}}", "up down", "select:b");
    EVENTS("{\"k\":\"picker\",\"p\":{\"items\":[{\"id\":\"a\"},{\"id\":\"b\"}]}}", "down up enter", "select:a select:b");
    bind_keys("{\"tui.select.down\":[\"ctrl+n\"],\"tui.select.confirm\":[\"ctrl+y\"],\"tui.select.cancel\":[\"escape\",\"ctrl+g\"]}");
    EVENTS(PICKER, "down enter", "");
    EVENTS(PICKER, "ctrl+n ctrl+y ctrl+g", "select:b activate:a action:close"); /* an action on Escape runs on every cancel key */
    bind_keys("{\"tui.select.down\":[\"j\"],\"tui.select.cancel\":[\"q\"]}");
    EVENTS(MENU, "down j escape q", "select:a toggle=on");
    bind_keys("{}");

    tui_node_t *n = node(PICKER);
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = log_event});
    sb_clear(&g_log);
    mouse(n, 48, -1, "b", PRESS);
    mouse(n, 48, -1, "a", PRESS);
    mouse(n, 48, -1, NULL, WHEEL_DOWN);
    mouse(n, 48, -1, NULL, WHEEL_UP); /* stays at the start */
    mouse(n, 48, -1, NULL, PRESS);
    CHECK(str_eq(sb_cstr(&g_log), "select:b activate:a select:b"), "picker mouse: %s", sb_cstr(&g_log));
    mouse(n, 48, -1, "b", MOVE);
    CHECK(str_eq(pt_state(n)->hover, "b"), "the row under the pointer");
    mouse(n, 48, -1, NULL, MOVE);
    CHECK(!pt_state(n)->hover, "off the rows");
    tui_node_unref(n);
}

static void own_look(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) { pt_row(out, "own look"); }

/* the footers read a theme's glyphs */
static void test_footers(void) {
    static const char KEYS[] = "{\"k\":\"picker\",\"p\":{\"items\":[{\"id\":\"a\",\"label\":\"A\"}],\"actions\":[{\"id\":\"1\",\"label\":\"Choose\",\"keys\":[\"left\",\"right\"]},"
                               "{\"id\":\"2\",\"label\":\"Open\",\"keys\":[\"alt\",\"enter\"]},{\"id\":\"3\",\"label\":\"Move\",\"keys\":[\"ctrl+up\",\"ctrl+down\"]},"
                               "{\"id\":\"4\",\"label\":\"Off\",\"keys\":[\"x\"],\"disabled\":true}]}}";
    static const char CLOSE[] = "{\"k\":\"picker\",\"p\":{\"items\":[{\"id\":\"a\",\"label\":\"A\"}],\"actions\":[{\"id\":\"close\",\"label\":\"Close\",\"keys\":[\"escape\"]}]}}";
    static const char PREFS[] = "{\"k\":\"prefs\",\"p\":{\"title\":\"Settings\",\"page\":\"a\",\"pages\":[{\"id\":\"a\",\"label\":\"A\"},{\"id\":\"b\",\"label\":\"B\"}],\"sections\":["
                                "{\"id\":\"s1\",\"title\":\"S1\",\"rows\":[{\"id\":\"x\",\"label\":\"x\",\"control\":{\"k\":\"switch\",\"on\":true}}]},"
                                "{\"id\":\"s2\",\"title\":\"S2\",\"rows\":[{\"id\":\"y\",\"label\":\"y\",\"control\":{\"k\":\"switch\",\"on\":true}}]}]%s}}";
    static const struct {
        const char *preset, *overrides, *json, *want, *never;
    } CASES[] = {
        {"ascii", NULL, KEYS, "Left/Right choose · Alt+Enter open · Ctrl+Up/Ctrl+Down move ", "off"},
        {"nerd", "{\"key.esc\":\"⎋\"}", CLOSE, "⎋ close", NULL},
        {"nerd", "{\"key.esc\":\"\"}", CLOSE, "│ close", NULL},
        {"ascii", NULL, PREFS, "Enter/Space to change · Tab to jump sections · Left/Right to switch tabs · Type to search · Esc to close", NULL},
        {"unicode", NULL, PREFS, "⏎/␣ to change · ⇥ to jump sections · ←/→ to switch tabs", NULL},
        {"unicode", "{\"key.up\":\"\"}", "focus", "↓ to jump sections · ⇥/⏎ to settings", "/↓"},
        {"unicode", "{\"key.up\":\"\",\"key.down\":\"\"}", "focus", "⇥/⏎ to settings · ←/→ to switch tabs", "to jump sections"},
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        json_t *overrides = CASES[i].overrides ? json_parse_str(CASES[i].overrides) : NULL;
        tui_sym_set_preset(CASES[i].preset);
        tui_sym_set_overrides(overrides);
        json_free(overrides);
        bool focus = str_eq(CASES[i].json, "focus");
        char *json = str_replace(focus ? PREFS : CASES[i].json, "%s", focus ? ",\"term\":{\"sectionFocus\":true}" : "");
        tui_node_t *n = node(json);
        char *s = paint_as(n, 120, (look_t){.height = 20});
        CHECK(strstr(s, CASES[i].want) && !(CASES[i].never && strstr(s, CASES[i].never)), "footer %zu lacks `%s`:\n%s", i, CASES[i].want, s);
        free(s);
        free(json);
        tui_node_unref(n);
    }
    tui_sym_set_overrides(NULL);
    tui_sym_set_preset("unicode");

    tui_painter_define("picker:own", own_look);
    ROWS(30, "{\"k\":\"picker\",\"p\":{\"term\":{\"look\":\"own\"}}}", "own look");
}

/* ---------- prefs ---------- */

#define ROW(id_, control_) "{\"id\":\"" id_ "\",\"label\":\"" id_ "\"," control_ "}"
#define CONTROL(json_) "\"control\":{" json_ "}"
#define OPTIONS "\"options\":[{\"value\":\"x\",\"label\":\"X\"},{\"value\":\"y\",\"label\":\"Y\"},{\"value\":\"z\",\"label\":\"Z\"}]"
#define WINDOW(extra_)                                                                                                                  \
    "{\"k\":\"prefs\",\"p\":{\"title\":\"Settings\",\"page\":\"a\",\"pages\":[{\"id\":\"a\",\"label\":\"A\"},{\"id\":\"no\",\"label\":\"N\",\"disabled\":\"off\"}," \
    "{\"id\":\"b\",\"label\":\"B\"}],\"sections\":[{\"id\":\"s1\",\"title\":\"First\",\"page\":\"b\",\"rows\":["                           \
    ROW("sw", "\"hint\":\"what it does\",\"warning\":\"careful\"," CONTROL("\"k\":\"switch\",\"on\":true")) ","                             \
    ROW("plain", CONTROL("\"k\":\"choice\",\"value\":\"z\"," OPTIONS)) ","                                                                 \
    ROW("menu", "\"changed\":true," CONTROL("\"k\":\"choice\",\"style\":\"menu\",\"value\":\"y\"," OPTIONS)) "]},"                          \
    "{\"id\":\"s2\",\"title\":\"Second\",\"page\":\"a\",\"rows\":["                                                                       \
    ROW("num", CONTROL("\"k\":\"number\",\"value\":10,\"labels\":{\"10\":\"ten\",\"2\":\"two\"}")) ","                                     \
    ROW("txt", CONTROL("\"k\":\"text\",\"value\":\"abc\"")) ","                                                                           \
    ROW("order", CONTROL("\"k\":\"multi\",\"ordered\":true,\"values\":[\"y\",\"x\"]," OPTIONS)) ","                                        \
    ROW("many", CONTROL("\"k\":\"multi\",\"values\":[]," OPTIONS)) ","                                                                    \
    ROW("run", CONTROL("\"k\":\"action\",\"label\":\"Reset\",\"act\":\"reset\"")) "]}]" extra_ "}}"

/* the rows of a window, without its frame */
static char *window_of(const char *json, int width, int height) {
    tui_node_t *n = node(json);
    char *s = paint_as(n, width, (look_t){.height = height});
    strvec_t rows = str_split(s, "\n");
    sb_t b = SB_INIT;
    CHECK((int)rows.n == height, "a window of %d rows, want %d", (int)rows.n, height);
    for (size_t i = 0; i < rows.n; i++) {
        const char *row = rows.v[i];
        CHECK(tui_visible_width(row) == width, "row %zu is %d cells: %s", i, tui_visible_width(row), row);
        if (!str_starts(row, "│ ")) continue;
        char *inner = xstrndup(row + 4, strlen(row) - 8), *end = inner + strlen(inner);
        while (end > inner && end[-1] == ' ') *--end = 0;
        sb_appendf(&b, "%s\n", inner);
        free(inner);
    }
    strvec_free(&rows);
    free(s);
    tui_node_unref(n);
    return sb_detach(&b);
}

#define HAS(json_, width_, height_, ...)                                                                               \
    do {                                                                                                               \
        char *got_ = window_of(json_, width_, height_), *want_ = xasprintf(__VA_ARGS__);                               \
        CHECK(strstr(got_, want_), "prefs lacks\n%s\n--- got\n%s", want_, got_);                                       \
        free(got_);                                                                                                    \
        free(want_);                                                                                                   \
    } while (0)

static void test_prefs(void) {
    const char *warn = tui_sym("status.warning");
    static const char PLAIN[] = WINDOW("");
    /* narrow: headings between the rows, the selected row's warning and hint under them */
    HAS(PLAIN, 50, 26,
        "  First\n❯ sw %s   true\n  plain  z\n  menu   y\n  Second\n  num    ten\n  txt    abc\n  order  Y → X\n  many   none\n  run    Reset\n", warn);
    HAS(PLAIN, 50, 26, "\n  %s careful\n  what it does\n", warn);
    /* wide: a sidebar beside them */
    HAS(PLAIN, 90, 26, "  First   │   First\n  Second  │ ❯ sw %s   true\n          │   plain  z\n", warn);
    HAS(WINDOW(",\"term\":{\"sectionFocus\":true,\"selected\":\"txt\"}"), 90, 26, "  First   │   First\n❯ Second  │   sw %s   true\n", warn);
    /* the list scrolls around the focus */
    HAS(WINDOW(",\"focus\":\"run\""), 50, 14, "  order  Y → X                               │\n  many   none                                │\n❯ run    Reset                               █\n");
    HAS(WINDOW(",\"term\":{\"headless\":[\"s1\"],\"values\":{\"sw\":\"yes\"}}"), 50, 26, "❯ sw %s   yes\n", warn);
    /* the pages with results first */
    HAS(WINDOW(",\"query\":\"q\""), 90, 26, "  B (3)     A (5)     N\n");
    HAS(WINDOW(",\"query\":\"q\""), 90, 26, "  B\n❯ sw %s   true\n", warn);
    HAS(WINDOW(",\"query\":\"q\""), 90, 26, "8 matches\n");
    HAS(WINDOW(",\"query\":\"q\",\"term\":{\"order\":[\"run\",\"gone\",\"sw\"]}"), 90, 26, "  A\n❯ run   Reset\n   B\n  sw %s  true\n", warn);

    char *enter = tui_key_hint("enter"), *esc = tui_key_hint("escape");
    HAS(WINDOW(",\"editing\":{\"row\":\"menu\",\"option\":\"y\"}"), 60, 26, "menu\n\n  X\n❯ Y\n  Z\n\n  %s to select · %s to go back\n", enter, esc);
    HAS(WINDOW(",\"editing\":{\"row\":\"num\",\"option\":\"10\"}"), 60, 26, "num\n\n  two\n❯ ten\n");
    HAS(WINDOW(",\"editing\":{\"row\":\"menu\",\"draft\":\"yy\"}"), 60, 26, "\n %s yy\n❯ X\n", tui_sym_icon("search"));
    HAS(WINDOW(",\"editing\":{\"row\":\"order\",\"option\":\"x\"}"), 60, 26, "order\n\n❯  2. X\n   1. Y\n   ·  Z\n");
    HAS(WINDOW(",\"editing\":{\"row\":\"many\",\"option\":\"z\"}"), 60, 26, "many\n\n   ○  X\n   ○  Y\n❯  ○  Z\n");
    HAS(WINDOW(",\"editing\":{\"row\":\"txt\",\"draft\":\"new\"},\"term\":{\"error\":\"bad\\nvalue\"}"), 60, 26,
        "txt\n\n> new\n\nbad value\n  %s to save · %s to cancel · Clear field to unset\n", enter, esc);
    free(enter), free(esc);

    EVENTS(PLAIN, "down up pagedown pageup", "select:plain select:run select:num select:num");
    EVENTS(PLAIN, "enter escape right left", "change:sw=false action:close action:page=b action:page=b"); /* past the disabled page */
    EVENTS(WINDOW(",\"focus\":\"plain\""), "space", "change:plain=\"x\"");
    EVENTS(WINDOW(",\"focus\":\"menu\""), "enter", "activate:menu");
    EVENTS(WINDOW(",\"focus\":\"run\""), "enter", "action:reset=run");
    EVENTS(WINDOW(",\"role\":\"own\""), "enter down", "");
    EVENTS(WINDOW(",\"editing\":{\"row\":\"menu\",\"option\":\"y\"}"), "down up home enter escape",
           "select:menu=z select:menu=x select:menu=x change:menu=\"y\" action:close=menu");
    EVENTS(WINDOW(",\"editing\":{\"row\":\"num\",\"option\":\"2\"}"), "enter", "change:num=2");
    EVENTS(WINDOW(",\"editing\":{\"row\":\"txt\"}"), "enter a", "");
    EVENTS(WINDOW(",\"editing\":{\"row\":\"order\",\"option\":\"x\"}"), "space left right 1 2",
           "change:order=[\"y\"] change:order=[\"x\",\"y\"] change:order=[\"x\",\"y\"] change:order=[\"y\",\"x\"]");
    EVENTS(WINDOW(",\"editing\":{\"row\":\"many\",\"option\":\"z\"}"), "space 1", "change:many=[\"z\"]");

    tui_node_t *n = node(PLAIN);
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = log_event});
    sb_clear(&g_log);
    mouse(n, 90, 26, "row:plain", PRESS);
    mouse(n, 90, 26, "row:sw", PRESS); /* the focused one: as Enter */
    mouse(n, 90, 26, "jump:num", PRESS);
    mouse(n, 90, 26, "jump:sw", PRESS);
    mouse(n, 90, 26, "tab:b", PRESS);
    mouse(n, 90, 26, "tab:a", PRESS);
    mouse(n, 90, 26, "content", WHEEL_DOWN);
    mouse(n, 90, 26, "content", WHEEL_UP);
    CHECK(str_eq(sb_cstr(&g_log), "select:plain change:sw=false select:num action:page=b select:plain"), "prefs mouse: %s", sb_cstr(&g_log));
    mouse(n, 90, 26, "row:plain", MOVE);
    CHECK(str_eq(pt_state(n)->hover, "plain"), "the row under the pointer");
    mouse(n, 90, 26, "tab:b", MOVE);
    CHECK(!pt_state(n)->hover && str_eq(pt_state(n)->tab_hover, "b"), "the page under the pointer");
    mouse(n, 90, 26, "window", MOVE);
    CHECK(!pt_state(n)->tab_hover, "nothing under the pointer");
    tui_node_unref(n);

    /* a press highlights, the release toggles, or drops the pressed member of an ordered list before the one under it */
    n = node(WINDOW(",\"editing\":{\"row\":\"order\",\"option\":\"x\"}"));
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = log_event});
    sb_clear(&g_log);
    mouse(n, 90, 26, "opt:x", PRESS);
    mouse(n, 90, 26, "opt:x", RELEASE);
    mouse(n, 90, 26, "opt:x", PRESS);
    mouse(n, 90, 26, "opt:y", DRAG);
    mouse(n, 90, 26, "opt:y", RELEASE);
    mouse(n, 90, 26, "opt:x", RELEASE);
    mouse(n, 90, 26, "opt:x", WHEEL_UP);
    CHECK(str_eq(sb_cstr(&g_log), "change:order=[\"y\"] change:order=[\"x\",\"y\"] select:order=z"), "reordering: %s", sb_cstr(&g_log));
    tui_node_unref(n);
}

/* ---------- the paint cache ---------- */

static int g_paints;
static void counting(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    g_paints++;
    if (tui_paint_focused(cx, n)) pt_row(out, "focused");
}

static void counting_seconds(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    g_paints++;
    pt_row(out, tui_paint_seconds(cx) >= 2000 ? "late" : "early");
}

/* a clock that asks for no frames is right in the first one of each second */
static void test_seconds(void) {
    tui_painter_define_role("text", "test.seconds", false, counting_seconds);
    tui_node_t *n = node("{\"k\":\"text\",\"p\":{\"role\":\"test.seconds\"}}");
    tui_paint_env_t *env = tui_paint_env_new();
    g_paints = 0;
    tui_paint_env_set_now(env, 1100);
    tui_paint_node(env, n, 10, -1);
    CHECK(tui_paint_env_tick(env) == 0, "it asks for frames");
    tui_paint_env_set_now(env, 1900);
    tui_paint_node(env, n, 10, -1);
    CHECK(g_paints == 1, "painted again within the second");
    tui_paint_env_set_now(env, 2010);
    CHECK(str_eq(tui_paint_node(env, n, 10, -1)->rows.v[0], "late") && g_paints == 2, "not painted in the next one");
    tui_node_unref(n);
    tui_paint_env_free(env);
}

static void test_cache(void) {
    tui_painter_define_role("text", "test.count", true, counting);
    tui_node_t *n = node("{\"k\":\"col\",\"c\":[{\"k\":\"text\",\"p\":{\"role\":\"test.count.a\"}},{\"k\":\"text\",\"p\":{\"text\":\"x\"}}]}");
    tui_paint_env_t *env = tui_paint_env_new();
    g_paints = 0;
    tui_paint_node(env, n, 10, -1);
    tui_node_set_str(tui_node_at(n, 1), "text", "y");
    const tui_block_t *b = tui_paint_node(env, n, 10, -1);
    CHECK(g_paints == 1 && b->rows.n == 1 && str_eq(b->rows.v[0], "y"), "a sibling's change repaints only it: %d", g_paints);
    tui_paint_env_set_now(env, 5);
    tui_paint_node(env, n, 10, -1);
    CHECK(g_paints == 1, "the clock repaints what reads it");
    tui_paint_env_set_focus(env, tui_node_at(n, 0));
    CHECK(tui_paint_node(env, n, 10, -1)->rows.n == 2 && g_paints == 2, "the focus repaints what reads it");
    tui_paint_env_bump(env);
    tui_paint_node(env, n, 10, -1);
    CHECK(g_paints == 3, "a new theme repaints everything");
    tui_node_set_bool(n, "hidden", true);
    CHECK(tui_paint_node(env, n, 10, -1)->rows.n == 0, "a hidden node has no rows");
    tui_paint_env_free(env);
    tui_node_unref(n);
}

int main(void) {
    setenv("OMC_PLATFORM", "linux", 1);
    tui_theme_set(tui_theme_builtin("dark", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    test_cache();
    test_seconds();
    test_widths();
    test_facts();
    test_gauges();
    test_motion();
    test_containers();
    test_checklist();
    test_ansi_clean();
    test_text_kinds();
    test_md();
    test_chrome();
    test_status();
    test_fields();
    test_picker();
    test_footers();
    test_prefs();
    sb_free(&g_log);
    if (failures) {
        fprintf(stderr, "test_paint: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_paint: ok\n");
    return 0;
}
