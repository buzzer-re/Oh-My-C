/* assistant.c - the assistant's turn (port of ui/transcript/messages/assistant-message.tsx and ui/styles/messages/
 * assistant.ts): a `col` of the reply's blocks in order, keyed by content index, so streamed text reaches a Tern terminal as
 * appends to the same node.
 *
 * - Text is `md`; the block being written carries `stream`. A Tern terminal draws math, diagrams, callouts and svg fences
 *   itself and types the text out; a text terminal reveals it at omc's own pace (below).
 * - Thinking: a collapsible `section`, live with a spinner, a clock and tok/s, then "Thought for 12s", folded natively unless
 *   expandThinkingBlocks. Natively a run of thinking items shares one section, and hidden thinking shows its live
 *   head only; a text terminal draws each item as italic Markdown, except neighbours that hold only bold headlines (OpenAI
 *   reasoning summaries): those run together as one paragraph, the current one bold while the thought is live. Hidden
 *   thinking is a pulsing row there.
 * - Then the images its grouped reads showed, the turn-ending error (or the abort label, or the note of a recovered retry),
 *   the connection line, the markers and the turn's usage line.
 *
 * Not in omc, so not here: reactions, charts of tables, html embeds, extension renderers, served-model markers, names in
 * place of masked secrets and `$$IMG1$$` references (provider-text.ts). */
#include "ui/messages/messages.h"

#include "coding/reqtrace.h"
#include "config/settings.h"
#include "img/imgpipe.h"
#include "tui/mdstream.h"
#include "tui/termcaps.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <math.h>

#define ERROR_PREVIEW_ROWS 8 /* wrapped rows an error keeps while collapsed */
#define HEADLINE_DOTS 3      /* most idle dots after a live thought's last headline */
/* ms between headlines until a thought has shown its own, and the bounds of one measured gap */
#define HEADLINE_GAP_MS 2200
#define HEADLINE_GAP_MIN_MS 900
#define HEADLINE_GAP_MAX_MS 6000

static bool hides_thinking(void) { return g_ui && g_ui->hide_thinking; }

/* ---------- smooth streaming (streaming-reveal.ts): text appears at max(3, backlog/8) units per 33ms frame ---------- */


static size_t cp_count(const char *s) {
    size_t n = 0;
    for (; s && *s; s++)
        if (((unsigned char)*s & 0xc0) != 0x80) n++;
    return n;
}

static char *cp_slice(const char *s, size_t units) {
    size_t i = 0, n = 0;
    while (s[i]) {
        if (((unsigned char)s[i] & 0xc0) != 0x80) {
            if (n == units) break;
            n++;
        }
        i++;
    }
    return xstrndup(s, i);
}

static bool msg_has_tools(const json_t *msg) {
    const json_t *b;
    json_arr_foreach(json_get(msg, "content"), i, b) if (str_eq(json_get_str(b, "type"), "toolCall")) return true;
    return false;
}

/* a terminal that draws the UI itself gets the text as it arrives: pacing it here, too, is wasted work */
static bool smooth_streaming(void) { return settings_bool("display.smoothStreaming", true) && !tui_native_rendering(); }

static size_t visible_units(const json_t *msg, bool hide) {
    size_t total = 0;
    const json_t *b;
    json_arr_foreach(json_get(msg, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "text")) total += cp_count(json_get_str(b, "text"));
        else if (str_eq(t, "thinking") && !hide) {
            char *d = msg_thinking(json_get_str(b, "thinking"));
            total += cp_count(d);
            free(d);
        }
    }
    return total;
}

void msg_reveal_stop(msgview_t *v) {
    if (v->reveal_timer && g_ui && g_ui->tui) tui_remove_timer(g_ui->tui, v->reveal_timer);
    v->reveal_timer = 0;
}

static void reveal_tick(void *ud) {
    msgview_t *v = ud;
    size_t total = visible_units(v->msg, g_ui && g_ui->hide_thinking);
    if (v->revealed < total) {
        size_t backlog = total - v->revealed, step = MAX((size_t)3, (backlog + 7) / 8);
        v->revealed = MIN(total, v->revealed + step);
        v->dirty = true;
        if (g_ui) tui_request_render(g_ui->tui);
    }
    if (v->revealed >= total) msg_reveal_stop(v);
}

void ui_assistant_streamed(ui_t *u, msgview_t *v) {
    msg_track_thoughts(v);
    if (!smooth_streaming() || msg_has_tools(v->msg)) {
        v->revealed = (size_t)-1;
        msg_reveal_stop(v);
        return;
    }
    size_t total = visible_units(v->msg, u->hide_thinking);
    if (v->revealed > total) v->revealed = total;
    if (v->revealed < total && !v->reveal_timer) v->reveal_timer = tui_add_timer(u->tui, 33, true, reveal_tick, v);
}

