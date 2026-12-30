/* working.c - the working row: what the agent is doing while a turn runs (port of omp ui/dock/working.tsx and
 * ui/styles/dock/working.ts).
 *
 * Natively a starburst spinner (a ring that empties while a retry waits), the elapsed time, the label shimmering, an
 * indeterminate bar while compacting, and Stop, whose click is the interrupt key. Tern clocks all of it. In a text terminal a
 * blank row, then the interrupt key where a spinner would stand and the label shimmering, the trailer docked right; a retry
 * or a compaction shows a spinner and a muted line ending in `(⎋ to cancel)`. */
#include "ui/dock/dock.h"

#include "config/settings.h"
#include "config/usage.h"
#include "tui/color.h"
#include "tui/motion.h"

#include <math.h>

#define NATIVE_TICK_MS 500 /* what a retry's countdown moves by natively */

/* ---------- labels ---------- */

/* retryReason: `<reason>; resets in <left>` (owned), NULL when nothing is known */
static char *retry_reason(const ui_dock_t *d, int64_t elapsed) {
    const char *reason = d->retry.reason;
    if (d->retry.reset <= 0) return reason ? xstrdup(reason) : NULL;
    char *left = usage_fmt_duration((double)MAX((int64_t)0, d->retry.reset - elapsed));
    char *r = reason ? xasprintf("%s; resets in %s", reason, left) : xasprintf("resets in %s", left);
    free(left);
    return r;
}

/* workingLabel: what the native row says */
static char *native_label(const ui_dock_t *d, const dock_working_t *w) {
    if (w->kind != UI_ROW_RETRY) return xstrndup(w->label, strcspn(w->label, "\n"));
    char *why = retry_reason(d, w->elapsed);
    char *r = xasprintf("Retrying \xc2\xb7 attempt %d of %d%s%s", d->retry.attempt, d->retry.max, why ? " \xc2\xb7 " : "", why ? why : "");
    free(why);
    return r;
}

/* workingMessage: the line of a retry or a compaction in a text terminal */
static char *maintenance_message(const ui_dock_t *d, const dock_working_t *w) {
    char *cancel = w->key ? xasprintf(" (%s to cancel)", tui_sym("key.esc")) : xstrdup(""), *r;
    if (w->kind != UI_ROW_RETRY) {
        r = xasprintf("%s%s", w->label, cancel);
    } else {
        char *left = fmt_duration((double)(d->retry.delay - w->elapsed)), *why = retry_reason(d, w->elapsed);
        r = why ? xasprintf("Retrying (%d/%d) in %s \xc2\xb7 %s%s", d->retry.attempt, d->retry.max, left, why, cancel)
                : xasprintf("Retrying (%d/%d) in %s" PT_ELLIPSIS "%s", d->retry.attempt, d->retry.max, left, cancel);
        free(why);
        free(left);
    }
    free(cancel);
    return r;
}

/* ---------- the nodes ---------- */

static void stop_turn(void *ud) { ui_stop(ud); }

static bool on_working(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (!dock_click(ev, "interrupt")) return false;
    tui_post(((ui_t *)ud)->tui, stop_turn, ud); /* it may take the row down, or a dialog up */
    return true;
}

static void native_row(tui_node_t *row, ui_t *u, dock_working_t w) {
    const char *title = ui_session_title(u);
    bool retry = w.kind == UI_ROW_RETRY, accent = title && *title && settings_bool("statusLine.sessionAccent", true);
    tui_shimmer_mode_t mode = tui_shimmer_mode();
    if (retry) {
        w.elapsed -= w.elapsed % NATIVE_TICK_MS;
        double left = MAX(0.0, (double)(u->dock.retry.delay - w.elapsed));
        tui_node_t *ring = msg_node(row, "meter", "countdown", NULL);
        tui_node_set(ring, "value", json_num(u->dock.retry.delay > 0 ? round(left / (double)u->dock.retry.delay * 100) / 100 : 0));
        tui_node_set_str(ring, "style", "ring");
        tui_node_set_str(ring, "size", "sm");
    } else {
        tui_node_t *spinner = msg_node(row, "spinner", "spinner", NULL);
        tui_node_set_str(spinner, "style", "starburst");
        tui_node_set_str(spinner, "tone", "accent");
    }
    tui_node_t *elapsed = msg_node(row, "elapsed", "elapsed", NULL);
    tui_node_set_int(elapsed, "age", w.age);
    tui_node_set_str(elapsed, "format", "short");
    msg_text(row, "sep", "omp.working.sep", "\xc2\xb7");
    char *text = native_label(&u->dock, &w);
    tui_node_t *label = msg_node(row, mode == TUI_SHIMMER_DISABLED ? "text" : "shimmer", "label", "omp.working.label");
    tui_node_set(label, "spans", *text ? msg_span(NULL, text, accent ? "accent" : "muted") : json_arr());
    free(text);
    if (mode != TUI_SHIMMER_DISABLED) {
        json_t *palette = json_obj();
        json_set_str(palette, "low", "dim");
        json_set_str(palette, "mid", accent ? "accent" : "muted");
        json_set_str(palette, "high", "accent");
        tui_node_set_str(label, "mode", mode == TUI_SHIMMER_KITT ? "kitt" : "classic");
        tui_node_set(label, "palette", palette);
    }
    tui_node_set_int(msg_node(row, "row", "fill", NULL), "grow", 1);
    if (w.kind == UI_ROW_COMPACTION) msg_node(row, "progress", "progress", NULL); /* without a value: indeterminate */
    if (!w.key && !w.stoppable) return;
    const char *verb = retry ? "Cancel" : "Stop";
    char *hint = w.key ? dock_tooltip(verb, w.key) : xstrdup(verb);
    tui_node_t *stop = msg_node(row, "row", "stop", "omp.working.stop");
    tui_node_set_str(stop, "gap", "xs");
    tui_node_set_str(stop, "align", "center");
    tui_node_set_str(stop, "title", hint);
    msg_click(stop, "interrupt");
    if (w.key) dock_kbd(stop, NULL, w.key);
    msg_text(stop, NULL, NULL, verb);
    free(hint);
}

