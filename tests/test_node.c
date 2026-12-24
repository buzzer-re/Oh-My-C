/* test_node.c - the retained UI tree (src/tui/node.c): patching, change tracking, slots, the surface and event delivery */
#include "tui/node.h"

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

static tui_node_t *text(const char *key, const char *s) {
    tui_node_t *n = tui_node_new("text");
    tui_node_set_key(n, key);
    tui_node_set_str(n, "text", s);
    return n;
}

static const char *text_of(const tui_node_t *n) { return json_get_str(tui_node_props(n), "text"); }

static void test_props(void) {
    tui_node_t *n = tui_node_new("text");
    uint64_t rev = tui_node_rev(n);
    CHECK(json_is_obj(tui_node_props(n)) && json_len(tui_node_props(n)) == 0, "a new node has no props");
    tui_node_set_str(n, "tone", "accent");
    CHECK(tui_node_rev(n) > rev, "a new prop is a change");
    rev = tui_node_rev(n);
    tui_node_set_str(n, "tone", "accent");
    tui_node_set(n, "missing", NULL);
    tui_node_set_props(n, json_parse_str("{\"tone\":\"accent\"}"));
    CHECK(tui_node_rev(n) == rev, "setting what is there is no change");
    tui_node_set(n, "tone", NULL);
    CHECK(tui_node_rev(n) > rev && !json_get(tui_node_props(n), "tone"), "NULL removes a prop");

    CHECK(tui_node_role(n) == NULL, "no role");
    tui_node_set(n, "term", json_parse_str("{\"role\":\"omp.painted\"}"));
    CHECK(str_eq(tui_node_role(n), "omp.painted"), "term.role stands in for role");
    tui_node_set_str(n, "role", "omp.sent");
    CHECK(str_eq(tui_node_role(n), "omp.sent"), "role comes first");

    tui_node_set_bool(n, "hidden", true);
    CHECK(tui_node_hidden(n), "hidden");
    tui_node_set_bool(n, "hidden", false);
    CHECK(!tui_node_hidden(n), "shown again");
    tui_node_unref(n);
}

static void test_append(void) {
    tui_node_t *n = tui_node_new("md");
    tui_node_append_text(n, "ab", 2);
    CHECK(str_eq(text_of(n), "ab"), "the first append creates the text");
    size_t moves = 0, len = 2;
    const json_t *val = json_get(tui_node_props(n), "text");
    for (int i = 0; i < 20000; i++) {
        const char *before = text_of(n);
        uint64_t rev = tui_node_rev(n);
        tui_node_append_text(n, "xyz", 3);
        len += 3;
        moves += text_of(n) != before;
        if (tui_node_rev(n) <= rev) {
            CHECK(false, "an append is a change");
            break;
        }
    }
    val = json_get(tui_node_props(n), "text");
    CHECK(val->u.str.len == len && strlen(val->u.str.s) == len, "every append arrived: %zu of %zu", val->u.str.len, len);
    CHECK(moves <= 16, "the text was copied %zu times", moves);
    uint64_t rev = tui_node_rev(n);
    tui_node_append_text(n, "", 0);
    CHECK(tui_node_rev(n) == rev, "appending nothing is no change");
    /* the grown buffer goes away with the text it was made for */
    tui_node_set_str(n, "text", "short");
    tui_node_append_text(n, " and longer", 11);
    CHECK(str_eq(text_of(n), "short and longer"), "append after set: %s", text_of(n));
    tui_node_set_props(n, json_parse_str("{\"text\":\"p\"}"));
    tui_node_append_text(n, "q", 1);
    CHECK(str_eq(text_of(n), "pq"), "append after set_props: %s", text_of(n));
    tui_node_unref(n);
}

static void test_children(void) {
    tui_node_t *a = tui_node_new("col"), *b = tui_node_new("col");
    tui_node_t *x = text("x", "x"), *y = text("y", "y"), *z = text("z", "z");
    tui_node_add(a, x);
    tui_node_add(a, z);
    tui_node_insert(a, 1, y);
    CHECK(tui_node_count(a) == 3 && tui_node_at(a, 1) == y && tui_node_at(a, 2) == z, "insert in the middle");
    CHECK(tui_node_parent(y) == a && tui_node_at(a, 3) == NULL, "parent and bounds");
    uint64_t rev = tui_node_rev(a);
    tui_node_add(b, tui_node_ref(y));
    CHECK(tui_node_parent(y) == b && tui_node_count(a) == 2 && tui_node_count(b) == 1, "adding moves a node");
    CHECK(tui_node_rev(a) > rev, "the old parent changed");
    tui_node_insert(a, 0, tui_node_ref(z));
    CHECK(tui_node_at(a, 0) == z && tui_node_at(a, 1) == x && tui_node_count(a) == 2, "moving within a parent");
    tui_node_ref(x);
    tui_node_clear(a);
    CHECK(tui_node_count(a) == 0 && tui_node_parent(x) == NULL, "a node held elsewhere survives its parent's clear");
    tui_node_unref(x);
    tui_node_remove(a, y);
    CHECK(tui_node_parent(y) == b, "removing from a parent it is not in does nothing");
    tui_node_unref(a);
    tui_node_unref(b);
}

