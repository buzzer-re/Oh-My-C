/* report.c - read-only command reports (port of omp overlays/report-panel.ts and CommandController's
 * showCommandReport / #showFullscreenSheet / dismissCommandReport / clearCommandReport).
 *
 * A report that fits the rows above the editor docks there (the reportContainer slot between the /btw panel
 * and the error banner): the editor keeps focus and Esc (app.interrupt) takes it away. A taller one opens as a
 * focused full-screen page on the alternate screen whose body scrolls on the arrow/page/Home/End keys. The
 * same full-screen host serves other focused pages (the /context viewer).
 *
 * In a Tern terminal every report is a sheet over the session, titled by it, whose body the terminal scrolls. */
#include "ui/overlays/common.h"
#include "ui/ui.h"

#include <math.h>

/* ---------- report panel ---------- */

typedef struct {
    tui_component_t base;
    ui_t *u;
    char *title;
    tui_component_t *body;
    int scroll, body_rows, total_rows;
    char *source;    /* natively: the text of `body` */
    bool styled;     /* it carries escapes (reportTextView), else it is markdown */
    ui_report_sheet_t sheet;
    tui_scroll_req_t scrolled;
    bool fullscreen; /* holdFocus: the hint names tui.select.cancel; the cap is the terminal height */
} report_t;

/* text-mode rows around the scrolled body: the borders, two spacers and the footer */
#define TEXT_CHROME_ROWS 5

static struct {
    ui_t *u;
    report_t *docked;       /* the report shown above the editor */
    tui_component_t *sheet; /* the focused full-screen page */
    int start, height;      /* the slot's rows in the last frame */
    bool seen;
} R;

static char *close_key(bool fullscreen) {
    char *k = ui_editor_key(fullscreen ? "tui.select.cancel" : "app.interrupt");
    if (*k) return k;
    free(k);
    return tui_key_hint("escape");
}

/* the report box at `width`, cut to `cap` rows (< 0: uncapped) */
static void report_lines(report_t *r, int width, int cap, strvec_t *out) {
    int inner = MAX(1, width - 4);
    strvec_t body = {0};
    tui_component_render(r->body, inner, &body);
    int rows = (int)body.n;
    int body_max = cap < 0 ? rows : MAX(1, cap - TEXT_CHROME_ROWS);
    bool overflows = rows > body_max;
    r->body_rows = MIN(rows, body_max);
    strvec_t lines = {0};
    strvec_push_own(&lines, ui_box_top(width, r->title));
    strvec_push_own(&lines, ui_box_row("", width));
    if (!overflows) {
        r->total_rows = rows;
        r->scroll = 0;
        for (size_t i = 0; i < body.n; i++) strvec_push_own(&lines, ui_box_row(body.v[i], width));
    } else {
        /* ScrollView (scrollbar auto, Ellipsis.Omit): the body one column narrower plus a dim │ track / accent █ thumb */
        strvec_free(&body);
        tui_component_render(r->body, MAX(1, inner - 1), &body);
        rows = (int)body.n;
        r->total_rows = rows;
        int h = r->body_rows, maxoff = MAX(0, rows - h);
        r->scroll = MAX(0, MIN(r->scroll, maxoff));
        int size = MAX(1, MIN((h * h) / MAX(1, rows), h));
        int ts = maxoff ? (int)lround((double)r->scroll / maxoff * (h - size)) : 0;
        for (int i = 0; i < h; i++) {
            int bi = r->scroll + i;
            const char *src = bi < rows ? body.v[bi] : "";
            char *tr = tui_truncate_to_width(src, inner - 1, "");
            char *fit = tui_pad_to_width(tr, inner - 1);
            bool thumb = i >= ts && i < ts + size;
            char *bar = tui_fgs(NULL, thumb ? TUI_TC_ACCENT : TUI_TC_DIM, thumb ? "\xe2\x96\x88" : "\xe2\x94\x82");
            char *row = xasprintf("%s%s", fit, bar);
            strvec_push_own(&lines, ui_box_row(row, width));
            free(row);
            free(bar);
            free(fit);
            free(tr);
        }
    }
    strvec_push_own(&lines, ui_box_row("", width));
    char *close = close_key(r->fullscreen), *hint;
    if (overflows) {
        char *pu = ui_editor_key("tui.select.pageUp"), *pd = ui_editor_key("tui.select.pageDown");
        hint = xasprintf("%s/%s scroll \xc2\xb7 %s to close", pu, pd, close);
        free(pu);
        free(pd);
    } else {
        hint = xasprintf("%s to close", close);
    }
    char *hs = tui_fgs(NULL, TUI_TC_MUTED, hint);
    strvec_push_own(&lines, ui_box_row(hs, width));
    strvec_push_own(&lines, ui_box_bottom(width));
    free(hs);
    free(hint);
    free(close);
    for (size_t i = 0; i < lines.n && (cap < 0 || (int)i < cap); i++) strvec_push(out, lines.v[i]);
    strvec_free(&lines);
    strvec_free(&body);
}

