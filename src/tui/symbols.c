/* symbols.c - glyph presets from the embedded upstream symbol table. */
#include "tui/symbols.h"

#include "core/embed.h"
#include "core/json.h"
#include "tui/ansi.h"

#include <pthread.h>

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static json_t *g_table;
static const json_t *g_active;   /* presets.<name> */
static const json_t *g_spinners; /* spinners.<name> */
static char g_preset[16] = "unicode";
static char g_asked[16] = "unicode"; /* tui_sym_set_preset(), while the terminal's own choice rules */
static bool g_terminal_rules;        /* tui_sym_set_terminal_preset() */
static VEC(const char *) g_frames[2];
/* omc extension (statusLine.contextIcon): the Nerd Font context icon as the OS logo; NULL keeps the preset's glyph */
static const char *g_context_icon;

/* How the terminal draws emoji-capable glyphs (omp EmojiSupport, c589710b61): `vs16_wide` when it advances a
 * glyph + U+FE0F two cells, `bare_fits` when a bare text-default pictograph fits one cell. The interactive mode sets
 * them from the terminal profile (unknown terminals: no U+FE0F forms, one-cell slots use their fallbacks); other
 * surfaces keep the bare glyphs. */
static bool g_vs16_wide, g_bare_fits = true; /* until the interactive mode resolves its terminal: bare glyphs */
static json_t *g_formed;          /* key -> emoji form of the active preset's glyph (built on demand) */
/* a theme's symbols.overrides (ThemeSymbols): keys of the preset table drawn as written, "" included; NULL: none */
static json_t *g_overrides;
static VEC(json_t *) g_retired;   /* superseded caches: a caller may still hold one of their strings */
static pthread_mutex_t g_form_mu = PTHREAD_MUTEX_INITIALIZER;

/* symbols.json `fallbacks`: one-cell slot keys -> the plain text glyph drawn where a bare emoji glyph would spill */
static const char *const FALLBACKS[][2] = {{"status.success", "\xe2\x9c\x93"}, {"status.done", "\xe2\x9c\x93"},
                                           {"status.warning", "\xe2\x96\xb2"}, {"status.aborted", "\xe2\x96\xa0"},
                                           {"checkbox.checked", "\xe2\x96\xa3"}};

static void retire_forms(void) {
    if (g_formed) vec_push(&g_retired, g_formed);
    g_formed = NULL;
}

static void load(void) {
    size_t len = 0;
    const char *data = embed_get("assets/tui/symbols.json", &len);
    g_table = data ? json_parse(data, len, NULL) : json_obj();
    g_active = json_get(json_get(g_table, "presets"), g_preset);
    g_spinners = json_get(json_get(g_table, "spinners"), g_preset);
}

static void rebuild_frames(void) {
    const char *types[2] = {"status", "activity"};
    for (int t = 0; t < 2; t++) {
        g_frames[t].n = 0;
        json_t *x;
        json_arr_foreach(json_get_arr(g_spinners, types[t]), i, x) if (json_is_str(x)) vec_push(&g_frames[t], json_sv(x));
    }
}

static bool use_preset(const char *preset) {
    const json_t *p = json_get(json_get(g_table, "presets"), preset);
    if (!p) return false;
    snprintf(g_preset, sizeof g_preset, "%s", preset);
    pthread_mutex_lock(&g_form_mu);
    retire_forms();
    pthread_mutex_unlock(&g_form_mu);
    g_active = p;
    g_spinners = json_get(json_get(g_table, "spinners"), preset);
    rebuild_frames();
    return true;
}

bool tui_sym_set_preset(const char *preset) {
    pthread_once(&g_once, load);
    if (!preset) return false;
    if (g_terminal_rules ? !json_get(json_get(g_table, "presets"), preset) : !use_preset(preset)) return false;
    snprintf(g_asked, sizeof g_asked, "%s", preset);
    return true;
}

void tui_sym_set_terminal_preset(const char *preset) {
    pthread_once(&g_once, load);
    g_terminal_rules = preset != NULL;
    use_preset(preset ? preset : g_asked);
}

const char *tui_sym_preset(void) { return g_preset; }

void tui_sym_set_context_icon(const char *mode) {
    /* nf-dev-linux, nf-dev-apple, nf-dev-windows (omp's own icon.context) */
    static const char LINUX[] = "\xee\x9c\x92", APPLE[] = "\xee\x9c\x91", WINDOWS[] = "\xee\x9c\x8f";
    if (!mode || !*mode || str_eq(mode, "auto")) {
#ifdef _WIN32
        g_context_icon = WINDOWS;
#else
        g_context_icon = omc_platform_darwin() ? APPLE : LINUX;
#endif
    } else if (str_eq(mode, "linux")) g_context_icon = LINUX;
    else if (str_eq(mode, "macos")) g_context_icon = APPLE;
    else if (str_eq(mode, "windows")) g_context_icon = WINDOWS;
    else g_context_icon = NULL;
}