/* the facts of the look: a Tern terminal never gets them */
static json_t *working_term(ui_t *u, const dock_working_t *w) {
    json_t *term = json_obj();
    if (w->kind != UI_ROW_TURN) {
        json_set(term, "message", json_str_own(maintenance_message(&u->dock, w)));
        json_set_str(term, "tone", w->kind == UI_ROW_RETRY ? "warning" : "accent");
        json_set_int(term, "frame", w->frame);
        return term;
    }
    const char *title = ui_session_title(u);
    json_set_str(term, "label", w->label);
    if (w->key) json_set_bool(term, "key", true);
    json_set_int(term, "now", now_ms());
    if (title && *title && settings_bool("statusLine.sessionAccent", true)) json_set_int(term, "accent", tui_session_accent(title, TH()));
    if (w->trailer) json_set_str(term, "trailer", w->trailer);
    return term;
}

tui_node_t *dock_working_row(ui_t *u, const dock_working_t *w) {
    tui_node_t *row = msg_node(NULL, "row", NULL, "omp.working");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    if (tui_native_rendering()) {
        tui_node_set_handlers(row, &(tui_handlers_t){.on_event = on_working, .ud = u});
        native_row(row, u, *w);
    } else {
        tui_node_set(row, "term", working_term(u, w));
    }
    return row;
}

tui_node_t *dock_retry_hint(void) {
    const char *key = dock_key("app.retry", "f5");
    tui_node_t *row = msg_node(NULL, "row", NULL, "omp.hint.retry");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(msg_icon(row, NULL, NULL, "loop"), "tone", "muted");
    dock_kbd(row, "key", key);
    msg_spans(row, NULL, NULL, msg_span(NULL, "to retry", "muted"));
    json_t *term = json_obj();
    json_set_str(term, "key", key);
    tui_node_set(row, "term", term);
    return row;
}

/* ---------- the looks ---------- */

/* shimmerText: a band sweeping at 30 cells/s over low/mid/high tiers: a cosine bump (classic) or a bright head ping-ponging
 * with a quadratic trail behind it (kitt); disabled renders every tier as the mid color */
static char *shimmer(const char *text, int64_t now, const char *low, const char *mid, const char *high) {
    int total = (int)utf8_strlen(text);
    if (!total) return xstrdup("");
    tui_shimmer_mode_t mode = tui_shimmer_mode();
    if (mode == TUI_SHIMMER_DISABLED) return xasprintf("%s%s\x1b[39m", mid, text);
    double travel = (double)now / 1000.0 * 30.0;
    bool kitt = mode == TUI_SHIMMER_KITT, going_right = true;
    double pos, lo, hi;
    if (kitt) {
        int range = total - 1;
        if (range <= 0) pos = 0;
        else {
            double sweep = fmod(travel, 2.0 * range);
            going_right = sweep < range;
            pos = going_right ? sweep : 2.0 * range - sweep;
        }
        lo = going_right ? pos - 0.6 - 7 : pos - 0.6;
        hi = going_right ? pos + 0.6 : pos + 0.6 + 7;
    } else {
        pos = fmod(travel, total + 20);
        lo = pos - 10 - 6;
        hi = pos - 10 + 6;
    }
    sb_t b = SB_INIT;
    int run = -1, idx = 0;
    const char *p = text;
    while (*p) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        int tier = 0;
        if (idx >= lo && idx <= hi) {
            double in;
            if (kitt) {
                double delta = idx - pos, behind = going_right ? -delta : delta;
                if (fabs(delta) <= 0.6) in = 1;
                else if (behind <= 0.6) in = 0;
                else {
                    double tt = (behind - 0.6) / 7;
                    in = tt >= 1 ? 0 : (1 - tt) * (1 - tt);
                }
            } else {
                double dist = fabs(idx + 10 - pos);
                in = dist >= 6 ? 0 : 0.5 * (1 + cos(M_PI * dist / 6));
            }
            tier = in >= 0.65 ? 2 : in >= 0.22 ? 1 : 0;
        }
        if (tier != run) {
            if (run == 2) sb_append(&b, "\x1b[22m\x1b[39m");
            else if (run >= 0) sb_append(&b, "\x1b[39m");
            if (tier == 2) sb_append(&b, "\x1b[1m");
            sb_append(&b, tier == 0 ? low : tier == 1 ? mid : high);
            run = tier;
        }
        sb_appendn(&b, p, (size_t)k);
        p += k;
        idx++;
    }
    sb_append(&b, run == 2 ? "\x1b[22m\x1b[39m" : "\x1b[39m");
    return sb_detach(&b);
}

