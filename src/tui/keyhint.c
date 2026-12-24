/* keyhint.c - key names as the UI shows them (port of omp packages/tui/src/theme/keys.ts formatKey). */
#include "tui/keyhint.h"

#include <ctype.h>

#include "tui/symbols.h"

static const char *glyph(const char *preset, const char *key) { return preset ? tui_sym_in(preset, key) : tui_sym(key); }

char *tui_key_hint_in(const char *key, const char *preset, bool mac) {
    static const char *const MODS[4][3] = {
        {"ctrl", "key.ctrl", "key.ctrlMac"}, {"alt", "key.alt", "key.altMac"}, {"shift", "key.shift", "key.shift"}, {"super", "key.super", "key.superMac"}};
    static const char *const KEYS[][2] = {{"esc", "key.esc"},     {"escape", "key.esc"}, {"enter", "key.enter"},
                                          {"return", "key.enter"}, {"space", "key.space"}, {"tab", "key.tab"},
                                          {"backspace", "key.backspace"}, {"delete", "key.delete"}, {"up", "key.up"},
                                          {"down", "key.down"},   {"left", "key.left"},  {"right", "key.right"}};
    static const char *const WORDS[][2] = {{"home", "Home"}, {"end", "End"}, {"pageup", "PgUp"}, {"pagedown", "PgDn"}, {"insert", "Ins"}};
    strvec_t parts = {0};
    size_t kl = strlen(key);
    bool plus_key = kl > 0 && key[kl - 1] == '+';
    char *k = xstrndup(key, plus_key ? kl - 1 : kl);
    for (char *p = k, *q; p; p = q) {
        q = strchr(p, '+');
        if (q) *q++ = 0;
        if (*p || !q) strvec_push(&parts, p);
    }
    free(k);
    if (plus_key) {
        if (parts.n) parts.n--, free(parts.v[parts.n]);
        strvec_push(&parts, "+");
    }
    if (!parts.n) {
        strvec_free(&parts);
        return xstrdup("");
    }
    /* the base key first: a key a theme blanks (symbols.overrides "") draws its chord as nothing, so its modifiers
     * never dangle without it (omp 6e040cec4f) */
    char *base = parts.v[parts.n - 1];
    sb_t lab = SB_INIT;
    char *lower = str_lower(base);
    bool done = false;
    for (int m = 0; m < 4 && !done; m++)
        if (str_eq(lower, MODS[m][0])) sb_append(&lab, glyph(preset, MODS[m][mac ? 2 : 1])), done = true;
    for (size_t i = 0; i < ARRAY_LEN(KEYS) && !done; i++)
        if (str_eq(lower, KEYS[i][0])) sb_append(&lab, glyph(preset, KEYS[i][1])), done = true;
    for (size_t i = 0; i < ARRAY_LEN(WORDS) && !done; i++)
        if (str_eq(lower, WORDS[i][0])) sb_append(&lab, WORDS[i][1]), done = true;
    if (!done) {
        if (strlen(base) == 1) {
            sb_putc(&lab, parts.n == 1 ? base[0] : (char)toupper((unsigned char)base[0]));
        } else {
            sb_putc(&lab, (char)toupper((unsigned char)base[0]));
            sb_append(&lab, base + 1);
        }
    }
    free(lower);
    sb_t b = SB_INIT;
    if (lab.len) {
        for (int m = 0; m < 4; m++) {
            bool has = false;
            for (size_t i = 0; i + 1 < parts.n; i++)
                if (str_ieq(parts.v[i], MODS[m][0])) has = true;
            if (!has) continue;
            const char *label = glyph(preset, MODS[m][mac ? 2 : 1]);
            if (!*label) continue; /* a blanked modifier keeps no joiner (omp 7bcde47caf) */
            bool letter = false;
            for (const char *c = label; *c; c++)
                if (isalnum((unsigned char)*c)) letter = true;
            sb_append(&b, label);
            sb_append(&b, letter ? "+" : glyph(preset, "key.joiner"));
        }
        sb_append(&b, sb_cstr(&lab));
    }
    sb_free(&lab);
    strvec_free(&parts);
    return sb_detach(&b);
}

char *tui_key_hint(const char *key) { return tui_key_hint_in(key, NULL, omc_platform_darwin()); }
