/* copysel.c - the `/copy` picker (port of omp overlays/copy-selector.ts and overlays/copy-targets.ts, as
 * shipped in omp 18.14.2).
 *
 * A fullscreen page on the alternate screen over the transcript itself: the current branch replayed as the
 * transcript renders it (the rewind selector's engine, ui_tx_* in rewind.c), with a green dotted outline
 * on the turn Enter would copy. The outline's top rule advertises Tab's descent into the turn's inner
 * blocks (`3 blocks ⇥`): fenced code, `>`-quotes, bash/eval commands, tool output and http(s) links, each
 * shown as a captioned, highlighted 12-row preview whose outline steps per block. Left/Right jump between
 * user turns and `f` filters the turns by words, as in /rewind (omp e9a492a637). Enter copies the
 * outlined turn or block, `o` opens a link block, Tab/Left/Esc ascend, Esc closes. Captions carry clickable
 * `⧉ copy` / `↗ open` controls (SGR mouse on the alternate screen). `a` replays turns older than the
 * 600-entry window, the expand key toggles tool output, PgUp/PgDn/Home/End/Shift+arrows and the wheel
 * scroll without moving the selection. A Tern terminal draws the same state as a picker (overlays/copy_selector.c).
 *
 * The copy-targets helpers (`/copy code|cmd|link`, `/open`) work on the agent's messages. */
#include "ui/copysel.h"

#include "ui/overlays/common.h"
#include "ui/overlays/select_sheet.h"
#include "ui/rewind.h"

#include <ctype.h>
#include <limits.h>

#define BLOCK_PREVIEW_LINES 12
#define OUTLINE_TC TUI_TC_SUCCESS

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