static void test_revisions(void) {
    tui_node_t *root = tui_node_new("col"), *mid = tui_node_new("col"), *other = tui_node_new("col");
    tui_node_t *leaf = text(NULL, "a");
    tui_node_add(root, mid);
    tui_node_add(root, other);
    tui_node_add(mid, leaf);
    uint64_t root_rev = tui_node_rev(root), root_tree = tui_node_tree_rev(root), mid_rev = tui_node_rev(mid),
             mid_tree = tui_node_tree_rev(mid), other_tree = tui_node_tree_rev(other);
    tui_node_set_str(leaf, "text", "b");
    CHECK(tui_node_rev(root) == root_rev && tui_node_rev(mid) == mid_rev, "a change below is not the node's own");
    CHECK(tui_node_tree_rev(root) > root_tree && tui_node_tree_rev(mid) > mid_tree, "it shows in the ancestors' trees");
    CHECK(tui_node_tree_rev(other) == other_tree, "a sibling is untouched");
    root_tree = tui_node_tree_rev(root);
    tui_node_set_key(leaf, "k");
    CHECK(tui_node_tree_rev(root) > root_tree, "a key is a change");
    root_tree = tui_node_tree_rev(root);
    tui_node_set_reveal(leaf, (tui_reveal_t){TUI_REVEAL_END, 1});
    CHECK(tui_node_tree_rev(root) > root_tree, "a reveal is a change");
    root_tree = tui_node_tree_rev(root);
    tui_node_set_scroll(leaf, (tui_scroll_req_t){"page-up", 1});
    CHECK(tui_node_tree_rev(root) > root_tree, "a scroll request is a change");
    root_tree = tui_node_tree_rev(root);
    tui_node_set_scroll(leaf, (tui_scroll_req_t){"page-up", 1});
    tui_node_set_reveal(leaf, (tui_reveal_t){TUI_REVEAL_END, 1});
    tui_node_set_key(leaf, "k");
    CHECK(tui_node_tree_rev(root) == root_tree, "the same again is none");
    tui_node_unref(root);
}

static tui_node_t *list_of(const char *keys) {
    tui_node_t *n = tui_node_new("col");
    for (; *keys; keys++) {
        char k[2] = {*keys, 0};
        tui_node_add(n, text(k, k));
    }
    return n;
}

static void test_patch(void) {
    tui_node_t *n = list_of("abc");
    tui_node_t *a = tui_node_at(n, 0), *b = tui_node_at(n, 1), *c = tui_node_at(n, 2);
    uint64_t rev = tui_node_rev(n), tree = tui_node_tree_rev(n), a_rev = tui_node_rev(a), b_rev = tui_node_rev(b);
    tui_node_patch(n, list_of("abc"));
    CHECK(tui_node_tree_rev(n) == tree && tui_node_rev(n) == rev, "the same description changes nothing");

    tui_node_t *fresh = list_of("abc");
    tui_node_set_str(tui_node_at(fresh, 1), "text", "B");
    tui_node_patch(n, fresh);
    CHECK(tui_node_at(n, 0) == a && tui_node_at(n, 1) == b && tui_node_at(n, 2) == c, "patched nodes keep their identity");
    CHECK(tui_node_rev(n) == rev && tui_node_tree_rev(n) > tree, "the list itself is the same");
    CHECK(tui_node_rev(a) == a_rev && tui_node_rev(b) > b_rev && str_eq(text_of(b), "B"), "only what differs is marked");

    /* a reorder with a removal and an addition */
    rev = tui_node_rev(n);
    a_rev = tui_node_rev(a);
    tui_node_patch(n, list_of("cda"));
    CHECK(tui_node_count(n) == 3 && tui_node_at(n, 0) == c && tui_node_at(n, 2) == a, "keyed nodes move");
    CHECK(str_eq(tui_node_key(tui_node_at(n, 1)), "d") && tui_node_parent(tui_node_at(n, 1)) == n, "a new one comes in");
    CHECK(tui_node_rev(n) > rev && tui_node_rev(a) == a_rev, "the order is the parent's change");

    /* repeated keys pair up in order */
    tui_node_patch(n, list_of("xx"));
    tui_node_t *x0 = tui_node_at(n, 0), *x1 = tui_node_at(n, 1);
    tui_node_patch(n, list_of("yxx"));
    CHECK(tui_node_at(n, 1) != tui_node_at(n, 2), "a repeated key never yields one node twice");
    CHECK((tui_node_at(n, 1) == x0 || tui_node_at(n, 1) == x1) && (tui_node_at(n, 2) == x0 || tui_node_at(n, 2) == x1),
          "both are kept");
    tui_node_unref(n);
}

