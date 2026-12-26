/* plan_save.c - where to save a plan: a path (empty: the suggested one), Save and Cancel (port of omp packages/tui overlays/
 * plan-save-overlay.ts, and for a Tern terminal of coding-agent/src/ui/overlays/panels/plan-save.tsx) */
#include "ui/overlays/common.h"

struct ui_plan_save {
    tui_component_t base;
    ui_input_t in;
    char *suggested;
    void (*done)(void *ud, const char *path);
    void *ud;
    bool finished;
};

static void ps_render(tui_component_t *c, int width, strvec_t *out) {
    ui_plan_save_t *s = (ui_plan_save_t *)c;
    int inner = MAX(0, width - 4);
    char *prompt = tui_fgs(NULL, TUI_TC_DIM, "Path: ");
    char *input;
    int avail = inner - tui_visible_width(prompt);
    if (!s->in.v.len) {
        if (avail <= 0) input = xstrdup(prompt);
        else {
            char *sug = tui_truncate_to_width(s->suggested, MAX(0, avail - 1), "\xe2\x80\xa6");
            char *d = tui_fgs(NULL, TUI_TC_DIM, sug);
            input = xasprintf("%s%s\x1b[7m \x1b[27m%s", prompt, c->focused ? TUI_CURSOR_MARKER : "", d);
            free(d);
            free(sug);
        }
    } else {
        /* Input: text with a reverse-video cursor cell, scrolled to keep the cursor visible */
        const char *v = sb_cstr(&s->in.v);
        char *before = xstrndup(v, s->in.cur);
        const char *at = v + s->in.cur;
        size_t cl = 0;
        if (*at) {
            cl = 1;
            while (at[cl] && ((unsigned char)at[cl] & 0xC0) == 0x80) cl++;
        }
        char *cur = cl ? xstrndup(at, cl) : xstrdup(" ");
        char *after = xstrdup(at + cl);
        int bw = tui_visible_width(before);
        int room = MAX(1, avail - 1);
        char *shown_before = bw > room ? tui_slice_cols(before, bw - room, room) : xstrdup(before);
        input = xasprintf("%s%s%s\x1b[7m%s\x1b[27m%s", prompt, shown_before, c->focused ? TUI_CURSOR_MARKER : "", cur, after);
        char *t = tui_truncate_to_width(input, inner, "");
        free(input);
        input = t;
        free(shown_before);
        free(after);
        free(cur);
        free(before);
    }
    char *sub = ui_editor_key("tui.input.submit"), *can = ui_editor_key("tui.select.cancel");
    char *hint = xasprintf("%s save \xc2\xb7 %s cancel", sub, can);
    char *dh = tui_fgs(NULL, TUI_TC_DIM, hint);
    strvec_push_own(out, ui_box_top(width, "Save plan"));
    strvec_push_own(out, ui_box_row(input, width));
    strvec_push_own(out, ui_box_row(dh, width));
    strvec_push_own(out, ui_box_bottom(width));
    free(dh), free(hint), free(sub), free(can), free(input), free(prompt);
}

static void ps_finish(ui_plan_save_t *s, const char *path) {
    if (s->finished) return;
    s->finished = true;
    s->done(s->ud, path);
}

/* ---------- the sheet in a Tern terminal ---------- */

static void ps_save(ui_plan_save_t *s) {
    char *t = str_trim(ui_input_value(&s->in));
    ps_finish(s, *t ? t : s->suggested);
    free(t);
}

static bool ps_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    ui_plan_save_t *s = ud;
    if (s->finished) return true;
    if (ev->type == TUI_EV_EDIT) {
        ov_input_event(&s->in, ev, false);
        tui_component_request_render(&s->base);
    } else if (dock_click(ev, "save")) ps_save(s);
    else if (dock_click(ev, "cancel")) ps_finish(s, NULL);
    else return false;
    return true;
}

/* a small sheet at the bottom edge, where the plan review's dock is */
static tui_node_t *ps_describe(tui_component_t *c) {
    ui_plan_save_t *s = (ui_plan_save_t *)c;
    if (!tui_native_rendering()) return NULL;
    tui_node_t *sheet = ov_sheet("omp.overlay.planSave", NULL), *col = msg_node(sheet, "col", NULL, NULL), *n;
    tui_node_set_str(sheet, "anchor", "bottom");
    tui_node_set_str(sheet, "size", "sm");
    tui_node_set_str(sheet, "head", "Save plan");
    tui_node_set_str(col, "gap", "md");
    ov_handle(col, c, ps_event);
    n = ov_input(col, NULL, &s->in, NULL, false);
    tui_node_set_str(n, "prompt", "Path: ");
    tui_node_set_bool(n, "sendable", false);
    if (!*ui_input_value(&s->in)) {
        n = msg_spans(col, "default", NULL, msg_span(msg_span(NULL, "Empty saves to ", "dim"), s->suggested, "path"));
        tui_node_set_str(n, "truncate", "middle");
    }
    n = msg_node(col, "row", "actions", "omp.actions");
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "sm");
    tui_node_set_int(msg_node(n, "spacer", NULL, NULL), "grow", 1);
    const char *no = dock_key("tui.select.cancel", "escape"), *yes = dock_key("tui.input.submit", "enter");
    char *no_tip = dock_tooltip("Cancel", no), *yes_tip = dock_tooltip("Save", yes);
    ov_button(n, "cancel", "Cancel", &(ov_button_t){.title = no_tip, .keycap = no});
    ov_button(n, "save", "Save", &(ov_button_t){.title = yes_tip, .tone = "accent", .keycap = yes});
    free(no_tip), free(yes_tip);
    return sheet;
}