/* buildDisplayMessage: the visible blocks cut at the reveal position; NULL when everything shows */
static json_t *revealed_content(const msgview_t *v) {
    if (!v->streaming || v->revealed == (size_t)-1) return NULL;
    json_t *shown = json_clone(json_get(v->msg, "content")), *b;
    size_t remaining = v->revealed;
    json_arr_foreach(shown, i, b) {
        const char *t = json_get_str(b, "type");
        const char *key = str_eq(t, "text") ? "text" : str_eq(t, "thinking") && !hides_thinking() ? "thinking" : NULL;
        if (!key) continue;
        char *src = !strcmp(key, "text") ? xstrdup(json_get_str(b, "text") ? json_get_str(b, "text") : "")
                                         : msg_thinking(json_get_str(b, "thinking"));
        if (!src) continue;
        size_t units = cp_count(src);
        char *cut = remaining >= units ? xstrdup(src) : cp_slice(src, remaining);
        remaining = remaining > units ? remaining - units : 0;
        json_set_str(b, key, cut);
        if (!strcmp(key, "thinking")) {
            json_set_bool(b, "displayFormatted", true);
            /* the whole block decides whether it is headlines, not the prefix that shows */
            strvec_t titles = {0};
            bool open;
            if (!msg_headlines(src, &titles, &open)) json_set_bool(b, "prose", true);
            strvec_free(&titles);
        }
        free(cut);
        free(src);
    }
    return shown;
}

/* ---------- its blocks ---------- */

/* the text of a content block as it shows (owned); NULL: nothing */
static char *block_text(const json_t *b) {
    const char *t = json_get_str(b, "type");
    if (str_eq(t, "text")) return msg_visible(json_get_str(b, "text")) ? msg_trim(json_get_str(b, "text")) : NULL;
    if (!str_eq(t, "thinking") || hides_thinking()) return NULL;
    const char *raw = json_get_str(b, "thinking");
    char *d = json_get_bool(b, "displayFormatted", false) ? msg_trim(raw) : msg_thinking(raw);
    if (d && !*d) free(d), d = NULL;
    return d;
}

static bool shows(const json_t *b) {
    if (str_eq(json_get_str(b, "type"), "image")) return true;
    char *text = block_text(b);
    free(text);
    return text != NULL;
}

/* a streaming block's source as a Tern terminal gets it: it lays out every row, so the table row being written is held and an
 * open link or math span closed */
static void set_streaming(tui_node_t *md, const char *raw) {
    size_t held = tui_md_hold_table_row(raw, strlen(raw)), n;
    char *cut = xstrndup(raw, held), *source = msg_trim(cut), *closed = tui_md_speculative(source, strlen(source), &n);
    tui_node_set(md, "text", msg_str(closed ? closed : source));
    tui_node_set_bool(md, "prepared", true); /* a second hold would take the finished row for a partial one */
    free(closed), free(source), free(cut);
}

static void add_text(tui_node_t *col, const json_t *b, size_t index, bool stream) {
    char key[24], *text = block_text(b);
    if (!text) return;
    snprintf(key, sizeof key, "t%zu", index);
    tui_node_t *md = msg_node(col, "md", key, NULL);
    if (stream && tui_native_rendering()) {
        set_streaming(md, json_get_str(b, "text"));
    } else {
        if (stream) tui_md_hold_pending_bullet(text); /* omp d9382eb30a */
        else if (tui_native_rendering()) text = msg_resolve_links(text, g_ui && g_ui->app ? ui_view_app(g_ui)->cwd : NULL);
        tui_node_set(md, "text", msg_str(text));
    }
    if (stream) tui_node_set_bool(md, "stream", true);
    free(text);
}

/* the live row: a starburst, the clock and the speed */
static tui_node_t *live_head(tui_node_t *parent, const char *key, const msgview_t *v, int64_t start) {
    tui_node_t *row = msg_node(parent, "row", key, NULL);
    tui_node_set_str(row, "gap", "sm");
    double tokens = msg_thinking_tokens(v->msg);
    if (tokens > 0) {
        char *n = fmt_number(tokens, -1), *title = xasprintf("%s tokens", n);
        tui_node_set_str(row, "title", title);
        free(title), free(n);
    }
    tui_node_set_str(msg_node(row, "spinner", NULL, "omp.thinking.spin"), "style", "starburst");
    msg_spans(row, NULL, NULL, msg_span(NULL, "Thinking\xe2\x80\xa6", "muted"));
    tui_node_t *clock = msg_node(row, "elapsed", NULL, NULL);
    tui_node_set_int(clock, "age", start ? MAX(0, mono_ms() - start) : 0);
    tui_node_set_str(clock, "format", "short");
    double rate = v->live ? floor(v->live->rate * 10 + 0.5) / 10 : 0;
    if (rate >= 0.05) {
        tui_node_t *speed = msg_node(row, "rate", NULL, NULL);
        tui_node_set(speed, "value", json_num(rate));
        tui_node_set_str(speed, "unit", "tok/s");
    }
    return row;
}

/* consecutive thinking items: one section, keyed by the first */
typedef struct {
    int first, last;
    sb_t text;
    int64_t start;       /* 0: not seen streaming */
    double took, tokens; /* took < 0: unknown */
    bool headlines, open; /* every item holds only headlines (text terminal); the last title is being typed */
    strvec_t titles;
} thinking_run_t;

/* How many idle dots follow a live run's last headline; none while it is typed. They start a third of the mean gap after the
 * title and are all there as the next title comes due, then cycle. */