static bool blank(const char *s) {
    for (; s && *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* ---------- copy-targets.ts ---------- */

void ui_md_blocks_free(ui_md_blocks_t *b) {
    for (size_t i = 0; i < b->n; i++) free(b->v[i].kind), free(b->v[i].lang), free(b->v[i].text);
    vec_free(b);
}

static void push_block(ui_md_blocks_t *out, const char *kind, const char *lang, char *text) {
    ui_md_block_t blk = {xstrdup(kind), lang ? xstrdup(lang) : NULL, text};
    vec_push(out, blk);
}

static void join_lines(const strvec_t *lines, size_t from, size_t to, sb_t *b) {
    for (size_t k = from; k < to; k++) {
        if (k > from) sb_putc(b, '\n');
        sb_append(b, lines->v[k]);
    }
}

static void take_block(void *ud, bool code, const char *lang, char *text) {
    push_block(ud, code ? "code" : "quote", code ? lang : NULL, text);
}

/* extractBlocks: fenced code and blockquotes in document order, split the way the message renderer draws them
 * (lexDocument): fences nested in list items count, an unclosed fence runs to the end, quotes take lazy lines */
void ui_md_extract_blocks(const char *text, ui_md_blocks_t *out) { tui_md_extract_blocks(text, take_block, out); }

/* extractLinks: the hyperlinks the renderer draws (its OSC 8 spans), http(s) only, deduplicated by href */
void ui_md_extract_links(const char *text, strvec_t *hrefs, strvec_t *labels) {
    if (!text || !strstr(text, ":")) return;
    tui_md_opts_t o;
    tui_md_opts_default(&o);
    o.hyperlinks = true;
    strvec_t rows = {0};
    tui_md_render(text, 4096, &o, &rows);
    for (size_t r = 0; r < rows.n; r++) {
        const char *p = rows.v[r];
        while ((p = strstr(p, "\x1b]8;;"))) {
            p += 5;
            const char *e = p;
            while (*e && *e != '\x07' && !(e[0] == '\x1b' && e[1] == '\\')) e++;
            if (!*e) break;
            char *href = xstrndup(p, (size_t)(e - p));
            p = *e == '\x07' ? e + 1 : e + 2;
            if (!*href) { /* a closing span */
                free(href);
                continue;
            }
            const char *close = strstr(p, TUI_LINK_CLOSE);
            char *raw = close ? xstrndup(p, (size_t)(close - p)) : xstrdup(p);
            char *plain = tui_strip_ansi(raw);
            /* the label flattened to one display row */
            sb_t lb = SB_INIT;
            bool sp = false;
            for (const char *c = plain; *c; c++) {
                if (isspace((unsigned char)*c)) sp = lb.len > 0;
                else {
                    if (sp) sb_putc(&lb, ' ');
                    sp = false;
                    sb_putc(&lb, *c);
                }
            }
            bool http = !strncasecmp(href, "http://", 7) || !strncasecmp(href, "https://", 8);
            if (http && !strvec_contains(hrefs, href)) {
                strvec_push(hrefs, href);
                strvec_push(labels, lb.len ? sb_cstr(&lb) : href);
            }
            sb_free(&lb);
            free(plain), free(raw), free(href);
            if (close) p = close + strlen(TUI_LINK_CLOSE);
        }
    }
    strvec_free(&rows);
}

/* extractEvalCode: the cells' code joined by blank lines; the first cell's language (js -> javascript) */
static char *eval_code(const json_t *args, const char **lang) {
    const json_t *cells = json_get(args, "cells");
    json_t *one = NULL;
    if (!json_is_arr(cells)) {
        if (!json_is_str(json_get(args, "code"))) return NULL;
        one = json_arr();
        json_push(one, json_clone(args));
        cells = one;
    }
    sb_t b = SB_INIT;
    bool resolved = false;
    *lang = "python";
    const json_t *c;
    json_arr_foreach(cells, i, c) {
        const char *code = json_get_str(c, "code");
        if (!code || !*code) continue;
        if (b.len) sb_append(&b, "\n\n");
        sb_append(&b, code);
        if (!resolved) {
            *lang = str_eq(json_get_str(c, "language"), "js") ? "javascript" : "python";
            resolved = true;
        }
    }
    json_free(one);
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

/* commandFromToolCall: a bash command or eval code; *kind "bash" / "eval", *lang its highlight language */
static char *tool_call_command(const json_t *tc, const char **kind, const char **lang) {
    const char *name = json_get_str(tc, "name");
    const json_t *args = json_get(tc, "arguments");
    if (str_eq(name, "bash") && json_is_str(json_get(args, "command"))) {
        *kind = "bash", *lang = "bash";
        return xstrdup(json_get_str(args, "command"));
    }
    if (str_eq(name, "eval")) {
        char *code = eval_code(args, lang);
        if (code) *kind = "eval";
        return code;
    }
    return NULL;
}

/* assistantText: concatenated text blocks of an assistant message, verbatim; NULL when blank */
static char *assistant_text(const json_t *m) {
    if (!str_eq(json_get_str(m, "role"), "assistant")) return NULL;
    sb_t b = SB_INIT;
    const json_t *c;
    json_arr_foreach(json_get_arr(m, "content"), i, c) if (str_eq(json_get_str(c, "type"), "text"))
        sb_append(&b, json_get_str(c, "text") ? json_get_str(c, "text") : "");
    if (blank(sb_cstr(&b))) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

char *ui_copy_last_code(const json_t *messages) {
    for (size_t i = json_len(messages); i-- > 0;) {
        char *t = assistant_text(json_at(messages, i));
        if (!t) continue;
        ui_md_blocks_t bl = {0};
        ui_md_extract_blocks(t, &bl);
        free(t);
        char *code = NULL;
        for (size_t k = bl.n; k-- > 0 && !code;)
            if (str_eq(bl.v[k].kind, "code")) code = xstrdup(bl.v[k].text);
        ui_md_blocks_free(&bl);
        if (code) return code;
    }
    return NULL;
}

char *ui_copy_last_command(const json_t *messages, const char **kind) {
    for (size_t i = json_len(messages); i-- > 0;) {
        const json_t *m = json_at(messages, i);
        if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
        const json_t *content = json_get_arr(m, "content");
        for (size_t k = json_len(content); k-- > 0;) {
            const json_t *c = json_at(content, k);
            if (!str_eq(json_get_str(c, "type"), "toolCall")) continue;
            const char *lang;
            char *code = tool_call_command(c, kind, &lang);
            if (code) return code;
        }
    }
    return NULL;
}

char *ui_copy_last_link(const json_t *messages) {
    for (size_t i = json_len(messages); i-- > 0;) {
        char *t = assistant_text(json_at(messages, i));
        if (!t) continue;
        strvec_t hrefs = {0}, labels = {0};
        ui_md_extract_links(t, &hrefs, &labels);
        free(t);
        char *href = hrefs.n ? xstrdup(hrefs.v[hrefs.n - 1]) : NULL;
        strvec_free(&hrefs), strvec_free(&labels);
        if (href) return href;
    }
    return NULL;
}

/* ---------- transcript entries (copy-selector.ts collectBlocks / targetCopy) ---------- */

void copy_blocks_free(copy_blocks_t *b) {
    for (size_t i = 0; i < b->n; i++) free(b->v[i].label), free(b->v[i].content), free(b->v[i].lang), free(b->v[i].href);
    vec_free(b);
}

static void add_block(copy_blocks_t *out, char *label, char *content, const char *kind, const char *lang, const char *href) {
    copy_block_t b = {label, content, lang && *lang ? xstrdup(lang) : NULL, href ? xstrdup(href) : NULL, kind};
    vec_push(out, b);
}

const char *copy_entry_role(const json_t *e) {
    if (str_eq(json_get_str(e, "type"), "custom_message")) return "custom";
    return json_get_str(json_get(e, "message"), "role");
}

const json_t *copy_entry_message(const json_t *e) {
    return str_eq(json_get_str(e, "type"), "custom_message") ? e : json_get(e, "message");
}

/* textContent with a separator between text blocks */
static char *text_join(const json_t *content, const char *sep) {
    if (json_is_str(content)) return xstrdup(json_sv(content));
    sb_t b = SB_INIT;
    bool first = true;
    const json_t *c;
    json_arr_foreach(content, i, c) {
        if (!str_eq(json_get_str(c, "type"), "text")) continue;
        if (!first) sb_append(&b, sep);
        sb_append(&b, json_get_str(c, "text") ? json_get_str(c, "text") : "");
        first = false;
    }
    return sb_detach(&b);
}

static char *trimmed(char *s) {
    char *t = str_trim(s);
    free(s);
    return t;
}

char *copy_prose(const json_t *m) {
    sb_t b = SB_INIT;
    const json_t *c;
    json_arr_foreach(json_get_arr(m, "content"), i, c) if (str_eq(json_get_str(c, "type"), "text") && json_get_str(c, "text"))
        sb_append(&b, json_get_str(c, "text"));
    return trimmed(sb_detach(&b));
}

/* titleTextFromSkillPrompt / userTurnDraft for a user-invoked skill prompt; NULL otherwise */
static char *skill_draft(const json_t *m) {
    if (!str_eq(json_get_str(m, "customType"), "skill-prompt") || !str_eq(json_get_str(m, "attribution"), "user")) return NULL;
    const json_t *d = json_get(m, "details");
    const char *chip = json_get_str(d, "__queueChipText"), *prompt = json_get_str(d, "prompt");
    char *t;
    if ((t = str_trim(chip ? chip : "")) && *t) return t;
    free(t);
    if ((t = str_trim(prompt ? prompt : "")) && *t) return t;
    free(t);
    char *name = str_trim(json_get_str(d, "name") ? json_get_str(d, "name") : "");
    char *args = str_trim(json_get_str(d, "args") ? json_get_str(d, "args") : "");
    char *r = *name && *args ? xasprintf("/skill:%s %s", name, args) : *name ? xasprintf("/skill:%s", name) : xstrdup(args);
    free(name), free(args);
    if (!*r) {
        free(r);
        return NULL;
    }
    return r;
}

static void push_markdown_blocks(copy_blocks_t *out, const char *text) {
    ui_md_blocks_t bl = {0};
    ui_md_extract_blocks(text, &bl);
    for (size_t i = 0; i < bl.n; i++) {
        if (str_eq(bl.v[i].kind, "code")) {
            const char *lang = bl.v[i].lang ? bl.v[i].lang : "";
            add_block(out, *lang ? xasprintf("%s code", lang) : xstrdup("code"), xstrdup(bl.v[i].text), "code", lang, NULL);
        } else add_block(out, xstrdup("quote"), xstrdup(bl.v[i].text), "quote", NULL, NULL);
    }
    ui_md_blocks_free(&bl);
    /* links follow the message's blocks; the preview shows the whole URL on one row */
    strvec_t hrefs = {0}, labels = {0};
    ui_md_extract_links(text, &hrefs, &labels);
    for (size_t i = 0; i < hrefs.n; i++) {
        char *label = str_eq(labels.v[i], hrefs.v[i]) ? xstrdup("link") : xasprintf("link%s%s", tui_sym("sep.dot"), labels.v[i]);
        add_block(out, label, xstrdup(hrefs.v[i]), NULL, NULL, hrefs.v[i]);
    }
    strvec_free(&hrefs), strvec_free(&labels);
}

void copy_blocks(const json_t *entries, const size_t *ents, size_t n, copy_blocks_t *out) {
    for (size_t k = 0; k < n; k++) {
        const json_t *e = json_at(entries, ents[k]);
        const json_t *m = copy_entry_message(e);
        const char *role = copy_entry_role(e);
        if (str_eq(role, "user")) {
            char *raw = text_join(json_get(m, "content"), "\n");
            push_markdown_blocks(out, raw);
            free(raw);
        } else if (str_eq(role, "assistant")) {
            char *vis = copy_prose(m);
            push_markdown_blocks(out, vis);
            free(vis);
            const json_t *c;
            json_arr_foreach(json_get_arr(m, "content"), i, c) {
                if (!str_eq(json_get_str(c, "type"), "toolCall")) continue;
                const char *kind = NULL, *lang = NULL;
                char *code = tool_call_command(c, &kind, &lang);
                if (code)
                    add_block(out, xstrdup(str_eq(kind, "bash") ? "bash command" : "eval code"), code, "command", lang, NULL);
            }
        } else if (str_eq(role, "toolResult")) {
            char *text = trimmed(text_join(json_get(m, "content"), "\n"));
            if (*text) add_block(out, xasprintf("%s result", json_get_str(m, "toolName") ? json_get_str(m, "toolName") : ""), text, NULL, NULL, NULL);
            else free(text);
        } else if (str_eq(role, "bashExecution") || str_eq(role, "pythonExecution")) {
            bool py = str_eq(role, "pythonExecution");
            const char *src = json_get_str(m, py ? "code" : "command"), *output = json_get_str(m, "output");
            add_block(out, xstrdup(py ? "eval code" : "command"), xstrdup(src ? src : ""), NULL, py ? "python" : "bash", NULL);
            if (!blank(output)) add_block(out, xstrdup("output"), xstrdup(output), NULL, NULL, NULL);
        }
    }
}

void copy_turn(const json_t *entries, const size_t *ents, size_t n, const copy_blocks_t *blocks, char **content, char **label) {
    const json_t *e = n ? json_at(entries, ents[0]) : NULL;
    const json_t *m = copy_entry_message(e);
    const char *role = copy_entry_role(e);
    *content = *label = NULL;
    if (str_eq(role, "user")) {
        *content = text_join(json_get(m, "content"), "\n");
        *label = xstrdup("user message");
    } else if (str_eq(role, "assistant")) {
        char *vis = copy_prose(m);
        if (*vis) *content = vis, *label = xstrdup("assistant message");
        else free(vis);
    } else if (str_eq(role, "toolResult")) {
        char *text = trimmed(text_join(json_get(m, "content"), "\n"));
        if (*text) *content = text, *label = xasprintf("%s result", json_get_str(m, "toolName") ? json_get_str(m, "toolName") : "");
        else free(text);
    } else if (str_eq(role, "bashExecution") || str_eq(role, "pythonExecution")) {
        bool py = str_eq(role, "pythonExecution");
        const char *src = json_get_str(m, py ? "code" : "command"), *output = json_get_str(m, "output");
        sb_t b = SB_INIT;
        if (!blank(src)) sb_append(&b, src);
        if (!blank(output)) {
            if (b.len) sb_putc(&b, '\n');
            sb_append(&b, output);
        }
        *content = sb_detach(&b);
        *label = xstrdup(py ? "eval execution" : "bash execution");
    } else if (str_eq(role, "compactionSummary") || str_eq(role, "branchSummary")) {
        *content = xstrdup(json_get_str(m, "summary") ? json_get_str(m, "summary") : "");
        *label = xstrdup("summary");
    } else if (str_eq(role, "custom") || str_eq(role, "hookMessage")) {
        char *draft = str_eq(role, "custom") ? skill_draft(m) : NULL;
        if (draft) *content = draft, *label = xstrdup("user message");
        else {
            char *text = text_join(json_get(m, "content"), "\n");
            if (!blank(text)) *content = text, *label = xstrdup("message");
            else free(text);
        }
    }
    if (*content) return;
    sb_t b = SB_INIT;
    for (size_t i = 0; i < blocks->n; i++) {
        if (i) sb_append(&b, "\n\n");
        sb_append(&b, blocks->v[i].content);
    }
    *content = sb_detach(&b);
    *label = xstrdup("turn content");
}

char *copy_search_text(const json_t *entries, const size_t *ents, size_t n) {
    copy_blocks_t blocks = {0};
    char *content, *label;
    copy_blocks(entries, ents, n, &blocks);
    copy_turn(entries, ents, n, &blocks, &content, &label);
    sb_t b = SB_INIT;
    sb_append(&b, content);
    for (size_t i = 0; i < blocks.n; i++) sb_appendf(&b, "\n%s", blocks.v[i].content);
    char *text = str_lower(sb_cstr(&b));
    sb_free(&b);
    copy_blocks_free(&blocks);
    free(content), free(label);
    return text;
}

/* ---------- the selector ---------- */

static void cache_free(copysel_t *c) {
    for (size_t i = 0; c->cache && i < c->targets.n; i++) copy_blocks_free(&c->cache[i]), free(c->texts[i]);
    free(c->cache);
    free(c->collected);
    free(c->texts);
    c->cache = NULL;
    c->collected = NULL;
    c->texts = NULL;
}

/* a target for each message of `entries`, tool results folded into the one before them */
static void turns(const json_t *entries, ui_tx_targets_t *out) {
    const json_t *e;
    json_arr_foreach(entries, i, e) {
        const char *role = copy_entry_role(e), *id = json_get_str(e, "id");
        if (!role || !id) continue;
        if (!strcmp(role, "toolResult") && out->n) {
            ui_tx_target_t *last = &out->v[out->n - 1];
            free(last->entry_id);
            last->entry_id = xstrdup(id);
            vec_push(&last->ents, i);
            continue;
        }
        ui_tx_target_t t = {.entry_id = xstrdup(id), .turn_id = xstrdup(id), .user = ui_tx_is_user_request(e)};
        vec_push(&t.ents, i);
        vec_push(out, t);
    }
}

static void load(copysel_t *c, json_t *entries) {
    if (c->main) tui_component_destroy(&c->main->base);
    cache_free(c);
    ui_tx_targets_free(&c->targets);
    memset(&c->targets, 0, sizeof c->targets);
    json_free(c->replayed);
    c->replayed = entries;
    c->main = NULL;
    json_free(c->items);
    c->items = NULL;
    if (tui_native_rendering()) {
        turns(entries, &c->targets);
    } else {
        c->main = tui_container_new();
        ui_tx_replay(c->u, c->main, entries, &c->targets);
    }
    /* targetsOf: an assistant message with neither prose nor tool calls (a cancelled reply, one with only thinking) has
     * nothing to copy, and a hidden message (context for the model) never showed, so neither is a target */
    size_t keep = 0;
    for (size_t i = 0; i < c->targets.n; i++) {
        ui_tx_target_t *t = &c->targets.v[i];
        const json_t *e = t->ents.n ? json_at(entries, t->ents.v[0]) : NULL, *m = e ? copy_entry_message(e) : NULL;
        const char *role = e ? copy_entry_role(e) : NULL;
        bool empty = str_eq(role, "custom") && !json_bool(json_get(m, "display"));
        if (str_eq(role, "assistant")) {
            bool prose = false, calls = false;
            const json_t *b;
            json_arr_foreach(json_get_arr(m, "content"), k, b) {
                const char *bt = json_get_str(b, "type");
                if (str_eq(bt, "toolCall")) calls = true;
                else if (str_eq(bt, "text")) {
                    for (const char *p = json_get_str(b, "text") ? json_get_str(b, "text") : ""; *p && !prose; p++)
                        prose = !isspace((unsigned char)*p);
                }
            }
            empty = !prose && !calls;
        }
        if (empty) {
            free(t->entry_id), free(t->turn_id);
            vec_free(&t->ents);
        } else c->targets.v[keep++] = *t;
    }
    c->targets.n = keep;
    c->cache = xcalloc(MAX(1, c->targets.n), sizeof *c->cache);
    c->collected = xcalloc(MAX(1, c->targets.n), sizeof *c->collected);
    c->texts = xcalloc(MAX(1, c->targets.n), sizeof *c->texts);
    free(c->visible);
    c->visible = NULL;
}

copy_blocks_t *copysel_blocks(copysel_t *c, size_t i) {
    if (!c->collected[i]) copy_blocks(c->replayed, c->targets.v[i].ents.v, c->targets.v[i].ents.n, &c->cache[i]);
    c->collected[i] = true;
    return &c->cache[i];
}

size_t copysel_shown(copysel_t *c, bool **out) {
    strvec_t words = {0};
    if (c->filtering) words = turn_filter_words(ui_input_value(&c->filter));
    bool *hit = xcalloc(MAX(1, c->targets.n), sizeof *hit);
    size_t n = 0;
    for (size_t i = 0; i < c->targets.n; i++) {
        if (c->visible && !c->visible[i]) continue;
        const ui_tx_target_t *t = &c->targets.v[i];
        if (words.n && !c->texts[i]) c->texts[i] = copy_search_text(c->replayed, t->ents.v, t->ents.n);
        hit[i] = !words.n || turn_filter_match(c->texts[i], &words);
        n += hit[i];
    }
    strvec_free(&words);
    *out = hit;
    return n;
}

bool copysel_on_turn(copysel_t *c) {
    if (!c->filtering || !c->targets.n) return c->targets.n > 0;
    bool *hit;
    copysel_shown(c, &hit);
    bool on = hit[c->selected];
    free(hit);
    return on;
}

void copysel_select(copysel_t *c, size_t turn) {
    c->selected = turn;
    free(c->typed_from);
    c->typed_from = NULL;
}

static ssize_t turn_at(const copysel_t *c, const char *id) {
    for (size_t i = 0; id && i < c->targets.n; i++)
        if (str_eq(c->targets.v[i].turn_id, id)) return (ssize_t)i;
    return -1;
}

void copysel_filter_open(copysel_t *c) {
    if (c->filtering || c->descended) return;
    ui_input_set(&c->filter, "");
    c->filtering = true;
    copysel_select(c, c->selected);
}

void copysel_filter_changed(copysel_t *c) {
    if (!c->typed_from && c->targets.n) c->typed_from = xstrdup(c->targets.v[c->selected].turn_id);
    if (!blank(ui_input_value(&c->filter))) copysel_load_all(c); /* a query searches the whole branch */
    ssize_t from = turn_at(c, c->typed_from);
    bool *hit;
    copysel_shown(c, &hit);
    c->selected = turn_filter_rest(hit, c->targets.n, from < 0 ? c->selected : (size_t)from);
    free(hit);
}

/* loadFullHistory: replay the whole branch, keeping the outline on the same turn */
void copysel_load_all(copysel_t *c) {
    if (!c->truncated) return;
    char *sel = c->targets.n ? xstrdup(c->targets.v[c->selected].turn_id) : NULL;
    load(c, json_clone(c->entries));
    c->truncated = false;
    ssize_t found = turn_at(c, sel);
    c->selected = found >= 0 ? (size_t)found : c->targets.n ? c->targets.n - 1 : 0;
    c->descended = false;
    c->block_sel = 0;
    free(sel);
}

static int term_rows(copysel_t *c) {
    int rows = c->u->tui ? tui_term(c->u->tui)->rows : 40;
    return rows > 0 ? rows : 40;
}

static char *plural_lines(size_t n) { return xasprintf("%zu line%s", n, n == 1 ? "" : "s"); }

/* #composeBlocks: the selected turn exploded into captioned block previews, the selected one outlined;
 * caption control spans are recorded per composed line (offset by `line_off`) for clicks */
static void compose_blocks(copysel_t *c, const copy_blocks_t *blocks, int col_w, int line_off, ui_tx_composed_t *out) {
    int inner = MAX(10, col_w - 4);
    memset(out, 0, sizeof *out);
    out->sel_start = out->sel_end = -1;
    const char *dot = tui_sym("sep.dot");
    for (size_t i = 0; i < blocks->n; i++) {
        const copy_block_t *b = &blocks->v[i];
        bool sel = i == c->block_sel;
        /* preview rows: the first 12 lines, highlighted, width-cut, then "… +N more lines" */
        strvec_t raw = {0}, rows = {0};
        const char *p = b->content;
        for (;;) {
            const char *nl = strchr(p, '\n');
            strvec_push_own(&raw, nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p));
            if (!nl) break;
            p = nl + 1;
        }
        size_t shown = MIN(raw.n, (size_t)BLOCK_PREVIEW_LINES);
        strvec_t styled = {0};
        if (b->lang) {
            sb_t src = SB_INIT;
            join_lines(&raw, 0, shown, &src);
            tui_highlight_code(sb_cstr(&src), b->lang, NULL, &styled);
            sb_free(&src);
        } else
            for (size_t k = 0; k < shown; k++) strvec_push(&styled, raw.v[k]);
        for (size_t k = 0; k < styled.n; k++) {
            char *rt = tui_replace_tabs(styled.v[k]);
            strvec_push_own(&rows, tui_truncate_to_width(rt, inner, NULL));
            free(rt);
        }
        if (raw.n > shown) {
            char *m = xasprintf("\xe2\x80\xa6 +%zu more lines", raw.n - shown);
            strvec_push_own(&rows, S(TUI_TC_DIM, m));
            free(m);
        }
        /* caption: two-space gutter, summary, then the controls, each preceded by two spaces */
        char *copy_t = xasprintf("%s copy", tui_sym("cmd.copy"));
        char *open_t = b->href ? xasprintf("%s open", tui_sym("cmd.share")) : NULL;
        int controls_w = tui_visible_width(copy_t) + 2 + (open_t ? tui_visible_width(open_t) + 2 : 0);
        char *lc = plural_lines(raw.n);
        char *sum_raw = xasprintf("%zu/%zu%s%s%s%s", i + 1, blocks->n, dot, b->label, dot, lc);
        char *summary = tui_truncate_to_width(sum_raw, MAX(4, inner - controls_w), NULL);
        char *cap = S(sel ? OUTLINE_TC : TUI_TC_DIM, summary);
        int cursor = 2 + tui_visible_width(summary);
        sb_t caption = SB_INIT;
        sb_append(&caption, cap);
        const char *ctl[2] = {copy_t, open_t};
        for (int k = 0; k < 2; k++) {
            if (!ctl[k]) continue;
            cursor += 2;
            copy_region_t rg = {k == 1, i, cursor, cursor + tui_visible_width(ctl[k])};
            vec_push(&c->regions, rg);
            vec_push(&c->region_lines, line_off + (int)out->lines.n + 1);
            char *a = S(TUI_TC_ACCENT, ctl[k]);
            sb_appendf(&caption, "  %s", a);
            free(a);
            cursor += tui_visible_width(ctl[k]);
        }
        strvec_push(&out->lines, "");
        char *line = xasprintf("  %s", sb_cstr(&caption));
        if (sel) {
            out->sel_start = (int)out->lines.n;
            strvec_push_own(&out->lines, line);
            ui_tx_outline_rows(&rows, 0, rows.n, inner, OUTLINE_TC, NULL, &out->lines);
            out->sel_end = (int)out->lines.n;
        } else {
            strvec_push_own(&out->lines, line);
            for (size_t k = 0; k < rows.n; k++) strvec_push_own(&out->lines, *rows.v[k] ? xasprintf("  %s", rows.v[k]) : xstrdup(""));
        }
        sb_free(&caption);
        free(copy_t), free(open_t), free(lc), free(sum_raw), free(summary), free(cap);
        strvec_free(&raw), strvec_free(&rows), strvec_free(&styled);
    }
    strvec_push(&out->lines, "");
}

static char *header_line(void) {
    char *b = tui_bold("Copy"), *d = S(TUI_TC_DIM, "pick what to put on the clipboard");
    /* copy.ts: a literal `⧉ Copy · …` heading in every symbol preset (omp 19.2) */
    char *r = xasprintf("\xe2\xa7\x89 %s \xc2\xb7 %s", b, d);
    free(b), free(d);
    return r;
}

/* what a Tern terminal did without: the turns replayed as blocks */
static void drawn_as_cells(copysel_t *c) {
    char *at = c->targets.n ? xstrdup(c->targets.v[c->selected].turn_id) : NULL;
    load(c, json_clone(c->replayed));
    ssize_t found = turn_at(c, at);
    c->selected = found >= 0 ? (size_t)found : c->targets.n ? c->targets.n - 1 : 0;
    c->descended = false;
    free(at);
}

/* the rows and targets of the turns the filter shows, moved out of `rows`; the outlined one, or -1 */
static ssize_t only_shown(const copysel_t *c, const bool *hit, ui_tx_rows_t *rows, ui_tx_targets_t *targets) {
    ui_tx_rows_t out = {0};
    ssize_t sel = -1;
    for (size_t i = 0; i < c->targets.n; i++) {
        if (!hit[i]) continue;
        const ui_tx_target_t *t = &c->targets.v[i];
        ui_tx_target_t shown = {.user = t->user, .start = out.n};
        for (size_t k = t->start; k < t->end && k < rows->n; k++) {
            vec_push(&out, rows->v[k]);
            memset(&rows->v[k], 0, sizeof rows->v[k]);
        }
        shown.end = out.n;
        if (i == c->selected) sel = (ssize_t)targets->n;
        vec_push(targets, shown);
    }
    ui_tx_rows_free(rows);
    *rows = out;
    return sel;
}

static void copysel_render(tui_component_t *cp, int width, strvec_t *out) {
    copysel_t *c = (copysel_t *)cp;
    if (!c->main) drawn_as_cells(c);
    int content_w = MAX(1, width - 1);
    int child_w = MAX(10, content_w - 4);
    ui_tx_rows_t rows = {0};
    ui_tx_render_children(c->u, c->expanded, c->main, 0, c->main->children.n, child_w, &rows);
    /* prepareOutline: a selection that shows nothing moves to the nearest item that does */
    free(c->visible);
    c->visible = xcalloc(MAX(1, c->targets.n), sizeof *c->visible);
    for (size_t i = 0; i < c->targets.n; i++) c->visible[i] = ui_tx_target_visible(&rows, 0, &c->targets.v[i]);
    if (c->targets.n && !c->visible[c->selected]) {
        ssize_t pick = -1;
        for (ssize_t i = (ssize_t)c->selected - 1; i >= 0 && pick < 0; i--)
            if (c->visible[i]) pick = i;
        for (size_t i = c->selected + 1; i < c->targets.n && pick < 0; i++)
            if (c->visible[i]) pick = (ssize_t)i;
        if (pick >= 0) {
            c->selected = (size_t)pick;
            c->descended = false;
            c->block_sel = 0;
        }
    }
    ui_tx_targets_t filtered = {0};
    const ui_tx_targets_t *targets = &c->targets;
    ssize_t sel = c->targets.n ? (ssize_t)c->selected : -1;
    if (c->filtering) {
        bool *hit;
        copysel_shown(c, &hit);
        sel = only_shown(c, hit, &rows, &filtered);
        targets = &filtered;
        free(hit);
    }
    const ui_tx_target_t *t = sel >= 0 ? &targets->v[sel] : NULL;
    copy_blocks_t *blocks = t ? copysel_blocks(c, c->selected) : NULL;
    size_t nblocks = blocks ? blocks->n : 0;
    bool field = c->filtering && !c->descended;
    c->regions.n = c->region_lines.n = 0;
    ui_tx_composed_t comp;
    if (c->descended && t) {
        /* the turn's rendered region is replaced by its block stack */
        ui_tx_composed_t before, stack, after;
        ui_tx_compose(&rows, 0, 0, t->start, NULL, -1, content_w, NULL, OUTLINE_TC, NULL, &before);
        compose_blocks(c, blocks, content_w, (int)before.lines.n, &stack);
        ui_tx_compose(&rows, 0, t->end, rows.n, NULL, -1, content_w, NULL, OUTLINE_TC, NULL, &after);
        comp = before;
        comp.sel_start = stack.sel_start >= 0 ? (int)before.lines.n + stack.sel_start : -1;
        comp.sel_end = stack.sel_end >= 0 ? (int)before.lines.n + stack.sel_end : -1;
        for (size_t i = 0; i < stack.lines.n; i++) strvec_push(&comp.lines, stack.lines.v[i]);
        for (size_t i = 0; i < after.lines.n; i++) strvec_push(&comp.lines, after.lines.v[i]);
        strvec_free(&stack.lines), strvec_free(&after.lines);
    } else {
        char *caption = NULL;
        if (nblocks) {
            char *kt = tui_key_hint("tab");
            caption = xasprintf("%zu block%s %s", nblocks, nblocks == 1 ? "" : "s", kt);
            free(kt);
        }
        ui_tx_compose(&rows, 0, 0, rows.n, targets->v, sel, content_w, NULL, OUTLINE_TC, caption, &comp);
        free(caption);
        if (c->filtering && !targets->n) {
            char *typed = str_trim(ui_input_value(&c->filter)), *none = xasprintf("  No turns match \"%s\"", typed);
            strvec_push_own(&comp.lines, S(TUI_TC_MUTED, none));
            free(none), free(typed);
        }
    }
    ui_tx_rows_free(&rows);

    /* copy.ts hints: fixed keycaps in every symbol preset (omp 19.2); the expand key follows the preset */
    char *hint;
    if (c->descended && blocks) {
        const copy_block_t *b = c->block_sel < blocks->n ? &blocks->v[c->block_sel] : NULL;
        hint = xasprintf("%zu/%zu  \xe2\x86\x91/\xe2\x86\x93 block  \xe2\x86\x90/\xe2\x8e\x8b back  \xe2\x8f\x8e copy%s  click "
                         "\xe2\xa7\x89/\xe2\x86\x97",
                         c->block_sel + 1, blocks->n, b && b->href ? "  o open" : "");
    } else {
        char *pos = targets->n ? xasprintf("%zd/%zu  ", sel + 1, targets->n) : xstrdup(field ? "no matches  " : "");
        char *kt = tui_key_hint("tab"), *kx = ui_editor_key("app.tools.expand");
        if (!*kx) free(kx), kx = tui_key_hint("ctrl+o");
        sb_t h = SB_INIT;
        sb_appendf(&h, "%s\xe2\x86\x91/\xe2\x86\x93 step  \xe2\x86\x90/\xe2\x86\x92 user turns  ", pos);
        if (nblocks) sb_appendf(&h, "%s blocks  ", kt);
        sb_appendf(&h, "%s\xe2\x8f\x8e copy  ", field ? "" : "f filter  ");
        if (field) sb_append(&h, "\xe2\x8e\x8b show all");
        else sb_appendf(&h, "%s%s expand  \xe2\x8e\x8b close", c->truncated ? "a earlier turns  " : "", kx);
        hint = sb_detach(&h);
        free(pos), free(kt), free(kx);
    }
    char *footer = S(TUI_TC_DIM, hint);
    if (field) {
        char *prompt = S(TUI_TC_ACCENT, "filter:"), *lead = xasprintf("%s ", prompt), *status = footer;
        int field_w = tui_visible_width("filter: ") + tui_visible_width(ui_input_value(&c->filter)) + 1;
        char *in = ui_input_render(&c->filter, lead, field_w, c->base.focused);
        footer = xasprintf("%s  %s", in, status);
        free(prompt), free(lead), free(status), free(in);
    }
    char *anchor = NULL;
    if (t && comp.sel_start >= 0)
        anchor = c->descended ? xasprintf("copy:%s:block:%zu", c->targets.v[c->selected].turn_id, c->block_sel)
                              : xasprintf("copy:%s", c->targets.v[c->selected].turn_id);
    char *hdr = header_line();
    ui_tx_frame(&c->view, width, term_rows(c), hdr, footer, &comp.lines, anchor, comp.sel_start, comp.sel_end, out);
    c->body_top = 3;
    c->body_rows = ui_tx_body_height(term_rows(c));
    c->body_total = (int)comp.lines.n;
    ui_tx_targets_free(&filtered);
    free(hdr), free(anchor), free(footer), free(hint);
    strvec_free(&comp.lines);
}

/* ---------- input ---------- */

static void finish_pick(copysel_t *c, const char *content, const char *label) {
    if (c->done) return;
    c->done = true;
    if (c->cb.on_pick) c->cb.on_pick(c->cb.ud, content, label);
}

static void finish_open(copysel_t *c, const char *href, const char *label) {
    if (c->done || !c->cb.on_open) return;
    c->done = true;
    c->cb.on_open(c->cb.ud, href, label);
}

void copysel_pick_part(copysel_t *c, ssize_t block) {
    if (!copysel_on_turn(c)) return;
    const ui_tx_target_t *t = &c->targets.v[c->selected];
    copy_blocks_t *blocks = copysel_blocks(c, c->selected);
    if (block >= 0) {
        if ((size_t)block < blocks->n) finish_pick(c, blocks->v[block].content, blocks->v[block].label);
        return;
    }
    char *content, *label;
    copy_turn(c->replayed, t->ents.v, t->ents.n, blocks, &content, &label);
    finish_pick(c, content, label);
    free(content), free(label);
}

void copysel_pick(copysel_t *c) { copysel_pick_part(c, c->descended ? (ssize_t)c->block_sel : -1); }

void copysel_open_link(copysel_t *c) {
    if (!c->descended || !c->targets.n) return;
    copy_blocks_t *blocks = copysel_blocks(c, c->selected);
    if (c->block_sel < blocks->n && blocks->v[c->block_sel].href)
        finish_open(c, blocks->v[c->block_sel].href, blocks->v[c->block_sel].label);
}

void copysel_descend(copysel_t *c) {
    if (c->descended || !copysel_on_turn(c) || !copysel_blocks(c, c->selected)->n) return;
    c->descended = true;
    c->block_sel = 0;
}

void copysel_ascend(copysel_t *c) {
    c->descended = false;
    c->block_sel = 0;
}

void copysel_escape(copysel_t *c) {
    if (c->descended) {
        copysel_ascend(c);
        return;
    }
    if (c->filtering) {
        c->filtering = false;
        return;
    }
    c->done = true;
    if (c->cb.on_cancel) c->cb.on_cancel(c->cb.ud);
}

/* the nearest turn that shows; above the replayed tail, the earlier history loads first */
static void step(copysel_t *c, int delta, bool users) {
    bool *hit;
    copysel_shown(c, &hit);
    ssize_t n = (ssize_t)c->targets.n, i = (ssize_t)c->selected + delta;
    while (i >= 0 && i < n && !(hit[i] && (!users || c->targets.v[i].user))) i += delta;
    free(hit);
    copysel_select(c, i >= 0 && i < n ? (size_t)i : c->selected);
    if (i < 0 && c->truncated) {
        copysel_load_all(c);
        step(c, delta, users);
    }
}

static void move(copysel_t *c, int delta) {
    if (c->descended) {
        copy_blocks_t *blocks = copysel_blocks(c, c->selected);
        ssize_t next = (ssize_t)c->block_sel + delta;
        if (next >= 0 && (size_t)next < blocks->n) c->block_sel = (size_t)next;
        return;
    }
    step(c, delta, false);
}

/* handleTurnFilterKey: the field takes every key; in a text terminal the scroll keys it has no use for scroll the view */
static void filter_key(copysel_t *c, const tui_key_t *k) {
    if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "escape")) c->filtering = false;
    else if (tui_kb(k, "app.tools.expand")) c->expanded = !c->expanded;
    else if (tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "ctrl+j")) copysel_pick(c);
    else if (tui_kb(k, "tui.select.up")) step(c, -1, false);
    else if (tui_kb(k, "tui.select.down")) step(c, 1, false);
    else if (tui_key_matches(k, "left")) step(c, -1, true);
    else if (tui_key_matches(k, "right")) step(c, 1, true);
    else if (tui_key_matches(k, "backspace") && !*ui_input_value(&c->filter)) c->filtering = false;
    else {
        char *before = xstrdup(ui_input_value(&c->filter));
        if (!sheet_line_key(&c->filter, k)) ui_tx_scroll_key(&c->view, term_rows(c), k);
        else if (strcmp(before, ui_input_value(&c->filter)) != 0) copysel_filter_changed(c);
        free(before);
    }
}

