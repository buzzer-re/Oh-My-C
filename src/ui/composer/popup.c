/* popup.c - the open completion of the composer for a Tern terminal: the list of commands, paths and predictions (port of omp
 * ui/composer/completion-popup.tsx) and the mention palette, a `picker` whose search bar shows what is typed in the field's
 * place (the popup of ui/composer/composer.tsx, the rows of autocomplete/mentions/arbiter.ts). */
#include "ui/composer/view.h"

#include "coding/slashcmd.h"
#include "tui/keyhint.h"
#include "tui/mention.h"

#include <ctype.h>

/* `field`: its keypath from the node the popup hangs under */
static void anchor_to_caret(tui_node_t *n, const char *field) {
    json_t *anchor = json_obj();
    json_set_str(anchor, "caret", field);
    tui_node_set(n, "anchor", anchor);
}

/* plainLine: one plain line, whitespace runs collapsed (owned) */
static char *plain_line(const char *s) {
    char *clean = pt_sanitize(s ? s : "");
    size_t w = 0;
    for (const char *p = clean; *p; p++) {
        if (!isspace((unsigned char)*p)) clean[w++] = *p;
        else if (w && clean[w - 1] != ' ') clean[w++] = ' ';
    }
    while (w && clean[w - 1] == ' ') w--;
    clean[w] = 0;
    return clean;
}

/* ---------- the list ---------- */

/* a command's row as omp's native one: what stands still as its detail, the live state apart */
typedef struct {
    const char *icon;    /* by name; NULL none */
    char *detail, *state; /* owned; `detail` NULL: the row's description */
} row_info_t;

static bool names_file_command(const app_t *a, const char *name) {
    for (size_t i = 0; i < a->file_cmds.n; i++)
        if (!strcmp(a->file_cmds.v[i].name, name)) return true;
    for (size_t i = 0; i < a->prompt_tpls.n; i++)
        if (!strcmp(a->prompt_tpls.v[i].name, name)) return true;
    return false;
}

/* nativeCommandText */
static row_info_t command_info(ui_t *u, const char *label) {
    row_info_t r = {0};
    if (str_starts(label, "skill:")) return (row_info_t){.icon = "skill"};
    const tui_ac_default_t *ac = u->editor->ac_ud;
    const slash_cmd_t *builtin = slash_lookup(label);
    r.icon = builtin ? builtin->icon : names_file_command(u->app, label) ? "prompt" : "mcp";
    const char *name = builtin ? builtin->name : label;
    size_t at = 0;
    while (at < ac->commands.n && strcmp(ac->commands.v[at], name)) at++;
    char *live = at < ac->commands.n && ac->describe ? ac->describe(ac->describe_ud, name) : NULL;
    /* a builtin's description names keys: they are drawn with the symbols of now, not of when the command was registered */
    char *still = builtin                ? slash_format_description(builtin->description, tui_key_hint)
                  : at < ac->commands.n ? xstrdup(ac->descriptions.v[at])
                                         : xstrdup("");
    const char *colon = live ? strstr(live, ": ") : NULL;
    if (!live && builtin) r.detail = xstrdup(still);
    if (colon && colon > live && strcmp(live, still)) {
        const char *hint = at < ac->hints.n ? ac->hints.v[at] : "";
        char *detail = *still ? xstrdup(still) : xstrndup(live, (size_t)(colon - live));
        r.detail = *hint ? xasprintf("%s - %s", hint, detail) : xstrdup(detail);
        r.state = xstrdup(colon + 2);
        free(detail);
    }
    free(live), free(still);
    return r;
}

/* the rows are an inline command's choices, each of which runs it */
static bool lists_choices(const tui_editor_t *ed) {
    return ed->ac_actions.n && str_starts(ed->ac_actions.v[0], "slash:") && (!ed->ac_completes.n || !*ed->ac_completes.v[0]);
}

