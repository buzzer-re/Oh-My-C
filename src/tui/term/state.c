/* state.c - what widgets keep per node, and the events they send (port of omp packages/tui/src/term/widgets.ts). */
#include "tui/term/kinds.h"

static const char g_slot;

static void state_free(void *p) {
    pt_state_t *s = p;
    free(s->hover);
    free(s->tab_hover);
    free(s->drag_from);
    free(s->drag_to);
    pt_field_free(s->field);
    free(s);
}

pt_state_t *pt_state(tui_node_t *n) {
    pt_state_t *s = tui_node_slot(n, &g_slot);
    if (!s) {
        s = xcalloc(1, sizeof *s);
        s->option_hover = -1;
        tui_node_set_slot(n, &g_slot, s, state_free);
    }
    return s;
}

void pt_state_set(tui_node_t *n, char **slot, const char *value) {
    if (str_eq(*slot, value)) return;
    char *own = value ? xstrdup(value) : NULL;
    free(*slot);
    *slot = own;
    tui_node_touch(n);
}

void pt_state_set_int(tui_node_t *n, int *slot, int value) {
    if (*slot == value) return;
    *slot = value;
    tui_node_touch(n);
}

void pt_emit(tui_node_t *n, tui_event_t ev) {
    /* the program may patch or drop the node, whose props the strings come from, while it reads the event */
    tui_node_ref(n);
    char *key = ev.key ? xstrdup(ev.key) : tui_node_keypath(n), *item = ev.item ? xstrdup(ev.item) : NULL,
         *act = ev.act ? xstrdup(ev.act) : NULL, *value = ev.value ? xstrdup(ev.value) : NULL;
    ev.key = key;
    ev.item = item;
    ev.act = act;
    ev.value = value;
    tui_node_bubble(n, &ev);
    free(key);
    free(item);
    free(act);
    free(value);
    tui_node_unref(n);
}

pt_mouse_t pt_mouse(const tui_key_t *k) {
    int b = 0, x, y;
    char final = 'm';
    if (!k->text || sscanf(k->text, "\x1b[<%d;%d;%d%c", &b, &x, &y, &final) != 4) return (pt_mouse_t){PT_RELEASE, 0};
    int button = b & 3;
    if (b & 64) return (pt_mouse_t){button & 1 ? PT_WHEEL_DOWN : PT_WHEEL_UP, 0};
    if (b & 32) return (pt_mouse_t){button == 3 ? PT_MOVE : PT_DRAG, button};
    return (pt_mouse_t){final == 'M' ? PT_PRESS : PT_RELEASE, button};
}
