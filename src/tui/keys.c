/* keys.c - terminal input decoder + keybinding matcher. */
#include "tui/keys.h"
#include "core/fs.h"

#include <ctype.h>

void tui_key_free(tui_key_t *k) {
    if (!k) return;
    free(k->text);
    k->text = NULL;
    k->text_len = 0;
}

static void key_set_text(tui_key_t *k, const char *s, size_t n) {
    free(k->text);
    k->text = xstrndup(s, n);
    k->text_len = n;
}

static void key_set_cp_text(tui_key_t *k, uint32_t cp) {
    char b[4];
    int n = utf8_encode(cp, b);
    key_set_text(k, b, (size_t)n);
}

const char *tui_key_text(const tui_key_t *k) {
    if (k->kind == TUI_KEY_PASTE) return k->text;
    if (k->kind != TUI_KEY_CHAR) return NULL;
    if (k->mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER)) return NULL;
    return k->text;
}

/* ---------- key ids ---------- */

static const char *SHIFTED_SYMBOLS = "!@#$%^&*()_+{}|:<>?~\"";

static void append_mods(sb_t *b, unsigned mods) {
    if (mods & TUI_MOD_CTRL) sb_append(b, "ctrl+");
    if (mods & TUI_MOD_SHIFT) sb_append(b, "shift+");
    if (mods & TUI_MOD_ALT) sb_append(b, "alt+");
    if (mods & TUI_MOD_SUPER) sb_append(b, "super+");
}

static const char *kind_name(tui_key_kind_t k) {
    switch (k) {
    case TUI_KEY_ENTER: return "enter";
    case TUI_KEY_TAB: return "tab";
    case TUI_KEY_BACKSPACE: return "backspace";
    case TUI_KEY_ESCAPE: return "escape";
    case TUI_KEY_UP: return "up";
    case TUI_KEY_DOWN: return "down";
    case TUI_KEY_LEFT: return "left";
    case TUI_KEY_RIGHT: return "right";
    case TUI_KEY_HOME: return "home";
    case TUI_KEY_END: return "end";
    case TUI_KEY_PAGEUP: return "pageup";
    case TUI_KEY_PAGEDOWN: return "pagedown";
    case TUI_KEY_INSERT: return "insert";
    case TUI_KEY_DELETE: return "delete";
    case TUI_KEY_CLEAR: return "clear";
    default: return NULL;
    }
}

void tui_key_id(const tui_key_t *k, char *buf, size_t cap) {
    if (!cap) return;
    buf[0] = 0;
    sb_t b = SB_INIT;
    unsigned mods = k->mods;
    char base[16] = {0};
    if (k->kind == TUI_KEY_CHAR) {
        uint32_t cp = k->codepoint;
        if (cp >= 'A' && cp <= 'Z') {
            cp = cp - 'A' + 'a';
            mods |= TUI_MOD_SHIFT;
        }
        if (cp == ' ') strcpy(base, "space");
        else {
            int n = utf8_encode(cp, base);
            base[n] = 0;
        }
    } else if (k->kind == TUI_KEY_F) {
        snprintf(base, sizeof base, "f%u", (unsigned)k->codepoint);
    } else {
        const char *nm = kind_name(k->kind);
        if (!nm) return;
        snprintf(base, sizeof base, "%s", nm);
    }
    append_mods(&b, mods);
    sb_append(&b, base);
    snprintf(buf, cap, "%s", sb_cstr(&b));
    sb_free(&b);
}

static bool parse_mod(const char *t, size_t n, unsigned *m) {
    char low[16];
    if (n >= sizeof low) return false;
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)t[i]);
    low[n] = 0;
    if (!strcmp(low, "ctrl") || !strcmp(low, "control") || !strcmp(low, "c")) *m |= TUI_MOD_CTRL;
    else if (!strcmp(low, "shift") || !strcmp(low, "s")) *m |= TUI_MOD_SHIFT;
    else if (!strcmp(low, "alt") || !strcmp(low, "meta") || !strcmp(low, "option") || !strcmp(low, "opt") ||
             !strcmp(low, "m"))
        *m |= TUI_MOD_ALT;
    else if (!strcmp(low, "super") || !strcmp(low, "cmd") || !strcmp(low, "win") || !strcmp(low, "command"))
        *m |= TUI_MOD_SUPER;
    else return false;
    return true;
}

bool tui_key_canonical(const char *spec, char *buf, size_t cap) {
    if (!spec || !*spec || !cap) return false;
    size_t n = strlen(spec);
    unsigned mods = 0;
    size_t start = 0;
    /* modifiers: every '+'-terminated token before the last one */
    for (;;) {
        const char *plus = memchr(spec + start, '+', n - start);
        if (!plus) break;
        size_t tl = (size_t)(plus - (spec + start));
        if (tl == 0) break;             /* "++" -> base "+" */
        if (plus + 1 == spec + n) break; /* trailing '+': base is "+"? handled below */
        if (!parse_mod(spec + start, tl, &mods)) return false;
        start += tl + 1;
    }
    const char *base = spec + start;
    size_t bl = n - start;
    if (bl > 1 && base[bl - 1] == '+' && base[0] != '+') {
        /* "ctrl+" malformed */
        if (!parse_mod(base, bl - 1, &mods)) return false;
        base = "+";
        bl = 1;
    }
    if (bl == 0) return false;
    char low[32];
    if (bl >= sizeof low) return false;
    for (size_t i = 0; i < bl; i++) low[i] = (char)tolower((unsigned char)base[i]);
    low[bl] = 0;
    if (bl == 1 && base[0] >= 'A' && base[0] <= 'Z') mods |= TUI_MOD_SHIFT;
    const char *b = low;
    if (!strcmp(b, "esc")) b = "escape";
    else if (!strcmp(b, "return")) b = "enter";
    else if (!strcmp(b, "pgup") || !strcmp(b, "page_up")) b = "pageup";
    else if (!strcmp(b, "pgdn") || !strcmp(b, "pgdown") || !strcmp(b, "page_down")) b = "pagedown";
    else if (!strcmp(b, "del")) b = "delete";
    else if (!strcmp(b, "ins")) b = "insert";
    else if (!strcmp(b, " ")) b = "space";
    else if (!strcmp(b, "arrowup")) b = "up";
    else if (!strcmp(b, "arrowdown")) b = "down";
    else if (!strcmp(b, "arrowleft")) b = "left";
    else if (!strcmp(b, "arrowright")) b = "right";
    sb_t o = SB_INIT;
    append_mods(&o, mods);
    sb_append(&o, b);
    snprintf(buf, cap, "%s", sb_cstr(&o));
    bool ok = o.len < cap;
    sb_free(&o);
    return ok;
}

static bool canon_matches(const char *keyid, const char *canon) {
    if (!keyid[0]) return false;
    if (!strcmp(keyid, canon)) return true;
    /* binding on a shifted symbol also matches the same symbol reported with shift */
    const char *base = strrchr(canon, '+');
    base = (base && base[1]) ? base + 1 : canon;
    if (strlen(base) == 1 && strchr(SHIFTED_SYMBOLS, base[0]) && !strstr(canon, "shift+")) {
        char alt[64];
        unsigned mods = 0;
        if (strstr(canon, "ctrl+")) mods |= TUI_MOD_CTRL;
        if (strstr(canon, "alt+")) mods |= TUI_MOD_ALT;
        if (strstr(canon, "super+")) mods |= TUI_MOD_SUPER;
        sb_t o = SB_INIT;
        append_mods(&o, mods | TUI_MOD_SHIFT);
        sb_append(&o, base);
        snprintf(alt, sizeof alt, "%s", sb_cstr(&o));
        sb_free(&o);
        if (!strcmp(keyid, alt)) return true;
    }
    return false;
}

bool tui_key_matches(const tui_key_t *k, const char *spec) {
    char id[64], canon[64];
    if (!tui_key_canonical(spec, canon, sizeof canon)) return false;
    tui_key_id(k, id, sizeof id);
    return canon_matches(id, canon);
}

/* ---------- decoding ---------- */

static void mk(tui_key_t *k, tui_key_kind_t kind, uint32_t cp, unsigned mods) {
    k->kind = kind;
    k->codepoint = cp;
    k->mods = mods;
}