/* the typed part a label starts with, lowercased: the token's last path segment without its sigil, or a choice's argument (owned) */
static char *typed_mark(const tui_editor_t *ed) {
    if (ed->ac_prediction) return xstrdup("");
    size_t n = MIN(ed->ac_prefix_len, ed->cc);
    char *prefix = xstrndup(ed->lines.v[ed->cl] + ed->cc - n, n);
    const char *p = prefix, *cut;
    if (lists_choices(ed)) {
        if ((cut = strrchr(p, ' '))) p = cut + 1;
    } else {
        if (*p && strchr("/@:#$^", *p)) p += p[1] == '"' ? 2 : 1;
        if ((cut = strrchr(p, '/'))) p = cut + 1;
    }
    char *mark = str_lower(p);
    free(prefix);
    return mark;
}

static bool list_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    tui_editor_t *ed = ud;
    const tui_select_list_t *l = ed->ac_list;
    if ((ev->type != TUI_EV_SELECT && ev->type != TUI_EV_ACTIVATE) || !l || !ev->item) return false;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        if (!str_eq(tui_node_key(tui_node_at(n, i)), ev->item)) continue;
        tui_editor_completion_pick(ed, i, ev->type == TUI_EV_ACTIVATE);
        break;
    }
    return true;
}

static void list_row(ui_t *u, const tui_editor_t *ed, tui_node_t *list, const tui_select_item_t *it, const char *mark) {
    bool taken = false; /* a key names one row */
    for (size_t i = 0; i < tui_node_count(list) && !taken; i++) taken = str_eq(tui_node_key(tui_node_at(list, i)), it->value);
    tui_node_t *n = msg_node(list, "item", *it->value && !taken ? it->value : NULL, NULL);
    char *label = plain_line(it->label ? it->label : it->value), *lower = str_lower(label), *glyph = plain_line(it->icon);
    row_info_t info = {0};
    bool command = ed->ac_list->layout.wrap_description && ed->ac_fn == tui_ac_default_provider && !lists_choices(ed);
    if (command) info = command_info(u, label);
    else if (ed->ac_fn == tui_ac_at_provider) { /* a path of a dialog's field: its kind, and the folder it is in */
        const char *path = it->description ? it->description : "", *slash = strrchr(path, '/');
        info.icon = *label && label[strlen(label) - 1] == '/' ? "folder" : "file";
        info.detail = slash && slash > path ? xstrndup(path, (size_t)(slash - path)) : xstrdup("");
    }
    else if (it->icon) info.icon = *it->value && it->value[strlen(it->value) - 1] == '/' ? "folder" : "file";
    if (info.icon) tui_node_set_str(n, "icon", info.icon);
    json_t *spans = !info.icon && *glyph ? msg_span(NULL, glyph, "muted") : NULL;
    size_t marked = *mark && str_starts(lower, mark) ? strlen(mark) : 0;
    if (marked && marked <= strlen(label)) {
        char *head = xstrndup(label, marked);
        spans = msg_span(spans, head, "mark");
        free(head);
    }
    if (marked < strlen(label)) spans = msg_span(spans, label + marked, NULL);
    tui_node_set(n, "label", spans ? spans : json_arr());
    char *detail = plain_line(info.detail ? info.detail : it->description), *state = plain_line(info.state);
    if (*detail) tui_node_set(n, "detail", msg_span(NULL, detail, "muted"));
    if (*state) tui_node_set(n, "value", msg_span(NULL, state, "muted"));
    free(label), free(lower), free(glyph), free(detail), free(state), free(info.detail), free(info.state);
}

tui_node_t *composer_completion(ui_t *u, tui_editor_t *ed, const char *field, int max_lines) {
    const tui_select_list_t *l = ed->ac_list;
    if (!l) return NULL;
    tui_node_t *overlay = msg_node(NULL, "overlay", "complete", "omp.autocomplete");
    anchor_to_caret(overlay, field);
    tui_node_t *list = msg_node(msg_node(overlay, "col", NULL, "omp.select"), "list", "list", NULL);
    json_t *max = json_obj();
    json_set_int(max, "lines", max_lines);
    tui_node_set(list, "max", max);
    tui_node_set_str(list, "empty", "No items");
    tui_node_set_handlers(list, &(tui_handlers_t){.on_event = list_event, .ud = ed});
    char *mark = typed_mark(ed);
    for (size_t i = 0; i < l->visible.n; i++) list_row(u, ed, list, &l->items.v[l->visible.v[i]], mark);
    free(mark);
    if (l->selected < tui_node_count(list)) {
        const char *key = tui_node_key(tui_node_at(list, l->selected));
        tui_node_set(list, "selected", key ? json_str(key) : json_str_own(xasprintf("%zu", l->selected)));
    }
    return overlay;
}