static void report_render(tui_component_t *c, int width, strvec_t *out) {
    report_t *r = (report_t *)c;
    if (!r->fullscreen) { /* docked: the slot renders it */
        report_lines(r, width, ui_report_rows(r->u), out);
        return;
    }
    int cap = MAX(1, tui_term(r->u->tui)->rows);
    size_t start = out->n;
    report_lines(r, width, cap, out);
    while ((int)(out->n - start) < cap) strvec_push(out, "");
}

static bool report_key(tui_component_t *c, const tui_key_t *k) {
    report_t *r = (report_t *)c;
    if (tui_kb(k, "tui.select.cancel")) {
        ui_close_sheet(r->u);
        return true;
    }
    if (tui_native_rendering()) {
        if (ov_scroll_key(&r->scrolled, k)) tui_component_request_render(c);
        return true;
    }
    int page = MAX(1, r->body_rows - 1);
    if (tui_kb(k, "tui.select.up")) r->scroll--;
    else if (tui_kb(k, "tui.select.down")) r->scroll++;
    else if (tui_kb(k, "tui.select.pageUp")) r->scroll -= page;
    else if (tui_kb(k, "tui.select.pageDown")) r->scroll += page;
    else if (tui_key_matches(k, "home")) r->scroll = 0;
    else if (tui_key_matches(k, "end")) r->scroll = r->total_rows;
    else return true;
    tui_component_request_render(c);
    return true;
}

static void report_destroy(tui_component_t *c) {
    report_t *r = (report_t *)c;
    tui_component_destroy(r->body);
    free(r->title);
    free(r->source);
    free(r);
}

/* ---------- the sheet in a Tern terminal (panels/report-panel.tsx) ---------- */

static bool report_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    if (!dock_click(ev, "close")) return false;
    ui_close_sheet(((report_t *)ud)->u);
    return true;
}

static void report_canvas(tui_node_t *n, int width, strvec_t *out, void *ud) {
    UNUSED(n);
    tui_component_render(((report_t *)ud)->body, width, out);
}

static tui_node_t *report_describe(tui_component_t *c) {
    report_t *r = (report_t *)c;
    if (!tui_native_rendering() || !r->fullscreen) return NULL;
    tui_node_t *sheet = ov_sheet(r->sheet.role ? r->sheet.role : "omp.overlay.report", NULL);
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set(sheet, "head", msg_str(r->sheet.head ? r->sheet.head : r->title));
    ov_handle(sheet, c, report_event);
    if (r->sheet.content) {
        tui_node_t *content = r->sheet.content();
        tui_node_set_scroll(content, r->scrolled);
        tui_node_add(sheet, content);
        return sheet;
    }
    tui_node_t *col = msg_node(sheet, "col", NULL, NULL), *body = msg_node(col, "col", "body", "omp.report.body");
    tui_node_set_str(col, "gap", "md");
    tui_node_set_scroll(body, r->scrolled);
    if (!r->source) {
        tui_node_add(body, tui_node_canvas(&(tui_canvas_t){.paint = report_canvas, .ud = r}));
    } else if (r->styled) {
        json_t *spans = ov_styled_spans(r->source);
        if (json_len(spans)) {
            tui_node_set_str(msg_spans(body, NULL, NULL, spans), "wrap", "word");
        } else {
            json_free(spans);
            tui_node_set_bool(msg_node(body, "col", NULL, NULL), "hidden", true);
        }
    } else {
        msg_md(body, NULL, r->source);
    }
    ov_close_button(ov_actions(col));
    return sheet;
}

static uint64_t report_version(tui_component_t *c, int width) {
    UNUSED(width);
    const report_t *r = (const report_t *)c;
    return tui_native_rendering() && (r->source || r->sheet.content) ? (uint64_t)r->scrolled.n + 1 : 0;
}

static const tui_component_vt REPORT_VT = {"report-panel", report_render, report_key, NULL, report_destroy};

/* ---------- the docking slot (omp reportContainer) ---------- */

static void slot_render(tui_component_t *c, int width, strvec_t *out) {
    size_t start = out->n;
    if (R.docked) tui_component_render(&R.docked->base, width, out);
    R.start = (int)(tui_frame_base(c->tui) + start);
    R.height = (int)(out->n - start);
    R.seen = true;
}