static int headline_dots(msgview_t *v, const thinking_run_t *run) {
    if (!tui_motion_effects_enabled() || !tui_spinner_animated()) return run->open ? 0 : HEADLINE_DOTS;
    if (!v->live) v->live = xcalloc(1, sizeof *v->live);
    int64_t now = mono_ms();
    size_t done = run->titles.n - (run->open && run->titles.n);
    msg_pace_t *p = &v->live->pace;
    if (!p->gap || p->first != run->first) *p = (msg_pace_t){.first = run->first, .titles = done, .since = now, .gap = HEADLINE_GAP_MS};
    p->on = true;
    if (done != p->titles) {
        if (p->titles > 0 && done > p->titles) {
            double gap = (double)(now - p->since) / (double)(done - p->titles);
            p->gap = (p->gap + MIN(HEADLINE_GAP_MAX_MS, MAX(HEADLINE_GAP_MIN_MS, gap))) / 2;
        }
        p->titles = done;
        p->since = now;
    }
    if (run->open) return 0;
    int beat = (int)((double)(now - p->since) * HEADLINE_DOTS / p->gap);
    return beat <= 0 ? 0 : (beat - 1) % HEADLINE_DOTS + 1;
}

/* Headlines as one paragraph: `A... B... C...` once the thought is over, `A... B... **C**` while it is live. */
static void headline_text(msgview_t *v, thinking_run_t *run, bool live) {
    sb_t *b = &run->text;
    size_t plain = run->titles.n - (live && run->titles.n);
    sb_free(b);
    for (size_t i = 0; i < plain; i++) {
        const char *t = run->titles.v[i];
        if (i) sb_putc(b, ' ');
        else { /* without its `**`, a first title like `1. Reading files` would open a list, heading, quote or HTML block */
            size_t d = strspn(t, "0123456789");
            sb_appendn(b, t, d);
            if (t[d] && strchr("#<>+-.)", t[d])) sb_putc(b, '\\');
            t += d;
        }
        sb_append(b, t);
        sb_append(b, "...");
    }
    if (!live || !run->titles.n) return;
    int dots = headline_dots(v, run);
    /* dots not shown yet keep their cells, so the last word never wraps back and forth as they cycle */
    sb_appendf(b, "%s**%s%.*s**", plain ? " " : "", vec_last(&run->titles), dots, "...");
    for (int i = dots; i < HEADLINE_DOTS; i++) sb_append(b, "\xc2\xa0");
}

static bool on_reply(tui_node_t *n, const tui_event_t *ev, void *ud);

static void end_run(tui_node_t *col, msgview_t *v, thinking_run_t *run, int live, bool stream, bool space_after) {
    if (run->first < 0) return;
    char key[24];
    snprintf(key, sizeof key, "k%d", run->first);
    bool now = run->last == live;
    if (run->headlines) {
        headline_text(v, run, now);
        strvec_free(&run->titles);
        if (!run->text.len) { /* a headline that has typed nothing past its opening `**` */
            run->first = -1;
            return;
        }
    }
    tui_node_t *section = msg_node(col, "section", key, now ? "omp.thinking.live" : "omp.thinking");
    if (space_after) {
        json_t *term = json_obj();
        json_set_bool(term, "spaceAfter", true);
        tui_node_set(section, "term", term);
    }
    if (tui_native_rendering()) {
        const msg_thought_t *t = msg_thought(v, run->first);
        bool folded = t && t->fold ? t->fold < 0 : !now && !settings_bool("expandThinkingBlocks", false);
        tui_node_set_bool(section, "collapsible", true);
        tui_node_set_bool(section, "collapsed", folded);
        if (now) {
            live_head(section, NULL, v, run->start);
        } else {
            char *label = NULL;
            if (run->took >= 0) {
                char *took = run->took < 60000 ? xasprintf("%ds", (int)MAX(1, floor(run->took / 1000 + 0.5))) : fmt_duration(run->took);
                label = xasprintf("Thought for %s", took);
                free(took);
                tui_node_set_int(section, "took", json_d2i(floor(run->took + 0.5)));
            }
            tui_node_t *head = msg_spans(section, "head", NULL, msg_span(NULL, label ? label : "Thought", "muted"));
            if (run->tokens > 0) {
                char *n = fmt_number(run->tokens, -1), *title = xasprintf("%s tokens", n);
                tui_node_set_str(head, "title", title);
                free(title), free(n);
            }
            free(label);
        }
        tui_node_set_handlers(section, &(tui_handlers_t){.on_event = on_reply, .ud = v});
    }
    tui_node_t *md = msg_node(section, "md", "body", NULL);
    if (stream && tui_native_rendering()) {
        size_t n;
        char *closed = tui_md_speculative(sb_cstr(&run->text), run->text.len, &n);
        tui_node_set(md, "text", msg_str(closed ? closed : sb_cstr(&run->text)));
        tui_node_set_bool(md, "prepared", true);
        free(closed);
    } else {
        tui_node_set(md, "text", msg_str(sb_cstr(&run->text)));
    }
    if (stream) tui_node_set_bool(md, "stream", true);
    sb_free(&run->text);
    run->first = -1;
}