/* ---------- the mention palette ---------- */

static json_t *tags(const mention_tags_t *v, bool chips) {
    json_t *out = json_arr();
    for (size_t i = 0; i < v->n; i++) {
        json_t *t = json_obj();
        json_set(t, "text", msg_str(v->v[i].text));
        if (!chips) json_set_str(t, "tone", v->v[i].style);
        else if (str_eq(v->v[i].style, "accent")) json_set_bool(t, "on", true);
        if (v->v[i].dot) json_set_str(t, "dot", v->v[i].dot);
        json_push(out, t);
    }
    return out;
}

/* providers whose logo another one's file holds (`logo` in omp's catalog rules) */
static const char *logo_of(const char *provider) {
    static const char *const LOGO[][2] = {
        {"alibaba-token-plan", "qwen-portal"}, {"anthropic-long-lived", "anthropic"}, {"antigravity-cli", "google-antigravity"},
        {"apple", "apple-intelligence"}, {"bedrock-mantle", "amazon-bedrock"}, {"cloudflare-workers-ai", "cloudflare-ai-gateway"},
        {"coralbricks-subscription", "coralbricks"}, {"devin-cli", "devin"}, {"devin-windsurf", "devin"}, {"firepass", "fireworks"},
        {"fireworks-nexus", "fireworks"}, {"gitlab-duo-agent", "gitlab-duo"}, {"google-ai-ultra", "google"}, {"kimi-code-global", "kimi-code"},
        {"minimax-cn", "minimax"}, {"minimax-code-cn", "minimax-code"}, {"muse-code", "meta"}, {"ollama-cloud", "ollama"},
        {"openai-codex-device", "openai-codex"}, {"opencode-go", "opencode"}, {"siliconflow-cn", "siliconflow"},
        {"singularityapi-tech", "singularityapi-dev"}, {"xai-oauth", "xai"}, {"xiaomi-token-plan-ams", "xiaomi"},
        {"xiaomi-token-plan-cn", "xiaomi"}, {"xiaomi-token-plan-sgp", "xiaomi"}, {"zai-coding-plan", "zai"},
    };
    for (size_t i = 0; i < ARRAY_LEN(LOGO); i++)
        if (!strcmp(LOGO[i][0], provider)) return LOGO[i][1];
    return provider;
}

/* defaultProviderMark: the terminal's logo of the provider, else its initials (`amazon-bedrock` -> `AB`, `mock` -> `Mo`) */
static json_t *provider_mark(const char *provider) {
    json_t *m = json_obj();
    strvec_t words = {0};
    for (const char *p = provider; *p;) {
        size_t n = strcspn(p, "-_. \t");
        if (n) strvec_push_own(&words, xstrndup(p, n));
        p += n + (p[n] != 0);
    }
    const char *w = words.n ? words.v[0] : provider;
    char text[3] = {(char)toupper((unsigned char)w[0]), words.n > 1 ? (char)toupper((unsigned char)words.v[1][0]) : w[0] ? w[1] : 0, 0};
    json_set_str(m, "text", text);
    json_set_str(m, "seed", provider);
    sb_t icon = SB_INIT;
    sb_append(&icon, "provider:");
    for (const char *p = logo_of(provider); *p; p++) {
        if (isalnum((unsigned char)*p) || *p == '-') sb_putc(&icon, (char)tolower((unsigned char)*p));
        else if (icon.s[icon.len - 1] != '-') sb_putc(&icon, '-');
    }
    json_set(m, "icon", json_str_own(sb_detach(&icon)));
    strvec_free(&words);
    return m;
}