/* Map a kitty / modifyOtherKeys key code to a key. Returns false for ignorable codes. */
static bool map_code(tui_key_t *k, uint32_t code, uint32_t shifted, unsigned mods, const uint32_t *textcps,
                     size_t ntext) {
    mods &= (TUI_MOD_SHIFT | TUI_MOD_ALT | TUI_MOD_CTRL | TUI_MOD_SUPER);
    switch (code) {
    case 13: case 57414: mk(k, TUI_KEY_ENTER, 0, mods); return true;
    case 9: mk(k, TUI_KEY_TAB, 0, mods); return true;
    case 27: mk(k, TUI_KEY_ESCAPE, 0, mods); return true;
    case 127: case 8: mk(k, TUI_KEY_BACKSPACE, 0, mods); return true;
    case 57417: mk(k, TUI_KEY_LEFT, 0, mods); return true;
    case 57418: mk(k, TUI_KEY_RIGHT, 0, mods); return true;
    case 57419: mk(k, TUI_KEY_UP, 0, mods); return true;
    case 57420: mk(k, TUI_KEY_DOWN, 0, mods); return true;
    case 57421: mk(k, TUI_KEY_PAGEUP, 0, mods); return true;
    case 57422: mk(k, TUI_KEY_PAGEDOWN, 0, mods); return true;
    case 57423: mk(k, TUI_KEY_HOME, 0, mods); return true;
    case 57424: mk(k, TUI_KEY_END, 0, mods); return true;
    case 57425: mk(k, TUI_KEY_INSERT, 0, mods); return true;
    case 57426: mk(k, TUI_KEY_DELETE, 0, mods); return true;
    case 57427: mk(k, TUI_KEY_CLEAR, 0, mods); return true; /* KP_BEGIN */
    default: break;
    }
    /* keys.rs map_keypad_nav: a modified keypad digit or decimal is its navigation key (ctrl+KP_1 = ctrl+end); only an
     * unmodified one types its character */
    if (mods && code >= 57399 && code <= 57409) {
        static const tui_key_kind_t nav[] = {TUI_KEY_INSERT, TUI_KEY_END,  TUI_KEY_DOWN,  TUI_KEY_PAGEDOWN,
                                             TUI_KEY_LEFT,   TUI_KEY_CLEAR, TUI_KEY_RIGHT, TUI_KEY_HOME,
                                             TUI_KEY_UP,     TUI_KEY_PAGEUP, TUI_KEY_DELETE};
        mk(k, nav[code - 57399], 0, mods);
        return true;
    }
    if (code >= 57399 && code <= 57415) {
        static const char kp[] = "0123456789./*-+\0=";
        code = (uint32_t)(unsigned char)kp[code - 57399];
        if (!code) return false;
        shifted = 0;
    } else if (code >= 57344 && code <= 63743) {
        return false; /* other PUA functional keys (modifier-only keys, media keys) */
    }
    if (code < 32 || code == 127 || code > 0x10FFFF) return false;
    uint32_t cp = code;
    if ((mods & TUI_MOD_SHIFT) && shifted && !(shifted >= 'A' && shifted <= 'Z') && shifted != code) cp = shifted;
    mk(k, TUI_KEY_CHAR, cp, mods);
    if (!(mods & (TUI_MOD_CTRL | TUI_MOD_ALT | TUI_MOD_SUPER))) {
        sb_t t = SB_INIT;
        if (ntext) {
            for (size_t i = 0; i < ntext; i++)
                if (textcps[i] >= 32 && textcps[i] != 127 && textcps[i] <= 0x10FFFF) sb_append_utf8(&t, textcps[i]);
        }
        if (!t.len) {
            uint32_t tc = code;
            if (mods & TUI_MOD_SHIFT) {
                if (shifted) tc = shifted;
                else if (code >= 'a' && code <= 'z') tc = code - 32;
            }
            sb_append_utf8(&t, tc);
        }
        k->text = sb_detach(&t);
        k->text_len = strlen(k->text);
        /* report shifted letters as the uppercase character (id becomes shift+x) */
        if ((mods & TUI_MOD_SHIFT) && code >= 'a' && code <= 'z') {
            k->codepoint = code;
        }
    }
    return true;
}

#define CSI_MAX_FIELDS 6
#define CSI_MAX_SUB 4

typedef struct {
    int v[CSI_MAX_FIELDS][CSI_MAX_SUB];
    int nf;
    int nsub[CSI_MAX_FIELDS];
} csi_params_t;

static void parse_params(const char *p, size_t n, csi_params_t *cp) {
    memset(cp, 0, sizeof *cp);
    for (int f = 0; f < CSI_MAX_FIELDS; f++)
        for (int s = 0; s < CSI_MAX_SUB; s++) cp->v[f][s] = -1;
    int f = 0, s = 0;
    bool any = false;
    for (size_t i = 0; i < n && f < CSI_MAX_FIELDS; i++) {
        char c = p[i];
        if (c >= '0' && c <= '9') {
            if (s < CSI_MAX_SUB) {
                int *d = &cp->v[f][s];
                if (*d < 0) *d = 0;
                if (*d < 10000000) *d = *d * 10 + (c - '0');
            }
            any = true;
        } else if (c == ':') {
            s++;
            any = true;
        } else if (c == ';') {
            cp->nsub[f] = s + 1;
            f++;
            s = 0;
            any = true;
        }
    }
    if (f < CSI_MAX_FIELDS) {
        cp->nsub[f] = s + 1;
        cp->nf = any ? f + 1 : 0;
    } else {
        cp->nf = CSI_MAX_FIELDS;
    }
}

static unsigned mods_from(int v) { return v > 1 ? (unsigned)(v - 1) & 0x0f : 0; }