static const tui_component_vt SLOT_VT = {"report-slot", slot_render, NULL, NULL, NULL};

tui_component_t *ui_report_slot_new(ui_t *u) {
    R.u = u;
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &SLOT_VT);
    return c;
}

int ui_report_rows(ui_t *u) {
    if (!R.seen || tui_alt_screen_active(u->tui)) return -1;
    const strvec_t *prev = tui_prev_lines(u->tui);
    int below = (int)prev->n - (R.start + R.height);
    if (below < 0) return -1;
    return MAX(0, tui_term(u->tui)->rows - below);
}

/* ---------- full-screen sheet host ---------- */

void ui_close_sheet(ui_t *u) {
    tui_component_t *s = R.sheet;
    if (!s) return;
    R.sheet = NULL;
    tui_overlay_hide(u->tui, s);
    tui_alt_screen(u->tui, false);
    /* a prompt that asked for the keys while the page was open has them now */
    if (!tui_focus(u->tui) || tui_focus(u->tui) == &u->editor->base) ui_focus_editor_area(u);
    tui_request_render(u->tui);
    tui_component_destroy(s);
}

void ui_show_sheet(ui_t *u, tui_component_t *c) {
    ui_report_clear(u);
    R.sheet = c;
    tui_alt_screen(u->tui, true);
    tui_overlay_opts_t o = {TUI_ANCHOR_TOP, 0, 0, 0, 0};
    tui_overlay_show(u->tui, c, &o);
    tui_overlay_block_under(u->tui, c); /* blockUnderlyingFocus (omp 61384081d3) */
    tui_request_render(u->tui);
}

static bool drop_docked(ui_t *u) {
    if (!R.docked) return false;
    report_t *r = R.docked;
    R.docked = NULL;
    tui_component_destroy(&r->base);
    tui_request_render(u->tui);
    return true;
}

/* dismissCommandReport: Shell.dismissDock, so the report's rows don't stay blank over a dock held at the bottom */
bool ui_report_dismiss(ui_t *u) {
    if (!drop_docked(u)) return false;
    tui_release_dock(u->tui);
    return true;
}

void ui_report_clear(ui_t *u) {
    drop_docked(u);
    ui_close_sheet(u);
}

/* takes `body`; `source` is copied */
static void show(ui_t *u, const char *title, tui_component_t *body, const char *source, bool styled, const ui_report_sheet_t *sheet) {
    ui_report_clear(u);
    report_t *r = xcalloc(1, sizeof *r);
    tui_component_init(&r->base, &REPORT_VT);
    r->base.describe = report_describe;
    r->base.version = report_version;
    r->source = source ? xstrdup(source) : NULL;
    r->styled = styled;
    if (sheet) r->sheet = *sheet;
    r->u = u;
    char *t = xstrdup(title ? title : "");
    for (char *q = t; *q; q++)
        if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
    r->title = str_trim(t);
    free(t);
    r->body = body;
    if (tui_native_rendering()) {
        r->fullscreen = true;
        ui_show_sheet(u, &r->base);
        return;
    }
    tui_term_t *tm = tui_term(u->tui);
    int inline_rows = ui_report_rows(u);
    if (inline_rows < 0) inline_rows = tm->rows;
    /* heightAt: the whole box when nothing caps it */
    strvec_t probe = {0};
    tui_component_render(body, MAX(1, tm->cols - 4), &probe);
    int need = (int)probe.n + TEXT_CHROME_ROWS;
    strvec_free(&probe);
    if (need > inline_rows) {
        r->fullscreen = true;
        ui_show_sheet(u, &r->base);
    } else {
        R.docked = r;
        tui_attach(u->tui, &r->base);
        tui_request_render(u->tui);
    }
}

void ui_show_report(ui_t *u, const char *title, tui_component_t *body) { show(u, title, body, NULL, false, NULL); }

void ui_show_text_report(ui_t *u, const char *title, const char *styled) {
    show(u, title, &tui_text_new(styled, 0, 0)->base, styled, true, NULL);
}

void ui_show_report_as(ui_t *u, const char *title, const char *markdown, const ui_report_sheet_t *sheet) {
    char *t = str_trim(markdown ? markdown : "");
    show(u, title, &tui_markdown_new(t, 0, 0)->base, t, false, sheet);
    free(t);
}

/* a titled markdown report (#showMarkdownPanel) */
void ui_show_markdown_report(ui_t *u, const char *title, const char *markdown) { ui_show_report_as(u, title, markdown, NULL); }