/* The blocks before the first tool call: what follows it has a view of its own (splitAssistantMessageToolTimeline). */
static void add_blocks(tui_node_t *col, msgview_t *v, const json_t *content, size_t n) {
    bool native = tui_native_rendering(), hide = hides_thinking();
    int live = native ? msg_live_thought(v) : -1, tail = -1;
    if (v->live) v->live->pace.on = false;
    ssize_t last_shown = -1;
    for (size_t i = 0; i < n; i++)
        if (shows(json_at(content, i))) {
            last_shown = (ssize_t)i;
            if (!str_eq(json_get_str(json_at(content, i), "type"), "image")) tail = (int)i;
        }
    if (n < json_len(content)) tail = -1; /* a tool call streams */
    if (!native && v->streaming && msg_thinking_tail(content) >= 0) live = tail; /* of what is revealed */
    thinking_run_t run = {.first = -1};
    int hidden = -1;
    for (size_t i = 0; i < n; i++) {
        json_t *b = json_at(content, i);
        const char *type = json_get_str(b, "type");
        if (str_eq(type, "thinking")) {
            if (hide && native && (int)i == live) { /* one row across adjacent items, its clock from the first */
                const msg_thought_t *t = msg_thought(v, hidden >= 0 ? hidden : (int)i);
                tui_node_set_str(live_head(col, "thinking-status", v, t ? t->start : 0), "role", "omp.thinking.live");
            }
            if (hide && hidden < 0 && msg_thought(v, (int)i)) hidden = (int)i;
            char *text = block_text(b);
            if (!text) continue;
            const msg_thought_t *t = msg_thought(v, (int)i);
            const json_t *stamp = json_get(b, "duration");
            double took = json_is_num(stamp) ? stamp->u.num.d : t && t->end ? (double)(t->end - t->start) : -1;
            strvec_t titles = {0};
            bool open = false, headlines = !native && !json_get_bool(b, "prose", false) && msg_headlines(text, &titles, &open);
            if (!native && !(headlines && run.headlines))
                end_run(col, v, &run, live, v->streaming && run.last == tail, last_shown > run.last);
            if (run.first < 0) run = (thinking_run_t){.first = (int)i, .took = -1, .headlines = headlines};
            else sb_append(&run.text, "\n\n");
            run.open = open;
            for (size_t k = 0; k < titles.n; k++) strvec_push_own(&run.titles, titles.v[k]);
            vec_free(&titles);
            sb_append(&run.text, text);
            free(text);
            run.last = (int)i;
            if (!run.start && t) run.start = t->start;
            if (took >= 0) run.took = MAX(0, run.took) + took;
            if (t && t->tokens > 0) run.tokens = t->tokens;
            continue;
        }
        if (str_eq(type, "text") && !msg_visible(json_get_str(b, "text"))) continue;
        end_run(col, v, &run, live, v->streaming && run.last == tail, last_shown > run.last);
        hidden = -1;
        if (str_eq(type, "text")) {
            add_text(col, b, i, v->streaming && (native ? (int)i == tail : true));
        } else if (str_eq(type, "image") && native && json_get_str(b, "data") && settings_bool("terminal.showImages", true)) {
            char key[24];
            snprintf(key, sizeof key, "i%zu", i);
            msg_image(col, key, b, json_get_str(b, "mimeType"), NULL);
        }
    }
    end_run(col, v, &run, live, v->streaming && run.last == tail, last_shown > run.last);
}

/* ---------- what the turn's reads showed (read-gallery.tsx) ---------- */

/* a text terminal draws the images one under another, or names them where it draws none */
static void paint_read_images(tui_node_t *n, int width, strvec_t *o, void *ud) {
    const msgview_t *v = ud;
    const char *id;
    json_t *arr;
    json_obj_foreach(v->tool_images, oi, id, arr) {
        const json_t *img;
        json_arr_foreach(arr, k, img) {
            const char *mime = json_get_str(img, "mimeType");
            if (tui_image_protocol() != TUI_IMG_NONE) {
                char *key = xasprintf("%s:%zu", id, k);
                ui_image_rows(json_get_str(img, "data"), mime, key, width, 0, o);
                free(key);
            } else {
                char *t = xasprintf("[Image: %s]", mime), *c = fg(TUI_TC_TOOL_OUTPUT, t);
                msg_text_rows(o, c, width);
                free(c);
                free(t);
            }
        }
    }
}

/* the file a read of an image names, as far as its call says (owned); NULL: none that is there */
static char *read_file(const msgview_t *v, const char *id) {
    const json_t *b;
    json_arr_foreach(json_get_arr(v->msg, "content"), i, b) {
        if (!str_eq(json_get_str(b, "id"), id)) continue;
        const char *path = json_get_str(json_get(b, "arguments"), "path");
        const app_t *a = g_ui ? ui_view_app(g_ui) : NULL;
        if (!path || !a || !a->cwd) return NULL;
        char *full = path_is_absolute(path) ? xstrdup(path) : path_join(a->cwd, path);
        if (fs_is_file(full)) return full;
        free(full);
        return NULL;
    }
    return NULL;
}

static void add_gallery(tui_node_t *col, const msgview_t *v) {
    tui_node_t *reads = msg_node(col, "col", "reads", "omp.reads");
    tui_node_set_str(reads, "gap", "sm");
    tui_node_t *grid = msg_node(reads, "row", "images", "omp.reads.images");
    tui_node_set_bool(grid, "wrap", true);
    const char *id;
    json_t *arr;
    json_obj_foreach(v->tool_images, oi, id, arr) {
        char *file = read_file(v, id), *name = xstrdup(file ? path_basename(file) : "Image");
        const json_t *img;
        json_arr_foreach(arr, k, img) {
            char *key = xasprintf("%s:%zu", id, k);
            tui_node_t *pic = msg_image(grid, key, img, name, NULL);
            free(key);
            if (!pic) continue;
            tui_node_set_str(pic, "role", "omp.reads.image");
            if (file) {
                json_t *actions = json_obj(), *menu = json_arr();
                char *url = msg_file_url(file);
                json_push_str(menu, "open");
                json_set(actions, "menu", menu);
                tui_node_set_str(pic, "href", url);
                tui_node_set(pic, "actions", actions);
                free(url);
            }
            /* the picture as large as it reads, its path under it */
            json_t *big = json_obj(), *under = json_obj(), *cp = json_obj(), *kids = json_arr();
            static const char *const COPY[] = {"blob", "w", "h", "alt"};
            for (size_t c = 0; c < ARRAY_LEN(COPY); c++)
                if (pt_prop(pic, COPY[c])) json_set(big, COPY[c], json_clone(pt_prop(pic, COPY[c])));
            char *shown = file ? tc_shorten_path(file) : xstrdup(name);
            json_set(under, "text", msg_str(shown));
            json_set_str(under, "truncate", "middle");
            free(shown);
            json_push(kids, msg_prop_node("image", big));
            json_push(kids, msg_prop_node("text", under));
            json_set_str(cp, "role", "omp.reads.peek");
            json_t *card = msg_prop_node("col", cp);
            json_set(card, "c", kids);
            tui_node_set(pic, "hovercard", card);
            tui_node_set_str(msg_text(pic, "name", NULL, name), "truncate", "middle");
        }
        free(name);
        free(file);
    }
}