static void handle_csi(const char *seq, size_t len, tui_key_t *k) {
    const char *p = seq + 2;
    size_t pn = len - 3;
    char fin = seq[len - 1];
    if (pn > 0 && (p[0] == '<' || p[0] == '?' || p[0] == '>' || p[0] == '=')) {
        mk(k, p[0] == '<' && (fin == 'M' || fin == 'm') ? TUI_KEY_MOUSE : TUI_KEY_RESPONSE, 0, 0);
        key_set_text(k, seq, len);
        return;
    }
    if (fin == 't' && pn > 3 && ((p[0] == '6' && p[1] == ';') || (p[0] == '4' && p[1] == '8' && p[2] == ';'))) {
        /* CSI 6 ; h ; w t (cell size) / CSI 48 ; rows ; cols ; ypx ; xpx t (DEC 2048 in-band resize report) */
        mk(k, TUI_KEY_RESPONSE, 0, 0);
        key_set_text(k, seq, len);
        return;
    }
    /* rxvt: `$` adds Shift, `^` adds Ctrl to a `~` key number (`CSI 2 $` Shift+Insert, `CSI 7 ^` Ctrl+Home) */
    if ((fin == '$' || fin == '^') && pn > 0 && strspn(p, "0123456789") == pn) {
        unsigned m = fin == '$' ? TUI_MOD_SHIFT : TUI_MOD_CTRL;
        int num = atoi(p);
        tui_key_kind_t kt = num == 1 || num == 7 ? TUI_KEY_HOME : num == 2 ? TUI_KEY_INSERT : num == 3 ? TUI_KEY_DELETE
                            : num == 4 || num == 8 ? TUI_KEY_END : num == 5 ? TUI_KEY_PAGEUP : num == 6 ? TUI_KEY_PAGEDOWN
                                                                                                       : TUI_KEY_NONE;
        if (kt != TUI_KEY_NONE) {
            mk(k, kt, 0, m);
            return;
        }
        uint32_t f = num >= 11 && num <= 15 ? (uint32_t)(num - 10) : num >= 17 && num <= 21 ? (uint32_t)(num - 11)
                     : num >= 23 && num <= 26 ? (uint32_t)(num - 12) : num >= 28 && num <= 29 ? (uint32_t)(num - 13)
                     : num >= 31 && num <= 34 ? (uint32_t)(num - 14) : 0;
        if (f) {
            mk(k, TUI_KEY_F, f, m);
            return;
        }
    }
    /* rxvt shifted arrows and clear: CSI a…e */
    if (pn == 0 && fin >= 'a' && fin <= 'e') {
        static const tui_key_kind_t RX[] = {TUI_KEY_UP, TUI_KEY_DOWN, TUI_KEY_RIGHT, TUI_KEY_LEFT, TUI_KEY_CLEAR};
        mk(k, RX[fin - 'a'], 0, TUI_MOD_SHIFT);
        return;
    }
    /* intermediate bytes (e.g. "$y" replies) -> response */
    for (size_t i = 0; i < pn; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c >= 0x20 && c <= 0x2f) {
            mk(k, TUI_KEY_RESPONSE, 0, 0);
            key_set_text(k, seq, len);
            return;
        }
    }
    csi_params_t P;
    parse_params(p, pn, &P);
    int a0 = P.nf > 0 ? P.v[0][0] : -1;
    int m1 = P.nf > 1 ? P.v[1][0] : -1;
    int ev = P.nf > 1 ? P.v[1][1] : -1;
    unsigned mods = mods_from(m1);
    if (ev == 3) { /* key release */
        mk(k, TUI_KEY_NONE, 0, 0);
        return;
    }
    k->repeat = ev == 2;
    switch (fin) {
    case 'u': {
        uint32_t code = a0 < 0 ? 0 : (uint32_t)a0;
        uint32_t shifted = P.v[0][1] > 0 ? (uint32_t)P.v[0][1] : 0;
        uint32_t text[CSI_MAX_SUB];
        size_t nt = 0;
        if (P.nf > 2)
            for (int s = 0; s < CSI_MAX_SUB && s < P.nsub[2]; s++)
                if (P.v[2][s] > 0) text[nt++] = (uint32_t)P.v[2][s];
        if (!map_code(k, code, shifted, mods, text, nt)) mk(k, TUI_KEY_NONE, 0, 0);
        return;
    }
    case '~': {
        switch (a0) {
        case 1: case 7: mk(k, TUI_KEY_HOME, 0, mods); return;
        case 2: mk(k, TUI_KEY_INSERT, 0, mods); return;
        case 3: mk(k, TUI_KEY_DELETE, 0, mods); return;
        case 4: case 8: mk(k, TUI_KEY_END, 0, mods); return;
        case 5: mk(k, TUI_KEY_PAGEUP, 0, mods); return;
        case 6: mk(k, TUI_KEY_PAGEDOWN, 0, mods); return;
        case 11: case 12: case 13: case 14: case 15: mk(k, TUI_KEY_F, (uint32_t)(a0 - 10), mods); return;
        case 17: case 18: case 19: case 20: case 21: mk(k, TUI_KEY_F, (uint32_t)(a0 - 11), mods); return;
        case 23: case 24: case 25: case 26: mk(k, TUI_KEY_F, (uint32_t)(a0 - 12), mods); return;
        case 28: case 29: mk(k, TUI_KEY_F, (uint32_t)(a0 - 13), mods); return;
        case 31: case 32: case 33: case 34: mk(k, TUI_KEY_F, (uint32_t)(a0 - 14), mods); return;
        case 27: { /* modifyOtherKeys: CSI 27 ; mod ; code ~ */
            int code = P.nf > 2 ? P.v[2][0] : -1;
            if (code < 0 || !map_code(k, (uint32_t)code, 0, mods, NULL, 0)) mk(k, TUI_KEY_NONE, 0, 0);
            return;
        }
        default: break;
        }
        break;
    }
    case 'A': mk(k, TUI_KEY_UP, 0, mods); return;
    case 'B': mk(k, TUI_KEY_DOWN, 0, mods); return;
    case 'C': mk(k, TUI_KEY_RIGHT, 0, mods); return;
    case 'D': mk(k, TUI_KEY_LEFT, 0, mods); return;
    case 'H': mk(k, TUI_KEY_HOME, 0, mods); return;
    case 'F': mk(k, TUI_KEY_END, 0, mods); return;
    case 'E': mk(k, TUI_KEY_CLEAR, 0, mods); return;
    case 'P': mk(k, TUI_KEY_F, 1, mods); return;
    case 'Q': mk(k, TUI_KEY_F, 2, mods); return;
    case 'R': mk(k, TUI_KEY_F, 3, mods); return;
    case 'S': mk(k, TUI_KEY_F, 4, mods); return;
    case 'Z': mk(k, TUI_KEY_TAB, 0, mods | TUI_MOD_SHIFT); return;
    case 'I':
        if (pn == 0) { mk(k, TUI_KEY_FOCUS_IN, 0, 0); return; }
        break;
    case 'O':
        if (pn == 0) { mk(k, TUI_KEY_FOCUS_OUT, 0, 0); return; }
        break;
    default: break;
    }
    mk(k, TUI_KEY_UNKNOWN, 0, 0);
    key_set_text(k, seq, len);
}

static int utf8_seq_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