static void click(copysel_t *c, int row, int col) {
    if (!c->descended) return;
    int local = row - c->body_top;
    if (local < 0 || local >= c->body_rows) return;
    int line = c->view.offset + local;
    if (line >= c->body_total) return;
    for (size_t i = 0; i < c->regions.n; i++) {
        const copy_region_t *rg = &c->regions.v[i];
        if (c->region_lines.v[i] != line || col < rg->start || col >= rg->end) continue;
        copy_blocks_t *blocks = copysel_blocks(c, c->selected);
        if (rg->block >= blocks->n) return;
        c->block_sel = rg->block;
        if (rg->open) finish_open(c, blocks->v[rg->block].href, blocks->v[rg->block].label);
        else finish_pick(c, blocks->v[rg->block].content, blocks->v[rg->block].label);
        return;
    }
}

static bool copysel_key(tui_component_t *cp, const tui_key_t *k) {
    copysel_t *c = (copysel_t *)cp;
    if (c->done) return true;
    const char *txt = tui_key_text(k);
    if (k->kind == TUI_KEY_MOUSE) {
        int row, col;
        if (ui_tx_mouse(&c->view, k, &row, &col)) click(c, row, col);
    } else if (tui_key_matches(k, "tab") && !tui_kb(k, "tui.select.cancel") && !tui_kb(k, "app.tools.expand")) {
        if (c->descended) copysel_ascend(c);
        else copysel_descend(c);
    } else if (c->filtering && !c->descended) {
        filter_key(c, k);
        if (c->done) return true;
    } else if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "escape")) {
        copysel_escape(c);
        if (c->done) return true;
    } else if (tui_kb(k, "app.tools.expand")) c->expanded = !c->expanded;
    else if (tui_kb(k, "tui.select.up")) move(c, -1);
    else if (tui_kb(k, "tui.select.down")) move(c, 1);
    else if (tui_key_matches(k, "right")) {
        if (!c->descended) step(c, 1, true);
    } else if (tui_key_matches(k, "left")) {
        if (c->descended) copysel_ascend(c);
        else step(c, -1, true);
    } else if (str_eq(txt, "f")) copysel_filter_open(c);
    else if ((str_eq(txt, "a") || str_eq(txt, "A")) && !c->descended) copysel_load_all(c);
    else if (str_eq(txt, "o") || str_eq(txt, "O")) {
        copysel_open_link(c);
        return true;
    } else if (tui_key_matches(k, "enter") || tui_key_matches(k, "ctrl+j")) {
        copysel_pick(c);
        return true;
    } else ui_tx_scroll_key(&c->view, term_rows(c), k);
    tui_component_request_render(cp);
    return true;
}