static void test_patch_unkeyed(void) {
    tui_node_t *n = tui_node_new("col");
    tui_node_add(n, text(NULL, "one"));
    tui_node_add(n, text(NULL, "two"));
    tui_node_t *one = tui_node_at(n, 0), *two = tui_node_ref(tui_node_at(n, 1));
    tui_node_t *fresh = tui_node_new("col");
    tui_node_add(fresh, text(NULL, "1"));
    tui_node_t *md = tui_node_new("md");
    tui_node_add(fresh, md);
    tui_node_patch(n, fresh);
    CHECK(tui_node_at(n, 0) == one && str_eq(text_of(one), "1"), "matched by index");
    CHECK(tui_node_at(n, 1) == md && tui_node_parent(md) == n, "another kind replaces the node");
    CHECK(tui_node_parent(two) == NULL, "the old one left");
    tui_node_unref(two);

    /* the same key on another kind */
    fresh = tui_node_new("col");
    tui_node_t *keyed = text("k", "t");
    tui_node_add(fresh, keyed);
    tui_node_patch(n, fresh);
    fresh = tui_node_new("col");
    md = tui_node_new("md");
    tui_node_set_key(md, "k");
    tui_node_add(fresh, md);
    tui_node_patch(n, fresh);
    CHECK(tui_node_count(n) == 1 && tui_node_at(n, 0) == md, "a key does not carry over to another kind");
    tui_node_unref(n);
}

static bool take_a(tui_node_t *n, const tui_event_t *ev, void *ud) { return false; }
static bool take_b(tui_node_t *n, const tui_event_t *ev, void *ud) { return true; }

static void paint_none(tui_node_t *n, int width, strvec_t *out, void *ud) {}
static int freed;
static void count_free(void *ud) { freed++; }

static void test_patch_rest(void) {
    tui_node_t *n = text("k", "t"), *fresh = text("j", "t");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = take_a});
    tui_node_set_handlers(fresh, &(tui_handlers_t){.on_event = take_b});
    tui_node_set_reveal(fresh, (tui_reveal_t){TUI_REVEAL_START, 0});
    tui_node_set_scroll(fresh, (tui_scroll_req_t){"end", 3});
    tui_node_settle(fresh);
    tui_node_patch(n, fresh);
    CHECK(str_eq(tui_node_key(n), "j") && tui_node_reveal(n).at == TUI_REVEAL_START && tui_node_scroll(n).n == 3 &&
              tui_node_handlers(n)->on_event == take_b && tui_node_settled(n),
          "key, reveal, scroll, handlers and settling are taken over");
    tui_node_unref(n);

    int ud1, ud2;
    freed = 0;
    n = tui_node_canvas(&(tui_canvas_t){.paint = paint_none, .free_ud = count_free, .ud = &ud1});
    uint64_t rev = tui_node_rev(n);
    tui_node_patch(n, tui_node_canvas(&(tui_canvas_t){.paint = paint_none, .free_ud = count_free, .ud = &ud1}));
    CHECK(tui_node_rev(n) > rev && freed == 0, "a canvas counts as changed; shared data stays");
    tui_node_patch(n, tui_node_canvas(&(tui_canvas_t){.paint = paint_none, .free_ud = count_free, .ud = &ud2}));
    CHECK(freed == 1 && tui_node_canvas_of(n)->ud == &ud2, "the old canvas data is freed");
    tui_node_unref(n);
    CHECK(freed == 2, "a canvas frees its data");
    n = tui_node_new("col");
    CHECK(tui_node_canvas_of(n) == NULL, "only a canvas has one");
    tui_node_unref(n);
}