/* Decode one event at s. Returns 1 with *used set, or 0 if more bytes are needed. */
static int decode_one(const char *s, size_t n, tui_key_t *k, bool force, size_t *used, int depth) {
    unsigned char c = (unsigned char)s[0];
    memset(k, 0, sizeof *k);
    if (c == 0x1b) {
        if (n == 1) {
            if (!force) return 0;
            mk(k, TUI_KEY_ESCAPE, 0, 0);
            *used = 1;
            return 1;
        }
        unsigned char c1 = (unsigned char)s[1];
        if (c1 == '[') {
            size_t i = 2;
            while (i < n && i < 256 && s[i] != 0x1b && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) {
                /* `$` is DECRPM's intermediate (`CSI ? Ps ; Pm $ y`) or rxvt's Shift suffix (`CSI 2 $`); only DECRPM
                 * carries two parameters, so a bare `$` ends the key without waiting (omp 585ea46c13) */
                if (s[i] == '$' && !memchr(s + 2, ';', i - 2)) break;
                if (s[i] == '$' && i + 1 < n && !((unsigned char)s[i + 1] >= 0x40 && (unsigned char)s[i + 1] <= 0x7e)) break;
                i++;
            }
            if (i < n && s[i] == 0x1b) { /* a CSI never holds a raw ESC: the fragment ends at the next sequence */
                mk(k, TUI_KEY_UNKNOWN, 0, 0);
                key_set_text(k, s, i);
                *used = i;
                return 1;
            }
            if (i >= 256) { /* absurd sequence: swallow what we scanned */
                mk(k, TUI_KEY_UNKNOWN, 0, 0);
                *used = i;
                return 1;
            }
            if (i >= n) {
                if (!force) return 0;
                /* stale partial sequence: report ESC, rest decodes as text */
                mk(k, TUI_KEY_ESCAPE, 0, 0);
                *used = 1;
                return 1;
            }
            handle_csi(s, i + 1, k);
            *used = i + 1;
            return 1;
        }
        if (c1 == 'O') {
            if (n < 3) {
                if (!force) return 0;
                mk(k, TUI_KEY_CHAR, 'O', TUI_MOD_ALT);
                *used = 2;
                return 1;
            }
            unsigned char c2 = (unsigned char)s[2];
            *used = 3;
            switch (c2) {
            case 'A': mk(k, TUI_KEY_UP, 0, 0); return 1;
            case 'B': mk(k, TUI_KEY_DOWN, 0, 0); return 1;
            case 'C': mk(k, TUI_KEY_RIGHT, 0, 0); return 1;
            case 'D': mk(k, TUI_KEY_LEFT, 0, 0); return 1;
            case 'H': mk(k, TUI_KEY_HOME, 0, 0); return 1;
            case 'F': mk(k, TUI_KEY_END, 0, 0); return 1;
            case 'E': mk(k, TUI_KEY_CLEAR, 0, 0); return 1;
            case 'M': mk(k, TUI_KEY_ENTER, 0, 0); return 1;
            case 'P': case 'Q': case 'R': case 'S': mk(k, TUI_KEY_F, (uint32_t)(c2 - 'P' + 1), 0); return 1;
            default:
                if (c2 >= 'j' && c2 <= 'y') { /* keypad characters in application mode */
                    static const char kp[] = "*+,-./0123456789";
                    mk(k, TUI_KEY_CHAR, (uint32_t)(unsigned char)kp[c2 - 'j'], 0);
                    key_set_cp_text(k, k->codepoint);
                    return 1;
                }
                mk(k, TUI_KEY_UNKNOWN, 0, 0);
                key_set_text(k, s, 3);
                return 1;
            }
        }
        if (c1 == ']' || c1 == 'P' || c1 == '_' || c1 == '^' || c1 == 'X') {
            /* string sequence terminated by BEL or ST */
            size_t l = 0;
            for (size_t i = 2; i < n; i++) {
                if (s[i] == '\a') { l = i + 1; break; }
                if (s[i] == '\x1b' && i + 1 < n && s[i + 1] == '\\') { l = i + 2; break; }
                if (s[i] == '\x1b' && i + 1 < n) { l = i; break; } /* aborted by a new escape */
            }
            if (!l) {
                if (!force && n < 65536) return 0;
                l = n;
            }
            mk(k, TUI_KEY_RESPONSE, 0, 0);
            key_set_text(k, s, l);
            *used = l;
            return 1;
        }
        if (depth == 0) {
            /* Alt + key: decode the following key and add ALT */
            tui_key_t inner;
            size_t iu = 0;
            if (c1 == 0x1b && n >= 3 && (s[2] == '[' || s[2] == 'O')) {
                int r = decode_one(s + 1, n - 1, &inner, force, &iu, 1);
                if (!r) return 0;
            } else if (c1 == 0x1b) {
                mk(k, TUI_KEY_ESCAPE, 0, TUI_MOD_ALT);
                *used = 2;
                return 1;
            } else {
                int r = decode_one(s + 1, n - 1, &inner, force, &iu, 1);
                if (!r) return 0;
            }
            if (inner.kind == TUI_KEY_NONE || inner.kind == TUI_KEY_RESPONSE || inner.kind == TUI_KEY_UNKNOWN ||
                inner.kind == TUI_KEY_MOUSE) {
                tui_key_free(&inner);
                mk(k, TUI_KEY_ESCAPE, 0, 0);
                *used = 1;
                return 1;
            }
            *k = inner;
            k->mods |= TUI_MOD_ALT;
            if (k->kind == TUI_KEY_CHAR) {
                free(k->text);
                k->text = NULL;
                k->text_len = 0;
            }
            *used = 1 + iu;
            return 1;
        }
        mk(k, TUI_KEY_ESCAPE, 0, 0);
        *used = 1;
        return 1;
    }
    *used = 1;
    switch (c) {
    case 0x0d: mk(k, TUI_KEY_ENTER, 0, 0); return 1;
    case 0x0a: mk(k, TUI_KEY_CHAR, 'j', TUI_MOD_CTRL); return 1;
    case 0x09: mk(k, TUI_KEY_TAB, 0, 0); return 1;
    case 0x7f: case 0x08: mk(k, TUI_KEY_BACKSPACE, 0, 0); return 1;
    case 0x00: mk(k, TUI_KEY_CHAR, ' ', TUI_MOD_CTRL); return 1;
    case 0x1c: mk(k, TUI_KEY_CHAR, '\\', TUI_MOD_CTRL); return 1;
    case 0x1d: mk(k, TUI_KEY_CHAR, ']', TUI_MOD_CTRL); return 1;
    case 0x1e: mk(k, TUI_KEY_CHAR, '^', TUI_MOD_CTRL); return 1;
    case 0x1f: mk(k, TUI_KEY_CHAR, '_', TUI_MOD_CTRL); return 1;
    default: break;
    }
    if (c < 0x20) {
        mk(k, TUI_KEY_CHAR, (uint32_t)('a' + c - 1), TUI_MOD_CTRL);
        return 1;
    }
    int need = utf8_seq_len(c);
    if ((size_t)need > n) {
        if (!force) return 0;
        need = (int)n;
    }
    uint32_t cp;
    int used_n = utf8_decode(s, (size_t)need, &cp);
    *used = (size_t)used_n;
    mk(k, TUI_KEY_CHAR, cp, 0);
    if (cp >= 0x80 && cp < 0xa0) {
        mk(k, TUI_KEY_UNKNOWN, 0, 0);
        return 1;
    }
    key_set_text(k, s, (size_t)used_n);
    if (cp == 0xFFFD && used_n == 1) key_set_cp_text(k, 0xFFFD);
    return 1;
}

void tui_keydec_init(tui_keydec_t *d) { memset(d, 0, sizeof *d); }

void tui_keydec_free(tui_keydec_t *d) {
    sb_free(&d->buf);
    sb_free(&d->paste);
    sb_free(&d->msg.dormant);
    vec_free(&d->msg.typed);
    memset(d, 0, sizeof *d);
}

static void compact(tui_keydec_t *d) {
    if (d->pos == 0) return;
    if (d->pos >= d->buf.len) {
        sb_clear(&d->buf);
        d->pos = 0;
    } else if (d->pos > 4096 || d->pos * 2 > d->buf.len) {
        memmove(d->buf.s, d->buf.s + d->pos, d->buf.len - d->pos);
        d->buf.len -= d->pos;
        d->buf.s[d->buf.len] = 0;
        d->pos = 0;
    }
}

void tui_keydec_feed(tui_keydec_t *d, const char *data, size_t n) {
    compact(d);
    sb_appendn(&d->buf, data, n);
}

static void paste_add(tui_keydec_t *d, const char *s, size_t n) {
    if (d->paste.len >= TUI_MAX_PASTE_BYTES) return;
    if (d->paste.len + n > TUI_MAX_PASTE_BYTES) n = TUI_MAX_PASTE_BYTES - d->paste.len;
    sb_appendn(&d->paste, s, n);
}

/* decodePasteControls (omp c11f6b5029): tmux with `extended-keys` re-encodes the control bytes inside a bracketed
 * paste as Ctrl+<letter> keys, `ESC [ 106 ; 5 u` (csi-u) or `ESC [ 27 ; 5 ; 106 ~` (xterm); only letters are
 * re-encoded, so only they decode back to their byte (Ctrl+J -> LF); any other sequence stays as pasted. In place. */
static void decode_paste_controls(sb_t *p) {
    if (!p->len || !memchr(p->s, '\x1b', p->len)) return;
    size_t w = 0, n = p->len;
    char *s = p->s;
    for (size_t i = 0; i < n;) {
        if (s[i] == '\x1b' && i + 1 < n && s[i + 1] == '[') {
            size_t j = i + 2;
            bool xterm = n - j >= 5 && !memcmp(s + j, "27;5;", 5);
            if (xterm) j += 5;
            size_t d0 = j;
            unsigned code = 0;
            while (j < n && j - d0 < 6 && s[j] >= '0' && s[j] <= '9') code = code * 10 + (unsigned)(s[j++] - '0');
            bool ok = j > d0 && (xterm ? j < n && s[j] == '~' : n - j >= 3 && !memcmp(s + j, ";5u", 3));
            if (ok && ((code >= 97 && code <= 122) || (code >= 65 && code <= 90))) {
                s[w++] = (char)(code >= 97 ? code - 96 : code - 64);
                i = xterm ? j + 1 : j + 3;
                continue;
            }
        }
        s[w++] = s[i++];
    }
    p->len = w;
    s[w] = 0;
}

/* ---------- Tern Surface Protocol messages (omp driver/input/{tokenizer,tsp}.ts) ---------- */

static const char *const MSG_OPENERS[] = {"\x1b_tsp;", "\x1b]877;tsp;"};

/* the length of the opener s starts with, 0 for none; *partial: s is a proper prefix of one */
static size_t msg_opener(const char *s, size_t n, bool *partial) {
    *partial = false;
    for (size_t i = 0; i < ARRAY_LEN(MSG_OPENERS); i++) {
        size_t l = strlen(MSG_OPENERS[i]);
        if (n >= l && !memcmp(s, MSG_OPENERS[i], l)) return l;
        if (n < l && !memcmp(s, MSG_OPENERS[i], n)) *partial = true;
    }
    return 0;
}

static const char PASTE_END[] = "\x1b[201~";
#define PASTE_END_LEN 6

enum { MSG_OPEN, MSG_DONE, MSG_ABORTED, MSG_PASTE_ENDS };

/* Search s for the end of the message from *at on. MSG_DONE: *at is its length. MSG_OPEN: go on from *at with more
 * bytes. A raw ESC never belongs to a message: outside a paste and unless the message is being discarded it starts the
 * next sequence (MSG_ABORTED, at *at); in a paste only the paste's end marker counts (MSG_PASTE_ENDS). */