/* ` ⎋ Working…`, the message shimmering, and the trailer docked right when two cells stay free */
static const char *turn_row(tui_node_t *n, tui_paint_t *cx, int width) {
    const json_t *accent = pt_term(n, "accent");
    const char *label = json_sv(pt_term(n, "label")), *trailer = json_sv(pt_term(n, "trailer"));
    char mb[32], db[32], *key = ui_editor_key("app.interrupt");
    const char *low = tui_fg_seq(TH(), TUI_TC_DIM), *mid = tui_fg_seq(TH(), TUI_TC_MUTED), *high = tui_fg_seq(TH(), TUI_TC_ACCENT);
    const char *glyph = pt_term(n, "key") ? pt_fmt(cx, " %s", key) : "", *lead;
    free(key);
    if (accent) {
        uint32_t a = (uint32_t)accent->u.num.d;
        mid = high = tui_rgb_fg(TH(), a, mb, sizeof mb);
        lead = pt_fmt(cx, "%s%s\x1b[39m", tui_rgb_fg(TH(), tui_adjust_hsv(a, 0, 0.55, 0.65), db, sizeof db), glyph);
    } else {
        lead = pt_fmt(cx, "%s%s\x1b[39m", tui_fg_seq(TH(), TUI_TC_MUTED), glyph);
    }
    int pad = tui_padding_x(1); /* tui.tight */
    int gap = trailer ? width - pad - tui_visible_width(glyph) - 1 - tui_visible_width(label) - tui_visible_width(trailer) : 0;
    const char *text = pt_keep(cx, shimmer(label, (int64_t)json_get_num(pt_prop(n, "term"), "now", 0), low, mid, high));
    return pt_fmt(cx, "%s%s %s%s%s", pt_spaces(cx, pad), lead, text, pt_spaces(cx, gap >= 2 ? gap : 0), gap >= 2 ? trailer : "");
}

static void paint_working(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *message = json_sv(pt_term(n, "message")), *row;
    if (message) { /* a retry, a compaction */
        const char *const *frames;
        size_t count = tui_sym_spinner("activity", &frames);
        const char *frame = count ? frames[(size_t)json_get_int(pt_prop(n, "term"), "frame", 0) % count] : "*";
        tui_tc_t tone = str_eq(json_sv(pt_term(n, "tone")), "warning") ? TUI_TC_WARNING : TUI_TC_ACCENT;
        row = pt_fmt(cx, " %s %s", pt_fg(cx, tone, frame), pt_fg(cx, TUI_TC_MUTED, message));
    } else {
        row = turn_row(n, cx, width);
    }
    pt_row(out, "");
    pt_row(out, tui_visible_width(row) > width ? pt_cut(cx, row, width, "") : row);
}

/* a blank row, then ` <key> to retry` where the working row's key stood */
static void paint_retry_hint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    char *key = tui_key_hint(json_sv(pt_term(n, "key")));
    const char *row = pt_fmt(cx, "%s%s%s", pt_spaces(cx, tui_padding_x(1) + 1), pt_fg(cx, TUI_TC_DIM, key), pt_fg(cx, TUI_TC_MUTED, " to retry"));
    free(key);
    int width = tui_paint_width(cx);
    pt_row(out, "");
    pt_row(out, tui_visible_width(row) > width ? pt_cut(cx, row, width, "") : row);
}

void dock_working_look(void) {
    tui_painter_define_role("row", "omp.working", false, paint_working);
    tui_painter_define_role("row", "omp.hint.retry", false, paint_retry_hint);
}
