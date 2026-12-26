/* pages.c - the setup wizard in a Tern terminal (port of the native trees of omp coding-agent/src/ui/setup/splash.tsx and wizard.tsx):
 * the splash, the frame around a scene, and the outro. Tern plays what moves. */
#include "ui/setup/pages.h"

tui_node_t *setup_page(tui_node_t **body) {
    tui_node_t *page = msg_node(NULL, "overlay", NULL, "omp.app.screen");
    json_t *screen = json_obj();
    json_set_str(screen, "role", "omp.app.setup");
    tui_node_set_str(page, "size", "full");
    tui_node_set(page, "page", screen);
    *body = msg_node(page, "col", NULL, "omp.setup");
    tui_node_set_int(*body, "grow", 1);
    return page;
}

static tui_node_t *grown(tui_node_t *parent, const char *kind, const char *key, const char *role) {
    tui_node_t *n = msg_node(parent, kind, key, role);
    tui_node_set_int(n, "grow", 1);
    return n;
}

static void mark(tui_node_t *parent, const char *role, int w) {
    tui_node_t *n = msg_node(parent, "image", "logo", role);
    tui_node_set_str(n, "builtin", "omp");
    tui_node_set_str(n, "alt", "omp");
    tui_node_set_int(n, "w", w);
}

static tui_node_t *word(tui_node_t *parent, const char *key, const char *role, const char *text, const char *style) {
    tui_node_t *n = msg_spans(parent, key, role, msg_span(NULL, text, style));
    tui_node_set_str(n, "wrap", "none");
    return n;
}

void setup_splash(tui_node_t *parent) {
    tui_node_t *col = grown(parent, "col", "splash", "omp.setup.splash"), *row, *names;
    tui_node_set_str(col, "align", "center");
    msg_click(col, "skip");
    grown(col, "spacer", "top", NULL);
    row = msg_node(col, "row", "lockup", "omp.welcome.lockup");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "md");
    mark(row, "omp.welcome.logo", 128);
    names = msg_node(row, "col", "mark", "omp.welcome.mark");
    word(names, "omp.welcome.wordmark", "omp.welcome.wordmark", UI_APP_NAME, "strong");
    word(names, "omp.welcome.version", "omp.welcome.version", "v" OMC_VERSION, "dim mono");
    grown(col, "spacer", "bottom", NULL);
    row = msg_node(col, "row", "hint", "omp.setup.hint");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    msg_spans(row, NULL, NULL, msg_span(NULL, "Press", "muted"));
    dock_kbd(row, NULL, "enter");
    msg_spans(row, NULL, NULL, msg_span(NULL, "to begin", "muted"));
}

/* one step of the strip, and the rule before it */
static void step(tui_node_t *strip, const char *label, int i, int at) {
    char key[24], number[12];
    if (i) {
        snprintf(key, sizeof key, "line:%d", i);
        tui_node_set_str(msg_node(strip, "rule", key, "omp.setup.step.line"), "tone", i <= at ? "success" : "muted");
    }
    snprintf(key, sizeof key, "step:%d", i);
    snprintf(number, sizeof number, "%d", i + 1);
    tui_node_t *row = msg_node(strip, "row", key, "omp.setup.step");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "tone", i < at ? "success" : i == at ? "accent" : "muted");
    if (i < at) msg_icon(row, NULL, "omp.setup.step.disc", "check");
    else tui_node_set_str(msg_text(row, NULL, "omp.setup.step.disc", number), "wrap", "none");
    tui_node_set_str(msg_text(row, NULL, "omp.setup.step.label", label), "wrap", "none");
}

tui_node_t *setup_scene(tui_node_t *parent, const char *id, const char *const *steps, int n, int at) {
    tui_node_t *col = grown(parent, "col", "scene", "omp.setup.scene"), *head = msg_node(col, "row", "head", "omp.setup.head");
    tui_node_t *brand = msg_node(head, "row", "brand", "omp.setup.brand"), *strip = msg_node(head, "row", "steps", "omp.setup.steps");
    tui_node_set_str(head, "align", "center");
    tui_node_set_str(brand, "align", "center");
    tui_node_set_str(strip, "align", "center");
    mark(brand, "omp.setup.mark", 22);
    word(brand, "name", "omp.setup.brand.name", UI_APP_NAME, "strong");
    word(brand, "label", "omp.setup.brand.label", "Setup", "muted");
    for (int i = 0; i < n; i++) step(strip, steps[i], i, at);
    char *hint = tui_key_hint("ctrl+c"), *title = xasprintf("Exit setup  %s", hint), *key = xasprintf("body:%s", id);
    ov_button(head, "exit", "Exit setup", &(ov_button_t){.title = title, .keycap = "ctrl+c"});
    tui_node_t *body = grown(col, "col", key, "omp.setup.body");
    free(hint), free(title), free(key);
    return body;
}

void setup_outro(tui_node_t *parent, const char *model) {
    tui_node_t *col = grown(parent, "col", "outro", "omp.setup.outro");
    tui_node_set_str(col, "align", "center");
    msg_click(col, "continue");
    grown(col, "spacer", "top", NULL);
    mark(col, "omp.setup.outro.mark", 72);
    word(col, "title", "omp.setup.outro.title", "You're all set", "strong");
    if (model) {
        tui_node_t *n = msg_spans(col, "model", "omp.setup.outro.model", msg_span(msg_span(msg_span(NULL, "Default model", "muted"), " \xc2\xb7 ", "dim"), model, "muted"));
        tui_node_set_str(n, "wrap", "none");
        tui_node_set_str(n, "truncate", "end");
    }
    word(col, "status", "omp.setup.outro.status", "Starting " UI_APP_NAME "\xe2\x80\xa6", "muted");
    tui_node_set(msg_node(col, "progress", "progress", "omp.setup.outro.progress"), "value", json_null());
    grown(col, "spacer", "bottom", NULL);
}