static int msg_end(const char *s, size_t n, size_t *at, bool paste, bool discard) {
    for (size_t i = *at;;) {
        const char *esc = i < n ? memchr(s + i, '\x1b', n - i) : NULL;
        size_t stop = esc ? (size_t)(esc - s) : n;
        const char *bel = i < stop ? memchr(s + i, '\a', stop - i) : NULL;
        if (bel) {
            *at = (size_t)(bel - s) + 1;
            return MSG_DONE;
        }
        *at = stop;
        if (stop + 1 >= n) return MSG_OPEN;
        if (s[stop + 1] == '\\') {
            *at = stop + 2;
            return MSG_DONE;
        }
        if (paste) {
            size_t have = MIN(n - stop, PASTE_END_LEN);
            if (!memcmp(s + stop, PASTE_END, have)) return have == PASTE_END_LEN ? MSG_PASTE_ENDS : MSG_OPEN;
        } else if (!discard) {
            return MSG_ABORTED;
        }
        i = stop + 1;
    }
}

static void msg_reset(tui_keydec_t *d) {
    d->msg.scan = d->msg.seen = 0;
    d->msg.resumed = d->msg.discard = false;
    d->msg.typed.n = 0;
    d->pending_since = 0;
    d->pending_wait = 0;
}

/* the open message, `len` bytes, as an event */
static void msg_emit(tui_keydec_t *d, size_t len, tui_key_t *out) {
    mk(out, TUI_KEY_RESPONSE, 0, 0);
    if (d->pos == 0 && len == d->buf.len && len >= 65536) { /* a large one is all there is: hand the buffer over */
        out->text = sb_detach(&d->buf);
        out->text_len = len;
    } else {
        key_set_text(out, d->buf.s + d->pos, len);
        d->pos += len;
    }
    msg_reset(d);
}

/* Past the bound: drop what is here and swallow the rest up to the terminator. */
static void msg_overflow(tui_keydec_t *d) {
    d->pos += d->msg.scan; /* a trailing ESC (or a partial end marker) stays */
    d->msg.scan = d->msg.seen = 0;
    d->msg.typed.n = 0;
    d->msg.discard = true;
    d->pending_since = 0;
    d->pending_wait = 0;
}

/* Give up on a stalled message: its bytes before the latest read go, keys typed into it are decoded after all. `hold`
 * keeps the head a while for a late tail. */
static void msg_abandon(tui_keydec_t *d, bool hold, int64_t now) {
    size_t n = d->msg.seen, w = n;
    char *s = d->buf.s + d->pos;
    sb_t typed = SB_INIT;
    size_t from = 0;
    hold = hold && !d->msg.resumed;
    sb_clear(&d->msg.dormant);
    for (size_t i = 0; i < d->msg.typed.n; i++) {
        size_t at = d->msg.typed.v[i], l = MIN((size_t)utf8_seq_len((unsigned char)s[at]), n - at);
        sb_appendn(&typed, s + at, l);
        if (hold) sb_appendn(&d->msg.dormant, s + from, at - from);
        from = at + l;
    }
    if (hold) {
        sb_appendn(&d->msg.dormant, s + from, n - from);
        d->msg.dormant_until = now + TUI_MSG_DORMANT_MS;
    }
    if (typed.len) memcpy(s + (w -= typed.len), typed.s, typed.len);
    d->pos += w;
    d->msg.replay = typed.len;
    sb_free(&typed);
    msg_reset(d);
}

static bool control_byte(unsigned char c) { return c < 0x20 || c == 0x7f; }

/* the read ends the message at a terminator, with nothing a key would send before it */
static bool closes_msg(const char *r, size_t n, bool after_esc) {
    if (after_esc) return r[0] == '\\';
    size_t i = 0;
    while (i < n && !control_byte((unsigned char)r[i])) i++;
    return i < n && (r[i] == '\a' || (r[i] == '\x1b' && i + 1 < n && r[i + 1] == '\\'));
}

/* the read may be the late tail of an abandoned message: payload, optionally its terminator */
static bool continues_msg(const char *r, size_t n) {
    if (r[n - 1] == '\a' || r[n - 1] == '\x1b') n--;
    else if (n >= 2 && r[n - 2] == '\x1b' && r[n - 1] == '\\') n -= 2;
    for (size_t i = 0; i < n; i++)
        if (r[i] == ' ' || control_byte((unsigned char)r[i])) return false;
    return true;
}

/* a read that cannot go on with the open message: a key came instead */
static bool interrupts_msg(const char *r, size_t n, bool after_esc, bool stalled) {
    if (r[0] == '\x1b') return n > 1 && r[1] != '\\';
    if (r[0] == '\a') return false;
    if (r[0] == ' ') return stalled && !closes_msg(r, n, after_esc);
    return control_byte((unsigned char)r[0]);
}

/* Receive a message outside a paste. 1: *out is set, 0: wait for more, 2: something was dropped, look again, -1: none
 * here, the normal path. */
static int msg_receive(tui_keydec_t *d, tui_key_t *out, int64_t now) {
    const char *s = d->buf.s + d->pos;
    size_t avail = d->buf.len - d->pos;
    if (d->msg.discard) {
        d->msg.scan = 0;
        int r = msg_end(s, avail, &d->msg.scan, false, true);
        d->pos += d->msg.scan;
        d->msg.scan = 0;
        if (r != MSG_DONE) return 0;
        msg_reset(d);
        return 2;
    }
    if (d->msg.dormant.len && !d->msg.replay) { /* the first read after a message was abandoned */
        sb_t head = d->msg.dormant;
        d->msg.dormant = (sb_t)SB_INIT;
        bool late = now <= d->msg.dormant_until &&
                    (closes_msg(s, avail, head.s[head.len - 1] == '\x1b') || continues_msg(s, avail));
        if (!late) sb_free(&head);
        else {
            bool partial;
            size_t opener = msg_opener(head.s, head.len, &partial);
            msg_reset(d);
            d->msg.scan = MAX(opener, head.len - 1);
            d->msg.resumed = true;
            sb_appendn(&head, s, avail);
            sb_free(&d->buf);
            d->buf = head;
            d->pos = 0;
            s = d->buf.s;
            avail = d->buf.len;
            d->msg.seen = avail;
            d->pending_since = now > 0 ? now : 1;
        }
    }
    if (!d->msg.scan) {
        bool partial;
        size_t opener = msg_opener(s, avail, &partial);
        if (!opener) {
            /* a torn opener waits longer than a key; its first two bytes are also Alt+_ and Alt+] */
            if (partial && avail > 2) {
                if (!d->pending_since) d->pending_since = now > 0 ? now : 1;
                d->pending_wait = TUI_MSG_OPENER_MS;
                return now - d->pending_since < TUI_MSG_OPENER_MS ? 0 : -1;
            }
            d->pending_wait = 0;
            if (s[0] == '\x1b' && avail > 1 && (msg_opener(s + 1, avail - 1, &partial) || (partial && avail > 3))) {
                mk(out, TUI_KEY_ESCAPE, 0, 0); /* Escape pressed right before a message, not Alt+Escape */
                d->pos++;
                d->pending_since = 0;
                return 1;
            }
            return -1;
        }
        msg_reset(d);
        d->msg.scan = opener;
        d->msg.seen = avail;
        d->pending_since = now > 0 ? now : 1;
    } else if (avail > d->msg.seen) {
        const char *r = s + d->msg.seen;
        size_t n = avail - d->msg.seen;
        bool stalled = now - d->pending_since > TUI_MSG_STALL_MS;
        if (interrupts_msg(r, n, r[-1] == '\x1b', stalled)) {
            msg_abandon(d, false, now);
            return 2;
        }
        if (stalled && (size_t)utf8_seq_len((unsigned char)r[0]) == n) vec_push(&d->msg.typed, d->msg.seen);
        d->msg.seen = avail;
        d->pending_since = now > 0 ? now : 1;
    } else if (now - d->pending_since >= TUI_MSG_ABANDON_MS) {
        msg_abandon(d, true, now);
        return 2;
    }
    d->pending_wait = TUI_MSG_ABANDON_MS;
    switch (msg_end(s, avail, &d->msg.scan, false, false)) {
    case MSG_DONE: msg_emit(d, d->msg.scan, out); return 1;
    case MSG_ABORTED: /* torn: the next sequence starts here */
        d->pos += d->msg.scan;
        msg_reset(d);
        return 2;
    default: break;
    }
    if (avail <= TUI_MAX_MESSAGE_BYTES) return 0;
    msg_overflow(d);
    return 0;
}