static tui_node_t *ps_focus(tui_component_t *c) { return tui_node_at(c->node, 0); }

static bool ps_key(tui_component_t *c, const tui_key_t *k) {
    ui_plan_save_t *s = (ui_plan_save_t *)c;
    if (s->finished) return true;
    if (tui_kb(k, "tui.select.cancel") || (tui_native_rendering() && tui_key_matches(k, "ctrl+g"))) {
        ps_finish(s, NULL);
        return true;
    }
    if (tui_kb(k, "tui.input.submit") || tui_key_matches(k, "enter")) {
        ps_save(s);
        return true;
    }
    const char *v = sb_cstr(&s->in.v);
    if (tui_key_matches(k, "backspace")) {
        if (s->in.cur > 0) {
            size_t st = s->in.cur - 1;
            while (st > 0 && ((unsigned char)v[st] & 0xC0) == 0x80) st--;
            char *rest = xstrdup(v + s->in.cur);
            sb_truncate(&s->in.v, st);
            sb_append(&s->in.v, rest);
            free(rest);
            s->in.cur = st;
        }
    } else if (tui_key_matches(k, "delete")) {
        if (v[s->in.cur]) {
            size_t en = s->in.cur + 1;
            while (v[en] && ((unsigned char)v[en] & 0xC0) == 0x80) en++;
            char *rest = xstrdup(v + en);
            sb_truncate(&s->in.v, s->in.cur);
            sb_append(&s->in.v, rest);
            free(rest);
        }
    } else if (tui_key_matches(k, "left")) {
        while (s->in.cur > 0) {
            s->in.cur--;
            if (((unsigned char)v[s->in.cur] & 0xC0) != 0x80) break;
        }
    } else if (tui_key_matches(k, "right")) {
        if (v[s->in.cur]) {
            s->in.cur++;
            while (v[s->in.cur] && ((unsigned char)v[s->in.cur] & 0xC0) == 0x80) s->in.cur++;
        }
    } else if (tui_key_matches(k, "home") || tui_key_matches(k, "ctrl+a")) s->in.cur = 0;
    else if (tui_key_matches(k, "end") || tui_key_matches(k, "ctrl+e")) s->in.cur = s->in.v.len;
    else if (tui_key_matches(k, "ctrl+u")) {
        char *rest = xstrdup(v + s->in.cur);
        sb_clear(&s->in.v);
        sb_append(&s->in.v, rest);
        free(rest);
        s->in.cur = 0;
    } else if ((k->kind == TUI_KEY_PASTE || (k->text && !(k->mods & ~TUI_MOD_SHIFT))) && k->text) {
        char *rest = xstrdup(v + s->in.cur);
        sb_truncate(&s->in.v, s->in.cur);
        for (const char *q = k->text; *q; q++)
            if ((unsigned char)*q >= 0x20 && *q != 0x7f) sb_putc(&s->in.v, *q);
        size_t nc = s->in.v.len;
        sb_append(&s->in.v, rest);
        free(rest);
        s->in.cur = nc;
    }
    tui_component_request_render(c);
    return true;
}

static void ps_destroy(tui_component_t *c) {
    ui_plan_save_t *s = (ui_plan_save_t *)c;
    ui_input_free(&s->in);
    free(s->suggested);
    free(s);
}

static const tui_component_vt PS_VT = {"plan-save", ps_render, ps_key, NULL, ps_destroy};

ui_plan_save_t *ui_plan_save_new(const char *suggested, void (*done)(void *ud, const char *path), void *ud) {
    ui_plan_save_t *s = xcalloc(1, sizeof *s);
    tui_component_init(&s->base, &PS_VT);
    s->base.describe = ps_describe;
    s->base.focus_node = ps_focus;
    s->suggested = xstrdup(suggested ? suggested : "PLAN.md");
    s->done = done;
    s->ud = ud;
    return s;
}

tui_component_t *ui_plan_save_component(ui_plan_save_t *s) { return &s->base; }

void ui_plan_save_set_suggested(ui_plan_save_t *s, const char *path) {
    free(s->suggested);
    s->suggested = xstrdup(path ? path : "PLAN.md");
    tui_component_request_render(&s->base);
}