static void test_slots(void) {
    static const char slot_a, slot_b;
    tui_node_t *n = tui_node_new("col"), *child = tui_node_new("text");
    int v;
    freed = 0;
    tui_node_add(n, child);
    tui_node_set_slot(child, &slot_a, &v, count_free);
    tui_node_set_slot(child, &slot_b, &v, NULL);
    CHECK(tui_node_slot(child, &slot_a) == &v && tui_node_slot(n, &slot_a) == NULL, "slots are per node");
    tui_node_set_slot(child, &slot_a, &v, count_free);
    CHECK(freed == 0, "setting the same value keeps it");
    tui_node_set_slot(child, &slot_a, &freed, count_free);
    CHECK(freed == 1, "a replaced value is freed");
    tui_node_patch(n, tui_node_new("col"));
    CHECK(freed == 2, "slots go with their node");
    child = tui_node_new("text");
    tui_node_set_slot(child, &slot_a, &v, count_free);
    tui_node_set_slot(child, &slot_a, NULL, NULL);
    CHECK(freed == 3 && tui_node_slot(child, &slot_a) == NULL, "NULL empties a slot");
    tui_node_unref(child);
    CHECK(freed == 3, "once");
    tui_node_unref(n);
}

static void count_change(void *ud) { ++*(int *)ud; }

static void test_surface(void) {
    tui_surface_t *s = tui_surface_new();
    int changes = 0;
    tui_surface_on_change(s, count_change, &changes);
    tui_node_t *main_ = tui_surface_region(s, TUI_REGION_MAIN), *dock = tui_surface_region(s, TUI_REGION_DOCK);
    CHECK(main_ != dock && strcmp(tui_node_kind(main_), "col") == 0, "regions are cols");
    tui_node_t *block = tui_node_new("col"), *leaf = text(NULL, "a");
    tui_node_add(block, leaf);
    tui_node_add(main_, block);
    CHECK(changes == 1, "mounting is a change");
    tui_node_set_str(leaf, "text", "b");
    CHECK(changes == 1, "told once until the frame is drawn");
    tui_surface_clear_changed(s);
    tui_node_set_str(leaf, "text", "b");
    CHECK(changes == 1, "nothing changed");
    tui_node_set_str(leaf, "text", "c");
    CHECK(changes == 2, "a change deep below is told");

    /* settle */
    tui_surface_clear_changed(s);
    uint64_t rev = tui_node_rev(block), tree = tui_node_tree_rev(block), region = tui_node_tree_rev(main_);
    CHECK(!tui_node_settled(block), "live");
    tui_node_settle(block);
    CHECK(tui_node_settled(block) && changes == 3, "settling asks for a frame");
    CHECK(tui_node_rev(block) == rev && tui_node_tree_rev(block) == tree && tui_node_tree_rev(main_) > region,
          "the block looks the same, the region holds news");
    tui_surface_clear_changed(s);
    tui_node_settle(block);
    CHECK(changes == 3, "settled once");
    tui_node_set_str(leaf, "text", "d");
    CHECK(changes == 4 && tui_node_settled(block), "a later change still shows");

    /* focus */
    tui_node_t *panel = tui_node_new("col"), *field = tui_node_new("editor");
    tui_node_add(panel, field);
    tui_surface_focus(s, field);
    CHECK(tui_surface_focused(s) == NULL, "a node outside the surface cannot hold the keys");
    tui_node_add(dock, panel);
    tui_surface_clear_changed(s);
    changes = 0;
    tui_surface_focus(s, field);
    CHECK(tui_surface_focused(s) == field && changes == 1, "focus is a change");
    tui_node_add(tui_surface_region(s, TUI_REGION_LAYER), tui_node_ref(panel));
    CHECK(tui_surface_focused(s) == field, "moving within the surface keeps the focus");
    tui_node_ref(field);
    tui_node_clear(tui_surface_region(s, TUI_REGION_LAYER));
    CHECK(tui_surface_focused(s) == NULL, "a removed node loses the focus, also when it lives on");
    tui_node_add(dock, field);
    tui_surface_focus(s, field);
    tui_node_remove(dock, field);
    CHECK(tui_surface_focused(s) == NULL, "freed with the focus");

    tui_surface_clear_changed(s);
    changes = 0;
    tui_surface_set_cover_inline(s, true);
    tui_surface_set_cover_inline(s, true);
    CHECK(changes == 1 && tui_surface_cover_inline(s), "cover");
    tui_surface_free(s);

    tui_node_t *o = tui_node_new("overlay");
    CHECK(!tui_node_is_modal_overlay(o), "not modal");
    tui_node_set_bool(o, "modal", true);
    CHECK(tui_node_is_modal_overlay(o), "modal");
    tui_node_set_bool(o, "hidden", true);
    CHECK(!tui_node_is_modal_overlay(o), "a hidden overlay covers nothing");
    tui_node_unref(o);
}