void tui_sym_set_emoji(bool vs16_wide, bool bare_fits) {
    pthread_mutex_lock(&g_form_mu);
    if (g_vs16_wide != vs16_wide || g_bare_fits != bare_fits) retire_forms();
    g_vs16_wide = vs16_wide;
    g_bare_fits = bare_fits;
    pthread_mutex_unlock(&g_form_mu);
}

/* emojiForm: one-cell slots stay bare when that fits, else take their fallback; icons (status/icon/cmd/tab/tool/lang/
 * chip keys) take U+FE0F when the terminal advances it two cells; everything else stays bare (variation selectors
 * dropped) */
static char *emoji_form(const char *key, const char *glyph) {
    bool any = false;
    for (const char *p = glyph; *p && !any;) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        any = tui_text_emoji(cp);
        p += k > 0 ? k : 1;
    }
    if (!any) return NULL;
    const char *fallback = NULL;
    for (size_t i = 0; i < ARRAY_LEN(FALLBACKS); i++)
        if (str_eq(key, FALLBACKS[i][0])) fallback = FALLBACKS[i][1];
    if (fallback && !g_bare_fits) return xstrdup(fallback);
    static const char *const ICON_GROUPS[] = {"status.", "icon.", "cmd.", "tab.", "tool.", "lang.", "chip."};
    bool icon = false;
    for (size_t i = 0; i < ARRAY_LEN(ICON_GROUPS) && !icon; i++) icon = str_starts(key, ICON_GROUPS[i]);
    bool wide = !fallback && g_vs16_wide && icon;
    sb_t b = SB_INIT;
    for (const char *p = glyph; *p;) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        if (k <= 0) k = 1;
        sb_appendn(&b, p, (size_t)k);
        p += k;
        if (!tui_text_emoji(cp)) continue;
        uint32_t next = 0;
        int nk = *p ? utf8_decode(p, strlen(p), &next) : 0;
        if (nk > 0 && (next == 0xFE0E || next == 0xFE0F)) p += nk;
        if (wide) sb_append(&b, "\xef\xb8\x8f");
    }
    return sb_detach(&b);
}

const char *tui_sym_icon(const char *name) {
    if (tui_sym_known(name)) return tui_sym(name);
    static const char *const GROUPS[] = {"icon.", "cmd."};
    for (size_t i = 0; i < ARRAY_LEN(GROUPS); i++) {
        char *k = xasprintf("%s%s", GROUPS[i], name);
        const char *v = tui_sym_known(k) ? tui_sym(k) : NULL;
        free(k);
        if (v) return v;
    }
    return "";
}

const char *tui_sym(const char *key) {
    pthread_once(&g_once, load);
    if (g_overrides) {
        /* a theme's override is drawn as written (a blank one draws nothing); `status.done` aliases `status.success`
         * unless a theme overrides it */
        const char *o = json_get_str(g_overrides, key);
        if (!o && str_eq(key, "status.done") && json_get_str(g_active, key)) o = json_get_str(g_overrides, "status.success");
        if (o) return o;
    }
    if (g_context_icon && str_eq(g_preset, "nerd") && str_eq(key, "icon.context")) return g_context_icon;
    const char *v = json_get_str(g_active, key);
    if (!v) return "";
    pthread_mutex_lock(&g_form_mu);
    if (!g_formed) g_formed = json_obj();
    const char *f = json_get_str(g_formed, key);
    if (!f) {
        char *form = emoji_form(key, v);
        json_set_str(g_formed, key, form ? form : v);
        free(form);
        f = json_get_str(g_formed, key);
    }
    pthread_mutex_unlock(&g_form_mu);
    return f ? f : v;
}

const char *tui_sym_in(const char *preset, const char *key) {
    pthread_once(&g_once, load);
    const char *v = json_get_str(json_get(json_get(g_table, "presets"), preset ? preset : ""), key);
    return v ? v : "";
}

bool tui_sym_known(const char *key) {
    pthread_once(&g_once, load);
    return json_get_str(g_active, key) != NULL;
}

void tui_sym_set_overrides(const json_t *overrides) {
    pthread_once(&g_once, load);
    json_t *o = NULL;
    const char *k;
    json_t *v;
    json_obj_foreach(overrides, i, k, v) {
        if (!json_is_str(v) || !json_get_str(g_active, k)) continue; /* "Invalid symbol key in override" */
        if (!o) o = json_obj();
        json_set_str(o, k, json_sv(v));
    }
    pthread_mutex_lock(&g_form_mu);
    if (g_overrides) vec_push(&g_retired, g_overrides); /* a caller may still hold one of its strings */
    g_overrides = o;
    pthread_mutex_unlock(&g_form_mu);
}

size_t tui_sym_spinner(const char *type, const char *const **frames) {
    pthread_once(&g_once, load);
    int t = str_eq(type, "activity") ? 1 : 0;
    if (!g_frames[t].n) rebuild_frames();
    *frames = g_frames[t].v;
    return g_frames[t].n;
}