/* a row as the picker takes it; `effort`: the thinking level stepped to on it, NULL none */
static json_t *picker_row(const mention_item_t *it, const char *effort) {
    json_t *r = json_obj();
    json_set_str(r, "id", it->id);
    json_set(r, "label", msg_str(it->plabel));
    if (it->pdetail && *it->pdetail) json_set(r, "detail", msg_str(it->pdetail));
    if (it->provider) json_set(r, "mark", provider_mark(it->provider));
    else if (it->icon) json_set_str(r, "icon", it->icon);
    if (it->mono) json_set_bool(r, "mono", true);
    if (it->dot) json_set_str(r, "dot", it->dot);
    if (it->tone) json_set_str(r, "tone", it->tone);
    if (it->badges.n) json_set(r, "badges", tags(&it->badges, false));
    json_t *chips = tags(&it->chips, true);
    if (effort) {
        for (size_t i = json_len(chips); i-- > 0;)
            if (strvec_contains(&it->efforts, json_get_str(json_at(chips, i), "text"))) json_free(json_arr_remove(chips, i));
        if (strcmp(effort, "auto")) {
            char *dot = mention_thinking_dot(effort);
            json_t *chip = json_obj();
            json_set_str(chip, "text", effort);
            json_set_bool(chip, "on", true);
            json_set(chip, "dot", json_str_own(dot));
            json_push(chips, chip);
        }
    }
    if (json_len(chips) || effort) json_set(r, "chips", chips);
    else json_free(chips);
    if (it->fact_meta || it->fact_right) {
        json_t *facts = json_obj();
        if (it->fact_meta) json_set(facts, "meta", msg_str(it->fact_meta));
        if (it->fact_right) json_set(facts, "right", msg_str(it->fact_right));
        json_set(r, "facts", facts);
    }
    return r;
}

/* the thinking slider of the highlighted model row */
static json_t *level_bar(const mention_item_t *it, const char *effort) {
    json_t *level = json_obj(), *steps = json_arr();
    json_set_str(level, "label", "Thinking");
    if (it->provider) json_set_str(level, "detail", it->provider);
    for (size_t i = 0; i <= it->efforts.n; i++) {
        json_t *step = json_obj();
        json_set_str(step, "id", i ? it->efforts.v[i - 1] : "auto");
        json_set_str(step, "label", i ? it->efforts.v[i - 1] : "default");
        json_push(steps, step);
    }
    json_set(level, "steps", steps);
    json_set_str(level, "value", effort ? effort : it->effort_selected ? it->effort_selected : "auto");
    json_t *keys = json_arr();
    json_push_str(keys, "shift"), json_push_str(keys, "left"), json_push_str(keys, "right");
    json_set(level, "keys", keys);
    return level;
}

static json_t *columns(void) {
    json_t *cols = json_arr();
    for (int i = 0; i < 2; i++) {
        json_t *c = json_obj();
        json_set_str(c, "id", i ? "right" : "meta");
        json_set_str(c, "format", i ? "text" : "dim");
        json_set_int(c, "priority", i + 1);
        json_set_int(c, "min", i ? 6 : 4);
        json_push(cols, c);
    }
    return cols;
}

/* what accepting `it` adds after the mention as typed (#mentionCompletion), NULL when it does not extend it */
static const char *completion_of(const mention_snap_t *s, const mention_item_t *it) {
    const char *insert = it->insert + (s->bare && it->insert[0] == '^');
    size_t n = strlen(s->view.prefix);
    return strlen(insert) > n && !strncasecmp(insert, s->view.prefix, n) ? insert + n : NULL;
}