/* one DEC 2048 report field: \d+(:[\d:]*)? */
static size_t inband_field(const char *p, size_t n) {
    size_t i = 0;
    while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    if (!i) return 0;
    if (i < n && p[i] == ':')
        while (i < n && ((p[i] >= '0' && p[i] <= '9') || p[i] == ':')) i++;
    return i;
}

/* p (after CSI) is a whole report body without its terminator: 48;rows;cols;hPx;wPx */
static bool inband_body(const char *p, size_t n) {
    if (n < 3 || memcmp(p, "48;", 3)) return false;
    size_t i = 3;
    for (int f = 0; f < 4; f++) {
        if (f) {
            if (i >= n || p[i] != ';') return false;
            i++;
        }
        size_t l = inband_field(p + i, n - i);
        if (!l) return false;
        i += l;
    }
    return i == n;
}

/* p (after CSI) can still grow into a report body: "", "4", "48", "48;<fields>" */
static bool inband_partial(const char *p, size_t n) {
    if (n == 0 || (n == 1 && p[0] == '4')) return true;
    if (n == 2) return p[0] == '4' && p[1] == '8';
    if (n < 3 || memcmp(p, "48;", 3)) return false;
    int semis = 0;
    for (size_t i = 3; i < n; i++) {
        if (p[i] == ';' && ++semis > 3) return false;
        if (p[i] != ';' && p[i] != ':' && !(p[i] >= '0' && p[i] <= '9')) return false;
    }
    return true;
}

static void inband_emit(tui_keydec_t *d, tui_key_t *out, const char *s, size_t n, int64_t now) {
    mk(out, TUI_KEY_RESPONSE, 0, 0);
    char *t = xmalloc(n + 2);
    memcpy(t, s, n);
    t[n] = 't';
    t[n + 1] = 0;
    out->text = t;
    out->text_len = n + 1;
    d->pos += n;
    d->pending_since = 0;
    d->pending_wait = 0;
    d->inband_t_at = now > 0 ? now : 1;
}

/* omp ProcessTerminal: iTerm2 writes a DEC 2048 report's body and its `t` in separate chunks, and a read can end
 * right after the CSI introducer. While in-band reports are on, a torn introducer or body waits
 * CSI_INTRODUCER_GRACE_MS for the rest; a whole body applies without its terminator when its `t` is late or another
 * key follows (the late `t` is then swallowed). Returns 1 with *out set, 0 to keep waiting, -1 for the normal path. */
static int inband_reassemble(tui_keydec_t *d, const char *s, size_t avail, tui_key_t *out, int64_t now) {
    if (avail < 2 || s[0] != 0x1b || s[1] != '[') return -1;
    size_t i = 2;
    while (i < avail && ((s[i] >= '0' && s[i] <= '9') || s[i] == ';' || s[i] == ':')) i++;
    bool body = inband_body(s + 2, i - 2);
    if (i < avail) {
        if (body && s[i] != 't') { /* a keystroke or a new sequence ends the held body */
            inband_emit(d, out, s, i, now);
            return 1;
        }
        return -1;
    }
    if (!body && !inband_partial(s + 2, i - 2)) return -1;
    if (!d->pending_since) d->pending_since = now > 0 ? now : 1;
    d->pending_wait = TUI_CSI_INTRODUCER_GRACE_MS;
    if (now - d->pending_since < TUI_CSI_INTRODUCER_GRACE_MS) return 0;
    if (body) {
        inband_emit(d, out, s, i, now);
        return 1;
    }
    return -1; /* released: flush as a stale partial */
}

/* The body of a bracketed paste up to its end marker. Messages of the terminal keep flowing while one is open and are
 * routed out of it; an end marker inside a message still ends the paste. False: wait for more. */
static bool paste_receive(tui_keydec_t *d, tui_key_t *out) {
    for (;;) {
        const char *s = d->buf.s + d->pos;
        size_t avail = d->buf.len - d->pos;
        if (!avail) return false;
        size_t end = 0;
        if (d->msg.scan || d->msg.discard) {
            int r = msg_end(s, avail, &d->msg.scan, true, d->msg.discard);
            if (r == MSG_OPEN) {
                if (d->msg.discard || avail > TUI_MAX_MESSAGE_BYTES) msg_overflow(d);
                return false;
            }
            if (r == MSG_DONE) {
                if (!d->msg.discard) {
                    msg_emit(d, d->msg.scan, out);
                    return true;
                }
                d->pos += d->msg.scan;
                msg_reset(d);
                continue;
            }
            end = d->msg.scan + PASTE_END_LEN;
            msg_reset(d);
        } else {
            const char *esc = memchr(s, '\x1b', avail);
            size_t text = esc ? (size_t)(esc - s) : avail;
            paste_add(d, s, text);
            d->pos += text;
            if (!esc) return false;
            s = esc;
            avail -= text;
            bool partial;
            if ((d->msg.scan = msg_opener(s, avail, &partial)) > 0) continue;
            size_t have = MIN(avail, PASTE_END_LEN);
            if (!memcmp(s, PASTE_END, have)) {
                if (have < PASTE_END_LEN) return false;
                end = PASTE_END_LEN;
            } else if (partial) {
                return false;
            } else {
                paste_add(d, s, 1);
                d->pos++;
                continue;
            }
        }
        d->pos += end;
        d->in_paste = false;
        decode_paste_controls(&d->paste);
        out->kind = TUI_KEY_PASTE;
        out->text_len = d->paste.len;
        out->text = sb_detach(&d->paste);
        return true;
    }
}

bool tui_keydec_next(tui_keydec_t *d, tui_key_t *out, int64_t now) {
    memset(out, 0, sizeof *out);
    for (;;) {
        size_t avail = d->buf.len - d->pos;
        const char *s = d->buf.s ? d->buf.s + d->pos : "";
        if (d->in_paste) {
            bool got = paste_receive(d, out);
            compact(d);
            return got;
        }
        if (avail == 0) {
            d->pending_since = 0;
            d->pending_wait = 0;
            compact(d);
            return false;
        }
        if (avail >= 6 && !d->msg.discard && !memcmp(s, "\x1b[200~", 6)) {
            d->in_paste = true;
            sb_clear(&d->msg.dormant);
            sb_clear(&d->paste);
            d->pos += 6;
            d->pending_since = 0;
            continue;
        }
        /* the late terminator of a report body applied without it */
        if (d->inband_t_at && s[0] == 't') {
            int64_t elapsed = now - d->inband_t_at;
            d->inband_t_at = 0;
            if (elapsed < TUI_INBAND_TERMINATOR_GRACE_MS) {
                d->pos++;
                continue;
            }
        }
        int mr = msg_receive(d, out, now);
        if (mr == 2) continue;
        if (mr >= 0) {
            compact(d);
            return mr == 1;
        }
        if (d->inband) {
            int ir = inband_reassemble(d, s, avail, out, now);
            if (ir == 1) {
                compact(d);
                return true;
            }
            if (ir == 0) return false;
            d->pending_wait = 0;
        }
        bool force = d->pending_since && now - d->pending_since >= (d->pending_wait ? d->pending_wait : TUI_ESC_TIMEOUT_MS);
        size_t used = 0;
        int r = decode_one(s, avail, out, force, &used, 0);
        if (!r) {
            if (!d->pending_since) d->pending_since = now > 0 ? now : 1;
            return false;
        }
        d->pending_since = 0;
        d->pending_wait = 0;
        d->pos += used;
        d->msg.replay -= MIN(used, d->msg.replay);
        /* an explicit terminator arrived: a later lone `t` is a keystroke */
        if (out->kind == TUI_KEY_RESPONSE && out->text && out->text_len > 4 && !memcmp(out->text, "\x1b[48;", 5))
            d->inband_t_at = 0;
        if (out->kind == TUI_KEY_NONE) {
            tui_key_free(out);
            memset(out, 0, sizeof *out);
            continue;
        }
        compact(d);
        return true;
    }
}