/* ---------- the turn's end ---------- */

/* shouldRenderAbortReason + resolveAbortLabel: a user interrupt and a silent abort draw nothing; a custom reason shows
 * verbatim; a bare abort (no reason, or the generic "Request was aborted") reads "Operation aborted" */
static const char *abort_label(const json_t *msg) {
    const char *err = json_get_str(msg, "errorMessage");
    if (agent_silent_abort(msg) || (err && (!strcmp(err, "Interrupted by user") || !strcmp(err, "Stopped by parent agent")))) return NULL;
    return !err || !*err || !strcmp(err, "Request was aborted") ? "Operation aborted" : err;
}

/* `500 upstream overloaded`: chip `500`; a line the next one repeats with more detail is dropped */
static char *error_detail(const char *text, char code[4]) {
    strvec_t src = str_split_lines(text, strlen(text)), lines = {0};
    for (size_t i = 0; i < src.n; i++) {
        char *t = msg_trim(src.v[i]);
        if (*t) strvec_push_own(&lines, t);
        else free(t);
    }
    code[0] = 0;
    if (lines.n) {
        char *l = lines.v[0];
        if (isdigit((unsigned char)l[0]) && isdigit((unsigned char)l[1]) && isdigit((unsigned char)l[2]) && isspace((unsigned char)l[3])) {
            memcpy(code, l, 3);
            code[3] = 0;
            char *rest = msg_trim(l + 3);
            free(l);
            lines.v[0] = rest;
        }
    }
    sb_t b = SB_INIT;
    for (size_t i = 0; i < lines.n; i++) {
        bool repeated = false;
        for (size_t k = i + 1; k < lines.n && !repeated; k++) repeated = str_starts(lines.v[k], lines.v[i]);
        if (repeated) continue;
        if (b.len) sb_putc(&b, '\n');
        sb_append(&b, lines.v[i]);
    }
    strvec_free(&src);
    strvec_free(&lines);
    if (!b.len) sb_append(&b, "Unknown error");
    return sb_detach(&b);
}

static void error_button(tui_node_t *row, const char *act, const char *label, const char *key, const char *title) {
    tui_node_t *b = msg_node(row, "row", act, "omp.error.action");
    tui_node_set_str(b, "gap", "xs");
    tui_node_set_str(b, "title", title);
    msg_click(b, act);
    msg_text(b, NULL, NULL, label);
    if (!key) return;
    json_t *keys = json_arr();
    json_push_str(keys, key);
    tui_node_set(msg_node(b, "kbd", NULL, NULL), "keys", keys);
}

static void add_failed(tui_node_t *col, const msgview_t *v) {
    const char *err = json_get_str(v->msg, "errorMessage");
    if (!err || !*err) err = "Error";
    bool expanded = g_ui && g_ui->expand_tools;
    tui_node_t *card = msg_node(col, "card", "error", "omp.error");
    tui_node_set_str(card, "tone", "error");
    json_t *term = json_obj();
    json_set_str(term, "preview", err);
    if (v->error_pinned && !expanded) json_set_bool(term, "hidden", true);
    if (expanded) json_set_bool(term, "expanded", true);
    tui_node_set(card, "term", term);
    if (!tui_native_rendering()) return;
    tui_node_set_str(card, "key", "error");
    char code[4], *detail = error_detail(err, code);
    tui_node_t *head = msg_node(card, "row", "head", NULL);
    tui_node_set_str(head, "gap", "sm");
    msg_spans(head, NULL, NULL, msg_span(NULL, "Request failed", "error strong"));
    if (*code) {
        tui_node_t *chip = msg_node(head, "badge", NULL, "omp.error.code");
        tui_node_set_str(chip, "text", code);
        tui_node_set_str(chip, "tone", "error");
    }
    tui_node_t *text = msg_spans(card, "message", "omp.error.message", msg_span(NULL, detail, "mono"));
    tui_node_set_str(text, "key", "message");
    tui_node_set_str(text, "wrap", "word");
    if (!expanded) tui_node_set_int(text, "lines", ERROR_PREVIEW_ROWS);
    free(detail);
    tui_node_t *acts = msg_node(card, "row", "actions", "omp.error.actions");
    tui_node_set_str(acts, "gap", "sm");
    if (!v->copy_only) error_button(acts, "retry", "Retry", "F5", "Retry the failed turn");
    error_button(acts, "copy-error", "Copy error", NULL, "Copy the error message");
    if (!v->copy_only) error_button(acts, "switch-model", "Switch model", "\xe2\x8c\xa5P", "Pick another model for this session");
}