static void check_path(const tui_node_t *n, const char *want) {
    char *p = tui_node_keypath(n);
    CHECK(strcmp(p, want) == 0, "keypath '%s', want '%s'", p, want);
    free(p);
}

typedef struct {
    int calls;
    bool take, remove;
} taker_t;

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    taker_t *t = ud;
    t->calls++;
    if (t->remove) tui_node_remove(tui_node_parent(n), n);
    return t->take;
}
static bool on_key(tui_node_t *n, const tui_key_t *k, void *ud) { return on_event(n, NULL, ud); }
static bool on_paste(tui_node_t *n, const char *text, size_t len, void *ud) {
    return len == 3 && memcmp(text, "abc", 3) == 0 && on_event(n, NULL, ud);
}

static void test_dispatch(void) {
    tui_surface_t *s = tui_surface_new();
    tui_node_t *dock = tui_surface_region(s, TUI_REGION_DOCK);
    tui_node_t *block = tui_node_new("col"), *row = tui_node_new("row"), *leaf = text("leaf", "x");
    tui_node_set_key(block, "composer");
    tui_node_add(row, tui_node_new("icon"));
    tui_node_add(row, leaf);
    tui_node_add(block, row);
    tui_node_add(dock, tui_node_new("spacer"));
    tui_node_add(dock, block);
    check_path(leaf, "composer/0/leaf");
    check_path(tui_node_at(row, 0), "composer/0/0");
    check_path(tui_node_at(dock, 0), "0");

    taker_t inner = {0}, outer = {.take = true};
    tui_node_set_handlers(leaf, &(tui_handlers_t){on_event, on_key, on_paste, &inner});
    tui_node_set_handlers(block, &(tui_handlers_t){on_event, on_key, on_paste, &outer});
    CHECK(tui_node_bubble(leaf, &(tui_event_t){.type = TUI_EV_SELECT}), "taken above");
    CHECK(inner.calls == 1 && outer.calls == 1, "offered to the node, then to the ancestor that has a handler");
    CHECK(tui_node_bubble_key(leaf, &(tui_key_t){.kind = TUI_KEY_ENTER}) && outer.calls == 2, "keys bubble");
    CHECK(tui_node_bubble_paste(leaf, "abc", 3) && outer.calls == 3 && inner.calls == 3, "pastes bubble");
    inner.take = true;
    CHECK(tui_node_bubble(leaf, &(tui_event_t){.type = TUI_EV_SELECT}) && outer.calls == 3, "taken: goes no further");
    inner.take = outer.take = false;
    CHECK(!tui_node_bubble(leaf, &(tui_event_t){.type = TUI_EV_SELECT}), "nobody took it");
    CHECK(!tui_node_bubble(NULL, &(tui_event_t){.type = TUI_EV_SELECT}), "no node");
    /* a handler that removes its own node, the last reference to it */
    inner.take = inner.remove = true;
    CHECK(tui_node_bubble(leaf, &(tui_event_t){.type = TUI_EV_SELECT}) && tui_node_count(row) == 1, "removed while handling");
    tui_surface_free(s);

    const char *ref;
    char *act = tui_event_act(&(tui_event_t){.act = "open=a=b"}, &ref);
    CHECK(strcmp(act, "open") == 0 && strcmp(ref, "a=b") == 0, "act=ref: %s %s", act, ref);
    free(act);
    act = tui_event_act(&(tui_event_t){.act = "open=x", .value = "v"}, &ref);
    CHECK(strcmp(act, "open=x") == 0 && strcmp(ref, "v") == 0, "a value stands apart: %s %s", act, ref);
    free(act);
    act = tui_event_act(&(tui_event_t){.act = "close"}, &ref);
    CHECK(strcmp(act, "close") == 0 && *ref == 0, "no ref: %s %s", act, ref);
    free(act);
}

int main(void) {
    test_props();
    test_append();
    test_children();
    test_revisions();
    test_patch();
    test_patch_unkeyed();
    test_patch_rest();
    test_slots();
    test_surface();
    test_dispatch();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    puts("test_node: ok");
    return 0;
}