static bool picker_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    tui_editor_t *ed = u->editor;
    const mention_snap_t *s = ed->msnap;
    (void)n;
    if (!s) return false;
    if ((ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) && ev->item) {
        for (size_t i = 0; i < s->items.n; i++)
            if (str_eq(s->items.v[i]->id, ev->item)) {
                tui_editor_mention_pick(ed, i, ev->type == TUI_EV_ACTIVATE);
                break;
            }
        return true;
    }
    if (ev->type != TUI_EV_ACTION || !ev->act) return false;
    if (!strcmp(ev->act, "close")) tui_editor_completion_close(ed);
    else if (!strcmp(ev->act, "clear")) tui_editor_mention_clear(ed); /* the empty state's Clear search */
    else if (!strcmp(ev->act, "level") && ev->value) tui_editor_mention_level(ed, ev->value);
    else if (!strcmp(ev->act, "scope") && ev->value) {
        for (int i = 0; i < MCAT_N; i++)
            if (!strcmp(mention_scope_id(i), ev->value)) {
                tui_editor_mention_scope(ed, i);
                break;
            }
    } else return false;
    return true;
}

static tui_node_t *mention_picker(ui_t *u) {
    const tui_editor_t *ed = u->editor;
    const mention_snap_t *s = ed->msnap;
    const mention_view_t *v = &s->view;
    const mention_item_t *sel = (size_t)ed->msel < s->items.n ? s->items.v[ed->msel] : NULL;
    tui_node_t *n = msg_node(NULL, "picker", "complete", "omp.mention-picker");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = picker_event, .ud = u});
    static const char *const FIXED[][2] = {{"size", "md"}, {"density", "snug"}, {"layout", "rows"}, {"search", "bar"},
                                           {"flow", "up"}, {"preview", "none"}, {"empty", "No matching mentions"}};
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    tui_node_set_bool(n, "modal", false);
    anchor_to_caret(n, "line/input");
    tui_node_set(n, "columns", columns());
    char *typed = NULL;
    if (s->bare) typed = xstrdup(v->prefix);
    tui_node_set(n, "query", msg_str(typed ? typed : v->typed));
    free(typed);
    const char *completion = sel ? completion_of(s, sel) : NULL;
    if (completion) tui_node_set(n, "completion", msg_str(completion));
    json_t *scopes = json_arr(), *items = json_arr(), *order = json_arr();
    const char *placeholder = "Search";
    for (size_t i = 0; i < v->nscopes; i++) {
        json_t *scope = json_obj();
        json_set_str(scope, "id", mention_scope_id(v->scopes[i].id));
        json_set_str(scope, "label", v->scopes[i].label);
        json_set_str(scope, "icon", mention_scope_icon(v->scopes[i].id));
        if (v->scopes[i].count) json_set_int(scope, "count", v->scopes[i].count);
        json_push(scopes, scope);
        if (v->scopes[i].id != v->scope) continue;
        placeholder = v->scopes[i].label;
        tui_node_set_str(n, "scope", mention_scope_id(v->scope));
    }
    tui_node_set(n, "scopes", scopes);
    tui_node_set_str(n, "placeholder", placeholder);
    for (size_t i = 0; i < s->items.n; i++) json_push(items, picker_row(s->items.v[i], s->items.v[i] == sel ? ed->meffort : NULL));
    for (size_t i = 0; i < v->order.n; i++) {
        const mention_row_t *row = &v->order.v[i];
        if (!row->group) {
            json_push(order, json_str(s->items.v[row->item]->id));
            continue;
        }
        json_t *group = json_obj();
        const char *id = mention_category_id(row->cat);
        json_set_str(group, "group", id ? id : "categories");
        json_set_str(group, "label", row->label);
        if (row->count) json_set_int(group, "count", row->count);
        json_push(order, group);
    }
    tui_node_set(n, "items", items);
    tui_node_set(n, "order", order);
    if (sel) tui_node_set_str(n, "selected", sel->id);
    if (sel && mention_level_shown(s, ed->msel, ed->meffort)) tui_node_set(n, "level", level_bar(sel, ed->meffort));
    if (!s->items.n && v->loading) tui_node_set_str(n, "state", "loading");
    return n;
}

tui_node_t *composer_popup(ui_t *u) {
    if (u->editor->msnap) return mention_picker(u);
    return composer_completion(u, u->editor, "line/input", u->editor->ac_max_visible);
}