static void add_recovered(tui_node_t *col, const msgview_t *v) {
    tui_node_t *section = msg_node(col, "section", "error", "omp.assistant.recovered");
    json_t *term = json_obj();
    json_set_str(term, "note", v->retry_note);
    tui_node_set(section, "term", term);
    if (!tui_native_rendering()) return;
    int n = MAX(1, v->retry_attempt);
    char *head = xasprintf("\xe2\x86\xbb Recovered after %d %s", n, n == 1 ? "retry" : "retries");
    tui_node_set_str(section, "key", "error");
    tui_node_set(section, "head", msg_span(NULL, head, "muted"));
    tui_node_set_bool(section, "collapsible", true);
    tui_node_set_bool(section, "collapsed", true);
    tui_node_set_str(msg_spans(section, NULL, NULL, msg_span(NULL, v->retry_detail ? v->retry_detail : v->retry_note, "mono")), "wrap",
                     "word");
    free(head);
}

static void add_usage(tui_node_t *col, const msgview_t *v, bool answered) {
    bool native = tui_native_rendering();
    if (!v->turn_usage && !(native && v->ends_turn && answered)) return;
    tui_node_t *row = msg_node(col, "row", "turn-usage", "omp.turn.usage");
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "center");
    if (native) {
        if (v->turn_title) tui_node_set_str(row, "title", v->turn_title);
        if (answered) msg_tool(row, "copy", "omp.turn.copy", "copy", "copy-answer", "Copy answer", "Copy answer");
        if (answered && v->turn_usage) msg_text(row, "dot", NULL, "\xc2\xb7");
    }
    if (v->turn_usage) msg_text(row, "text", NULL, v->turn_usage);
}

/* ---------- the turn ---------- */

static char *answer_text(const json_t *content) {
    sb_t b = SB_INIT;
    const json_t *block;
    json_arr_foreach(content, i, block) {
        const char *type = json_get_str(block, "type");
        if (str_eq(type, "toolCall")) break;
        if (!str_eq(type, "text") || !msg_visible(json_get_str(block, "text"))) continue;
        char *text = msg_trim(json_get_str(block, "text"));
        if (b.len) sb_append(&b, "\n\n");
        sb_append(&b, text);
        free(text);
    }
    return sb_detach(&b);
}

static bool on_reply(tui_node_t *n, const tui_event_t *ev, void *ud) {
    msgview_t *v = ud;
    const char *key = tui_node_key(n);
    if (ev->type == TUI_EV_TOGGLE) {
        /* the terminal folded it at once: only the next description has to agree */
        if (!key || key[0] != 'k') return false;
        msg_thought_new(v, atoi(key + 1))->fold = ev->on ? -1 : 1;
        return true;
    }
    if (ev->type != TUI_EV_ACTION || !g_ui) return false;
    char code[4], *text = NULL;
    if (str_eq(ev->act, "copy-answer")) text = answer_text(json_get(v->msg, "content"));
    else if (str_eq(ev->act, "copy-request")) text = msg_request_diagnostics(v);
    else if (str_eq(ev->act, "copy-error")) text = error_detail(json_get_str(v->msg, "errorMessage") ? json_get_str(v->msg, "errorMessage") : "Error", code);
    ui_transcript_action(g_ui, ev->act, "assistant", json_d2i(json_get_num(v->msg, "timestamp", 0)), text);
    free(text);
    return true;
}

tui_node_t *msg_assistant(msgview_t *v) {
    bool native = tui_native_rendering(), hide = hides_thinking();
    json_t *shown = revealed_content(v);
    const json_t *content = shown ? shown : json_get(v->msg, "content");
    size_t n = 0;
    while (n < json_len(content) && !str_eq(json_get_str(json_at(content, n), "type"), "toolCall")) n++;
    bool has_tools = n < json_len(content), answered = false;
    for (size_t i = 0; i < n && !answered; i++) answered = msg_visible(json_get_str(json_at(content, i), "text"));

    bool rewound = native && agent_rule_abort(v->msg);
    tui_node_t *col = msg_node(NULL, "col", NULL, rewound ? "omp.assistant.rewound" : "omp.assistant");
    const char *stop = json_get_str(v->msg, "stopReason");
    int64_t at = json_d2i(json_get_num(v->msg, "timestamp", 0));
    if (native) {
        if (at) tui_node_set_int(col, "at", at);
        if (str_eq(stop, "aborted") && !agent_silent_abort(v->msg))
            tui_node_set_bool(col, "interrupted", true);
        if (v->ends_turn && answered && at && !rewound) msg_hold_menu(col, false, v->copy_only);
        tui_node_set_handlers(col, &(tui_handlers_t){.on_event = on_reply, .ud = v});
    }
    add_blocks(col, v, content, n);
    if (!native && v->streaming && hide && !has_tools && msg_thinking_tail(content) >= 0) {
        json_t *term = json_obj();
        json_set_int(term, "pulse", mono_ms() / 150);
        for (size_t i = 0; i < n; i++)
            if (shows(json_at(content, i))) json_set_bool(term, "gap", true);
        tui_node_set(col, "term", term);
    }
    json_free(shown);
    if (v->tool_images && json_len(v->tool_images) && settings_bool("terminal.showImages", true) &&
        !(g_ui && g_ui->tool_activity == TOOL_ACTIVITY_HIDDEN)) { /* setToolResultImagesVisible(false) */
        if (native) {
            add_gallery(col, v);
        } else {
            tui_node_t *c = tui_node_canvas(&(tui_canvas_t){.paint = paint_read_images, .ud = v});
            tui_node_set_key(c, "reads");
            tui_node_add(col, c);
        }
    }
    if (v->retry_note && !v->streaming) {
        add_recovered(col, v);
    } else if (!has_tools && !v->streaming) {
        const char *label = str_eq(stop, "aborted") ? abort_label(v->msg) : NULL;
        if (label) {
            tui_node_t *text = msg_spans(col, "error", "omp.assistant.abort", msg_span(NULL, label, "error"));
            tui_node_set_str(text, "key", "error");
            tui_node_set_str(text, "wrap", "word");
        } else if (str_eq(stop, "error")) {
            add_failed(col, v);
        }
    }
    msg_request_line(col, v);
    if (v->streaming) return col;
    if (v->cache_miss > 0) msg_cache_miss(col, v->cache_miss);
    char *note = reqtrace_note(v->msg);
    if (note) msg_request_note(col, note);
    free(note);
    if (rewound) {
        tui_node_t *badge = msg_node(col, "badge", "rewound", "omp.assistant.rewound-tag");
        tui_node_set_str(badge, "text", "↺ rewound");
        tui_node_set_str(badge, "tone", "muted");
    }
    add_usage(col, v, answered);
    return col;
}