int tui_keydec_timeout_ms(const tui_keydec_t *d, int64_t now) {
    if (!d->pending_since) return -1;
    int64_t left = d->pending_since + (d->pending_wait ? d->pending_wait : TUI_ESC_TIMEOUT_MS) - now;
    return left < 0 ? 0 : (int)left;
}

size_t tui_keys_decode_all(const char *data, size_t n, tui_key_t *out, size_t max) {
    tui_keydec_t d;
    tui_keydec_init(&d);
    tui_keydec_feed(&d, data, n);
    size_t cnt = 0;
    int64_t now = 1000;
    while (cnt < max) {
        if (tui_keydec_next(&d, &out[cnt], now)) {
            cnt++;
            continue;
        }
        if (d.pending_since) {
            now += TUI_ESC_TIMEOUT_MS;
            continue;
        }
        break;
    }
    tui_keydec_free(&d);
    return cnt;
}

/* ---------- keybindings ---------- */

/* Default chords in upstream registry order: TUI_KEYBINDINGS (keybindings.ts), then the app actions
 * of KEYBINDINGS (app-keybindings.ts). The order is also the order of a migrated keybindings.yml. */
static const struct {
    const char *action;
    const char *chords[6];
} DEFAULTS[] = {
    {"tui.editor.cursorUp", {"up"}},
    {"tui.editor.cursorDown", {"down"}},
    {"tui.editor.cursorLeft", {"left", "ctrl+b"}},
    {"tui.editor.cursorRight", {"right", "ctrl+f"}},
    {"tui.editor.cursorWordLeft", {"alt+left", "ctrl+left", "alt+b"}},
    {"tui.editor.cursorWordRight", {"alt+right", "ctrl+right", "alt+f"}},
    {"tui.editor.cursorLineStart", {"home", "ctrl+a"}},
    {"tui.editor.cursorLineEnd", {"end", "ctrl+e"}},
    {"tui.editor.jumpForward", {"ctrl+]"}},
    {"tui.editor.jumpBackward", {"ctrl+alt+]"}},
    {"tui.editor.pageUp", {"pageup"}},
    {"tui.editor.pageDown", {"pagedown"}},
    {"tui.editor.deleteCharBackward", {"backspace"}},
    {"tui.editor.deleteCharForward", {"delete", "ctrl+d"}},
    {"tui.editor.deleteWordBackward", {"ctrl+w", "alt+backspace", "ctrl+backspace", "super+alt+backspace"}},
    {"tui.editor.deleteWordForward", {"alt+delete", "alt+d", "ctrl+delete", "super+alt+delete", "super+alt+d"}},
    {"tui.editor.deleteToLineStart", {"ctrl+u"}},
    {"tui.editor.deleteToLineEnd", {"ctrl+k"}},
    {"tui.editor.yank", {"ctrl+y"}},
    {"tui.editor.yankPop", {"alt+y"}},
    {"tui.editor.undo", {"ctrl+-", "ctrl+_"}},
    {"tui.editor.redo", {"ctrl+^", "ctrl+shift+6"}},
    {"tui.editor.spellingSuggestions", {"ctrl+."}},
    {"tui.input.newLine", {"shift+enter", "ctrl+j"}},
    {"tui.input.submit", {"enter"}},
    {"tui.input.tab", {"tab"}},
    {"tui.input.copy", {"ctrl+c"}},
    {"tui.select.up", {"up"}},
    {"tui.select.down", {"down"}},
    {"tui.select.pageUp", {"pageup"}},
    {"tui.select.pageDown", {"pagedown"}},
    {"tui.select.confirm", {"enter"}},
    {"tui.select.cancel", {"escape", "ctrl+c"}},
    {"app.interrupt", {"escape"}},
    {"app.clear", {"ctrl+c"}},
    {"app.exit", {"ctrl+d"}},
    {"app.suspend", {"ctrl+z"}},
    {"app.display.reset", {"alt+l"}},
    {"app.thinking.cycle", {"shift+tab"}},
    {"app.thinking.toggle", {"ctrl+t"}},
    {"app.model.cycleForward", {"ctrl+p"}},
    {"app.model.cycleBackward", {"shift+ctrl+p"}},
    {"app.model.select", {"alt+m"}},
    {"app.model.selectTemporary", {"alt+p"}},
    {"app.tools.expand", {"ctrl+o"}},
    {"app.tools.toggleVisibility", {"ctrl+shift+o"}},
    {"app.ask.hide", {"alt+h"}},
    {"app.ask.note", {"n", "alt+n"}},
    {"app.approval.approve", {"ctrl+enter", "ctrl+q"}},
    {"app.editor.external", {"ctrl+g"}},
    {"app.local.open", {"alt+g"}},
    {"app.message.followUp", {"ctrl+q", "ctrl+enter"}},
    {"app.retry", {"f5", "alt+r"}},
    {"app.message.dequeue", {"alt+up", "shift+up"}},
    {"app.btw.inject", {"alt+i"}},
#ifdef __APPLE__
    {"app.clipboard.pasteImage", {"ctrl+v", "super+v"}}, /* getDefaultPasteImageKeys("darwin") */
#elif defined(_WIN32)
    /* getDefaultPasteImageKeys("win32"): Windows Terminal keeps ctrl+v for its own paste */
    {"app.clipboard.pasteImage", {"ctrl+v", "alt+v"}},
#else
    {"app.clipboard.pasteImage", {"ctrl+v"}},
#endif
    {"app.clipboard.pasteTextRaw", {"ctrl+shift+v", "alt+shift+v"}},
    {"app.clipboard.copyLine", {"alt+shift+l"}},
    {"app.clipboard.copyPrompt", {"alt+shift+c"}},
    /* fullscreen screen mode only (tui.screen); inline, these keys reach the editor */
    {"app.transcript.pageUp", {"pageup"}},
    {"app.transcript.pageDown", {"pagedown"}},
    {"app.transcript.halfPageUp", {NULL}},
    {"app.transcript.halfPageDown", {NULL}},
    {"app.transcript.previousPrompt", {"alt+pageup"}},
    {"app.transcript.nextPrompt", {"alt+pagedown"}},
    {"app.transcript.search", {"alt+/"}},
    {"app.transcript.selectLeft", {NULL}},
    {"app.transcript.selectRight", {NULL}},
    {"app.transcript.selectUp", {NULL}},
    {"app.transcript.selectDown", {NULL}},
    {"app.transcript.selectLineStart", {NULL}},
    {"app.transcript.selectLineEnd", {NULL}},
    {"app.transcript.clearSelection", {NULL}},
    {"app.transcript.copySelection", {"alt+c", "ctrl+shift+c", "super+c"}},
    {"app.transcript.lineUp", {"ctrl+shift+up", "ctrl+up"}},
    {"app.transcript.lineDown", {"ctrl+shift+down", "ctrl+down"}},
    {"app.transcript.top", {"ctrl+home"}},
    {"app.transcript.bottom", {"ctrl+end"}},
    {"app.session.new", {NULL}},
    {"app.session.tree", {NULL}},
    {"app.session.fork", {NULL}},
    {"app.session.resume", {NULL}},
    {"app.agents.hub", {"alt+a"}},
    {"app.session.observe", {"ctrl+s"}},
    {"app.session.togglePath", {"ctrl+p"}},
    {"app.session.toggleSort", {"ctrl+s"}},
    {"app.session.rename", {"ctrl+r"}},
    {"app.session.delete", {"backspace", "delete"}},
    {"app.session.deleteNoninvasive", {"ctrl+backspace"}},
    {"app.session.pin", {"alt+k"}},
    {"app.session.unpin", {"alt+shift+k"}},
    {"app.session.family", {"alt+e"}},
    {"app.tree.previousBranch", {NULL}},
    {"app.tree.nextBranch", {NULL}},
    {"app.tree.graph", {"alt+b"}},
    {"app.plan.toggle", {"alt+shift+p"}},
    {"app.history.search", {"ctrl+r"}},
    {"app.links.hint", {"alt+o"}},
    {"app.stt.pushToTalk", {"space"}},
    {"app.stt.toggle", {NULL}},
    {"app.live.toggle", {"ctrl+l"}},
};

size_t tui_keybindings_action_count(void) { return ARRAY_LEN(DEFAULTS); }
const char *tui_keybindings_action_at(size_t i) { return i < ARRAY_LEN(DEFAULTS) ? DEFAULTS[i].action : NULL; }