static void copysel_destroy(tui_component_t *cp) {
    copysel_t *c = (copysel_t *)cp;
    if (c->main) tui_component_destroy(&c->main->base);
    cache_free(c);
    ui_tx_targets_free(&c->targets);
    free(c->visible);
    vec_free(&c->regions);
    vec_free(&c->region_lines);
    ui_tx_view_free(&c->view);
    ui_input_free(&c->filter);
    free(c->typed_from);
    json_free(c->entries);
    json_free(c->replayed);
    json_free(c->items);
    free(c);
}

static const tui_component_vt COPYSEL_VT = {"copy-selector", copysel_render, copysel_key, NULL, copysel_destroy};

tui_component_t *ui_copy_selector_new(ui_t *u, const ui_copy_cb_t *cb) {
    json_t *entries = ui_tx_branch_entries(u);
    if (!entries) return NULL;
    copysel_t *c = xcalloc(1, sizeof *c);
    tui_component_init(&c->base, &COPYSEL_VT);
    c->base.wants_mouse = true;
    c->base.describe = copysel_describe;
    c->u = u;
    if (cb) c->cb = *cb;
    c->entries = entries;
    json_t *tail = ui_tx_recent_entries(entries);
    c->truncated = json_len(tail) < json_len(entries);
    load(c, tail);
    if (!c->targets.n) {
        copysel_destroy(&c->base);
        return NULL;
    }
    c->selected = c->targets.n - 1;
    return &c->base;
}