/* ---------- the look ---------- */

static void md_rows(strvec_t *o, const char *text, int width, bool thinking) {
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.padding_x = tui_padding_x(1);
    if (thinking) {
        mo.text_slot = TUI_TC_THINKING_TEXT;
        mo.italic = true;
    } else {
        mo.code_indent = 0;
        /* #getProseTextStyle: the optional assistantMessageText token paints prose, not themed spans */
        if (strcmp(tui_fg_seq(NULL, TUI_TC_ASSISTANT_MESSAGE_TEXT), "\x1b[39m")) {
            mo.text_slot = TUI_TC_ASSISTANT_MESSAGE_TEXT;
            mo.prose_fg = true;
        }
    }
    tui_md_render(text, width, &mo, o);
}

/* chrome/error-block.ts formatErrorBlock: rows for a WidthAwareText(paddingX 1) */
void msg_error_rows(strvec_t *o, const char *message, int width, size_t max_rows, bool banner) {
    int pad = tui_padding_x(1);
    int cw = MAX(1, width - 2 * pad);
    int ww = MAX(1, cw - 2);
    char *clean = tui_replace_tabs(message ? message : "");
    strvec_t src = str_split_lines(clean, strlen(clean));
    strvec_t lines = {0};
    for (size_t i = 0; i < src.n; i++) {
        char *t = msg_trim(src.v[i]);
        if (*t) strvec_push_own(&lines, t);
        else free(t);
    }
    if (!lines.n) strvec_push(&lines, "Unknown error");
    strvec_t rows = {0};
    for (size_t i = 0; i < lines.n; i++) {
        char *styled;
        if (i == 0 && banner) {
            char *x = xasprintf("%s %s", tui_sym("status.error"), lines.v[i]);
            char *c = fg(TUI_TC_ERROR, x);
            styled = tui_bold(c);
            free(c);
            free(x);
        } else if (i == 0) {
            char *x = xasprintf("Error: %s", lines.v[i]);
            styled = fg(TUI_TC_ERROR, x);
            free(x);
        } else {
            styled = fg(TUI_TC_ERROR, lines.v[i]);
        }
        strvec_t w = {0};
        tui_wrap_text_with_ansi(styled, ww, &w);
        for (size_t k = 0; k < w.n; k++) strvec_push_own(&rows, xasprintf("%s%s", rows.n ? "  " : "", w.v[k]));
        strvec_free(&w);
        free(styled);
    }
    if (rows.n > max_rows) {
        size_t hidden = rows.n - max_rows;
        while (rows.n > max_rows) free(vec_pop(&rows));
        char *m = xasprintf("  \xe2\x80\xa6 +%zu more line%s (%s to expand)", hidden, hidden == 1 ? "" : "s", msg_expand_key());
        strvec_push_own(&rows, fg(TUI_TC_DIM, m));
        free(m);
    }
    for (size_t i = 0; i < rows.n; i++) {
        strvec_t w = {0};
        tui_wrap_text_with_ansi(rows.v[i], cw, &w);
        for (size_t k = 0; k < w.n; k++) strvec_push_own(o, xasprintf("%*s%s", pad, "", w.v[k]));
        strvec_free(&w);
    }
    strvec_free(&rows);
    strvec_free(&lines);
    strvec_free(&src);
    free(clean);
}

static const char *const PULSE_FRAMES[] = {"\xe2\x9c\xbb", "\xe2\x9c\xbc", "\xe2\x9d\x89", "\xe2\x9d\x8a",
                                           "\xe2\x9c\xba", "\xe2\x9c\xb9", "\xe2\x9c\xb8", "\xe2\x9c\xb6"};