struct tui_keybindings {
    hmap_t defaults; /* action -> strvec_t* of canonical default chords */
    strvec_t order;  /* defined actions, definition order */
    json_t *user;    /* user overrides {"action": "chord" | ["chord", ...]} (object, owned) */
    hmap_t map;      /* action -> strvec_t* of effective canonical chords */
};

static void free_sv(void *p) {
    strvec_t *v = p;
    strvec_free(v);
    free(v);
}

/* Canonical chord for a user-supplied key id: omp lowercases ids before matching (normalizeKeyId), so
 * "ctrl+A" binds ctrl+a, not ctrl+shift+a. */
static bool user_canonical(const char *spec, char *buf, size_t cap) {
    char *low = str_lower(spec);
    bool ok = tui_key_canonical(low, buf, cap);
    free(low);
    return ok;
}

/* Effective chords from a user value (string or string array); NULL when the value is neither. */
static strvec_t *user_keys(const json_t *val) {
    if (!json_is_str(val) && !json_is_arr(val)) return NULL;
    strvec_t *v = xcalloc(1, sizeof *v);
    char c[64];
    if (json_is_str(val)) {
        if (user_canonical(json_sv(val), c, sizeof c)) strvec_push(v, c);
        return v;
    }
    json_t *it;
    json_arr_foreach(val, j, it) {
        if (!json_is_str(it)) { /* omp ignores arrays with non-string members entirely */
            free_sv(v);
            return NULL;
        }
        if (user_canonical(json_sv(it), c, sizeof c) && !strvec_contains(v, c)) strvec_push(v, c);
    }
    return v;
}

/* app.message.followUp / app.message.dequeue default fallback keys (Windows Terminal ctrl+q, macOS
 * Terminal.app shift+up) are dropped when the user bound that key to another known action
 * (app-keybindings.ts getKeys / userBindingClaimsKey). */
static const char *fallback_key(const char *action) {
    if (!strcmp(action, "app.message.followUp")) return "ctrl+q";
    if (!strcmp(action, "app.message.dequeue")) return "shift+up";
    return NULL;
}

static bool user_claims(const tui_keybindings_t *kb, const char *key, const char *except) {
    const char *name;
    json_t *val;
    json_obj_foreach(kb->user, i, name, val) {
        if (!strcmp(name, except) || !hmap_get(&kb->defaults, name)) continue;
        strvec_t *v = user_keys(val);
        bool hit = v && strvec_contains(v, key);
        if (v) free_sv(v);
        if (hit) return true;
    }
    return false;
}

static void rebuild(tui_keybindings_t *kb) {
    hmap_free(&kb->map, free_sv);
    hmap_init(&kb->map);
    for (size_t i = 0; i < kb->order.n; i++) {
        const char *a = kb->order.v[i];
        strvec_t *v = user_keys(json_get(kb->user, a));
        if (!v) {
            const strvec_t *d = hmap_get(&kb->defaults, a);
            v = xcalloc(1, sizeof *v);
            for (size_t j = 0; d && j < d->n; j++) strvec_push(v, d->v[j]);
            const char *fb = fallback_key(a);
            if (fb && strvec_contains(v, fb) && user_claims(kb, fb, a)) {
                strvec_t keep = {0};
                for (size_t j = 0; j < v->n; j++)
                    if (strcmp(v->v[j], fb)) strvec_push(&keep, v->v[j]);
                strvec_free(v);
                *v = keep;
            }
        }
        hmap_put(&kb->map, a, v);
    }
    /* user entries for actions nobody defined still resolve (applications may look them up) */
    const char *name;
    json_t *val;
    json_obj_foreach(kb->user, i, name, val) {
        if (hmap_get(&kb->defaults, name)) continue;
        strvec_t *v = user_keys(val);
        if (v) {
            strvec_t *old = hmap_put(&kb->map, name, v);
            if (old) free_sv(old);
        }
    }
}

void tui_keybindings_define(tui_keybindings_t *kb, const char *action, const char *const *chords) {
    strvec_t *v = xcalloc(1, sizeof *v);
    for (size_t i = 0; chords && chords[i]; i++) {
        char c[64];
        if (tui_key_canonical(chords[i], c, sizeof c) && !strvec_contains(v, c)) strvec_push(v, c);
    }
    strvec_t *old = hmap_put(&kb->defaults, action, v);
    if (old) free_sv(old);
    else strvec_push(&kb->order, action);
    rebuild(kb);
}

tui_keybindings_t *tui_keybindings_new(void) {
    tui_keybindings_t *kb = xcalloc(1, sizeof *kb);
    hmap_init(&kb->defaults);
    hmap_init(&kb->map);
    kb->user = json_obj();
    for (size_t i = 0; i < ARRAY_LEN(DEFAULTS); i++) {
        strvec_t *v = xcalloc(1, sizeof *v);
        for (size_t j = 0; j < 6 && DEFAULTS[i].chords[j]; j++) {
            char c[64];
            if (tui_key_canonical(DEFAULTS[i].chords[j], c, sizeof c) && !strvec_contains(v, c)) strvec_push(v, c);
        }
        hmap_put(&kb->defaults, DEFAULTS[i].action, v);
        strvec_push(&kb->order, DEFAULTS[i].action);
    }
    rebuild(kb);
    return kb;
}

void tui_keybindings_free(tui_keybindings_t *kb) {
    if (!kb) return;
    hmap_free(&kb->map, free_sv);
    hmap_free(&kb->defaults, free_sv);
    strvec_free(&kb->order);
    json_free(kb->user);
    free(kb);
}

void tui_keybindings_set_user(tui_keybindings_t *kb, const json_t *cfg) {
    json_free(kb->user);
    kb->user = json_obj();
    const char *name;
    json_t *val;
    if (json_is_obj(cfg)) json_obj_foreach(cfg, i, name, val) if (json_is_str(val) || json_is_arr(val))
        json_set(kb->user, name, json_clone(val));
    rebuild(kb);
}

const json_t *tui_keybindings_user(const tui_keybindings_t *kb) { return kb->user; }

int tui_keybindings_load_json(tui_keybindings_t *kb, const json_t *obj) {
    if (!json_is_obj(obj)) return 0;
    int changed = 0;
    const char *key;
    json_t *val;
    json_obj_foreach(obj, i, key, val) {
        if (!json_is_str(val) && !json_is_arr(val)) continue;
        json_set(kb->user, key, json_clone(val));
        changed++;
    }
    rebuild(kb);
    return changed;
}

int tui_keybindings_load_file(tui_keybindings_t *kb, const char *path) {
    size_t len;
    char *data = fs_read(path, &len);
    if (!data) return -1;
    json_t *j = json_parse(data, len, NULL);
    free(data);
    if (!j) return -1;
    int n = tui_keybindings_load_json(kb, j);
    json_free(j);
    return n;
}

const strvec_t *tui_keybindings_get(const tui_keybindings_t *kb, const char *action) {
    return hmap_get(&kb->map, action);
}

bool tui_keybindings_key_bound(const tui_keybindings_t *kb, const char *chord, const char *action) {
    const strvec_t *v = hmap_get(&kb->map, action);
    char c[64];
    if (!v || !tui_key_canonical(chord, c, sizeof c)) return false;
    for (size_t i = 0; i < v->n; i++)
        if (canon_matches(c, v->v[i])) return true;
    return false;
}

bool tui_keybindings_matches(const tui_keybindings_t *kb, const tui_key_t *k, const char *action) {
    const strvec_t *v = hmap_get(&kb->map, action);
    if (!v || !v->n) return false;
    char id[64];
    tui_key_id(k, id, sizeof id);
    if (!id[0]) return false;
    for (size_t i = 0; i < v->n; i++)
        if (canon_matches(id, v->v[i])) return true;
    return false;
}

static tui_keybindings_t *g_kb;

tui_keybindings_t *tui_keybindings_global(void) {
    if (!g_kb) g_kb = tui_keybindings_new();
    return g_kb;
}

void tui_keybindings_set_global(tui_keybindings_t *kb) {
    if (g_kb && g_kb != kb) tui_keybindings_free(g_kb);
    g_kb = kb;
}

bool tui_kb(const tui_key_t *k, const char *action) {
    return tui_keybindings_matches(tui_keybindings_global(), k, action);
}