/* `fence`: the rows the finished lines of a streaming fence settle, when one is open */
static void paint_text(const tui_node_t *md, int width, strvec_t *o, int *fence) {
    const char *text = pt_str(md, "text");
    size_t before = o->n;
    md_rows(o, text, width, false);
    /* the finished lines of a streaming fence are final: rows of the text without its last line, less that render's closing
     * fence row */
    ssize_t last = pt_flag(md, "stream") ? tui_md_open_fence_last_line(text) : -1;
    if (last <= 0) return;
    char *head = xstrndup(text, (size_t)last - 1);
    strvec_t rows = {0};
    md_rows(&rows, head, width, false);
    if (rows.n > 1) *fence = (int)(before + rows.n - 1);
    strvec_free(&rows);
    free(head);
}

static bool blank_row(const char *s) {
    while (isspace((unsigned char)*s)) s++;
    return !*s;
}

/* The rows a streaming reply no longer changes: those above its last blank row (finished Markdown blocks, omp's stable
 * prefix) or an open fence's finished lines. The connection line under a stalled reply is not one of them. */
static int stable_rows(const strvec_t *rows, size_t body, int fence) {
    size_t a = 0, b = rows->n;
    while (a < b && blank_row(rows->v[a])) a++;
    while (b > a && blank_row(rows->v[b - 1])) b--;
    size_t stable = a;
    for (size_t i = MIN(b, body); i > a && stable == a; i--)
        if (blank_row(rows->v[i - 1])) stable = i;
    if (fence > 0 && (size_t)fence > a && (size_t)fence < b) stable = MAX(stable, (size_t)fence);
    return (int)stable;
}

static void paint_assistant(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), fence = -1;
    strvec_t *o = &out->rows;
    const json_t *pulse = pt_term(n, "pulse");
    ssize_t body = -1; /* rows of the reply itself, once something else follows */
    for (size_t i = 0; i <= tui_node_count(n); i++) {
        tui_node_t *c = i < tui_node_count(n) ? tui_node_at(n, i) : NULL;
        const char *kind = c ? tui_node_kind(c) : "", *role = c ? tui_node_role(c) : NULL;
        if (!role) role = "";
        bool prose = !strcmp(kind, "md") || str_starts(role, "omp.thinking");
        if (!prose && pulse) { /* hidden thinking, below the reply */
            if (json_get_bool(pt_prop(n, "term"), "gap", false)) pt_row(out, "");
            size_t f = (size_t)json_d2i(pulse->u.num.d) % ARRAY_LEN(PULSE_FRAMES);
            pt_row(out, pt_fmt(cx, " %s%s", pt_fg(cx, TUI_TC_THINKING_TEXT, PULSE_FRAMES[f]), pt_fg(cx, TUI_TC_MUTED, " Thinking")));
            pulse = NULL;
        }
        if (!c) break;
        if (!strcmp(kind, "md")) {
            paint_text(c, width, o, &fence);
        } else if (prose && !strcmp(kind, "section")) {
            md_rows(o, pt_str(tui_node_at(c, tui_node_count(c) - 1), "text"), width, true);
            if (pt_term(c, "spaceAfter")) pt_row(out, "");
        } else if (str_eq(tui_node_key(c), "reads")) {
            pt_row(out, "");
            tui_node_t *grid = tui_node_canvas_of(c) ? NULL : tui_node_at(c, 0);
            for (size_t k = 0; k < (grid ? tui_node_count(grid) : 1); k++) {
                const tui_block_t *b = tui_paint_child(cx, grid ? tui_node_at(grid, k) : c, width, -1);
                for (size_t r = 0; r < b->rows.n; r++) pt_row(out, b->rows.v[r]);
            }
        } else if (!strcmp(kind, "image")) {
            const tui_block_t *b = tui_paint_child(cx, c, width, -1);
            if (o->n) pt_row(out, "");
            for (size_t r = 0; r < b->rows.n; r++) pt_row(out, b->rows.v[r]);
        } else if (!strcmp(role, "omp.assistant.recovered")) {
            pt_row(out, "");
            msg_text_rows(o, pt_fg(cx, TUI_TC_DIM, json_sv(pt_term(c, "note"))), width);
        } else if (!strcmp(role, "omp.assistant.abort")) {
            pt_row(out, "");
            msg_text_rows(o, pt_fg(cx, TUI_TC_ERROR, pt_plain(cx, pt_prop(c, "spans"))), width);
        } else if (!strcmp(role, "omp.error")) {
            if (pt_term(c, "hidden")) continue;
            pt_row(out, "");
            msg_error_rows(o, json_sv(pt_term(c, "preview")), width, pt_term(c, "expanded") ? (size_t)-1 : ERROR_PREVIEW_ROWS, false);
        } else if (!strcmp(role, "omp.assistant.request")) {
            body = (ssize_t)o->n;
            msg_request_rows(c, cx, out);
        } else if (!strcmp(role, "omp.turn.usage")) {
            const tui_node_t *text = tui_node_at(c, tui_node_count(c) - 1);
            if (str_eq(tui_node_key(text), "text"))
                msg_text_rows(o, pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_ACCENT, tui_sym("icon.time")), pt_fg(cx, TUI_TC_DIM, pt_str(text, "text"))),
                              width);
        } else {
            const tui_block_t *b = tui_paint_child(cx, c, width, -1);
            for (size_t r = 0; r < b->rows.n; r++) pt_row(out, b->rows.v[r]);
        }
    }
    out->stable = stable_rows(o, body >= 0 ? (size_t)body : o->n, fence);
}

void msg_assistant_look(void) { tui_painter_define_role("col", "omp.assistant", false, paint_assistant); }
