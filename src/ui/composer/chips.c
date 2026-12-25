/* chips.c - the attachments of the draft for a Tern terminal (port of omp ui/composer/chips.tsx and atom-decor.ts).
 *
 * A pasted text or picture is an atom of the draft: a label in the field, which Tern moves over, copies and deletes as one
 * character, and a card above it. A click on a card opens a popover with the whole attachment: a paste as a document that can
 * be edited there, a picture as it is sent. Where Tern annotates pictures, a click on one opens its annotator, and the
 * annotated picture takes the place of the first. */
#include "ui/composer/view.h"

#include "coding/discovery.h"
#include "img/imgpipe.h"
#include "text/regex.h"
#include "tui/mention.h"

#define PREVIEW_LINES 4

typedef enum { ATOM_OTHER, ATOM_IMAGE, ATOM_PASTE, ATOM_SKILL, ATOM_MENTION } atom_kind_t;

/* ---------- what an atom stands for ---------- */

typedef struct {
    atom_kind_t kind;
    int n;               /* image, paste: its number */
    json_t *image;       /* an entry of u->att_images: {image, path?, w?, h?} */
    const char *content; /* a paste's text */
    bool wrapped;        /* it is sent inside an attachment block */
} atom_info_t;

static atom_info_t atom_info(ui_t *u, const tui_editor_paste_t *p) {
    atom_info_t a = {0};
    size_t len;
    if (ui_image_marker_at(p->content, &a.n, &len) && !p->content[len]) {
        a.kind = ATOM_IMAGE;
        a.image = json_at(u->att_images, (size_t)a.n - 1);
        return a;
    }
    for (size_t i = 0; i < u->editor->texts.n; i++) {
        const tui_editor_text_att_t *t = &u->editor->texts.v[i];
        if (!strcmp(t->label, p->marker)) return (atom_info_t){ATOM_PASTE, t->n, NULL, t->content, strcmp(t->content, p->content) != 0};
    }
    if (p->id > 0) return (atom_info_t){ATOM_PASTE, p->id, NULL, p->content, false};
    a.kind = str_starts(p->content, "/skill:") ? ATOM_SKILL : strstr(p->content, "://") ? ATOM_MENTION : ATOM_OTHER;
    return a;
}

/* the picture's file (owned), NULL when it has none */
static char *image_path(const ui_t *u, const json_t *image) {
    const char *path = json_get_str(image, "path");
    if (!path || !str_starts(path, "local://")) return path ? xstrdup(path) : NULL;
    const char *root = u->app->env ? u->app->env->local_dir : NULL;
    return root ? path_join(root, path + strlen("local://")) : NULL;
}

/* The picture's blob, registered once. */
static const char *image_blob(json_t *entry) {
    const char *known = json_get_str(entry, "blob");
    char id[65];
    int w, h;
    if (known) return known;
    if (!entry || !msg_image_blob(json_get(entry, "image"), id, &w, &h)) return NULL;
    json_set_str(entry, "blob", id);
    return json_get_str(entry, "blob");
}

/* ---------- in the field ---------- */

/* a mention's structured form ({type, url, category, label, agent?}); its style in *style (owned) */
static json_t *mention_atom(const char *url, char **style) {
    static const char *const CATEGORY[][2] = {{"agent://", "chat"}, {"session://", "chat"}, {"git://", "vcs"}, {"pr://", "vcs"},
                                              {"issue://", "vcs"},  {"mcp://", "integrations"}, {"ssh://", "ssh"}};
    json_t *a = json_obj();
    json_set_str(a, "type", "mention");
    json_set_str(a, "url", url);
    for (size_t i = 0; i < ARRAY_LEN(CATEGORY); i++)
        if (str_starts(url, CATEGORY[i][0])) json_set_str(a, "category", CATEGORY[i][1]);
    mention_chips_t chips = {0};
    mention_url_chips(url, ui_mention_chip_host(), NULL, NULL, &chips);
    const char *label = chips.n ? chips.v[0].label : url, *sp = strchr(label, ' ');
    json_set_str(a, "label", chips.n && sp ? sp + 1 : label); /* the glyph is the label's in the field only */
    *style = xstrdup(chips.n ? chips.v[0].style : "accent strong");
    mention_chips_free(&chips);
    if (str_starts(url, "agent://") && url[8] && url[8 + strspn(url + 8, "0123456789")]) json_set_str(a, "agent", url + 8);
    return a;
}

json_t *composer_atom_decor(ui_t *u, const char *text, const tui_editor_atom_t *atom) {
    const tui_editor_paste_t *p = atom->atom;
    atom_info_t a = atom_info(u, p);
    json_t *d = json_obj(), *rich = NULL;
    char *style = NULL;
    const char *plain = p->content, *blob = NULL;
    switch (a.kind) {
    case ATOM_IMAGE: {
        rich = json_obj();
        json_set_str(rich, "type", "image");
        json_set_int(rich, "n", a.n);
        int64_t w = json_get_int(a.image, "w", 0), h = json_get_int(a.image, "h", 0);
        if (w && h) {
            json_t *dims = json_obj();
            json_set_int(dims, "w", w);
            json_set_int(dims, "h", h);
            json_set(rich, "dims", dims);
        }
        char *path = image_path(u, a.image);
        if (path) json_set(rich, "link", json_str_own(path));
        blob = image_blob(a.image);
        plain = "";
        break;
    }
    case ATOM_PASTE:
        rich = json_obj();
        json_set_str(rich, "type", "paste");
        json_set_int(rich, "n", a.n);
        json_set_str(rich, "content", a.content);
        if (a.wrapped) json_set_bool(rich, "wrapped", true);
        plain = a.content;
        break;
    case ATOM_SKILL: {
        const char *name = p->content + strlen("/skill:");
        const skill_t *skill = discovery_find_skill(&u->app->disc, name);
        rich = json_obj();
        json_set_str(rich, "type", "skill");
        json_set_str(rich, "name", name);
        if (skill && skill->path) json_set_str(rich, "path", skill->path);
        style = xstrdup("customMessageLabel strong");
        break;
    }
    case ATOM_MENTION: rich = mention_atom(p->content, &style); break;
    case ATOM_OTHER: break;
    }
    json_set_int(d, "from", pt_utf16_at(text, atom->from));
    json_set_int(d, "to", pt_utf16_at(text, atom->to));
    json_set_str(d, "s", style ? style : "accent strong");
    json_set_bool(d, "atom", true);
    if (rich) json_set(d, "richAtom", rich);
    json_set_str(d, "plain", plain);
    if (blob) json_set_str(d, "blob", blob);
    free(style);
    return d;
}

/* ---------- the open preview ---------- */

static struct {
    char *key;      /* of the previewed atom's card, NULL: none */
    uint64_t draft; /* the text and caret it was opened over */
    char *typed;    /* the paste's source as last typed in the popover: echoed, so that Tern never resets it while typing */
    char *format;   /* how the paste is shown: it holds while the popover is open */
} g_preview;

static uint64_t draft_state(ui_t *u, const char *text) {
    size_t caret = tui_editor_caret(u->editor);
    return hash_wyhash(hash_fnv1a(text, strlen(text)), &caret, sizeof caret);
}

bool composer_close_preview(ui_t *u) {
    if (!g_preview.key) return false;
    free(g_preview.key), free(g_preview.typed), free(g_preview.format);
    memset(&g_preview, 0, sizeof g_preview);
    tui_request_render(u->tui);
    return true;
}

/* `paste-2`: the card of an attachment */
static char *card_key(const atom_info_t *a) { return xasprintf("%s-%d", a->kind == ATOM_PASTE ? "paste" : "image", a->n); }

/* The attachment whose card or popover an event names; NULL when it is gone. */
static const tui_editor_paste_t *atom_of(ui_t *u, const tui_node_t *n, atom_info_t *a) {
    const char *key = NULL;
    for (; n && !key; n = tui_node_parent(n)) {
        const char *role = tui_node_role(n);
        if (str_eq(role, "omp.composer.chip")) key = tui_node_key(n);
        else if (str_eq(role, "omp.composer.chipPreview")) key = g_preview.key;
    }
    for (size_t i = 0; key && i < u->editor->pastes.n; i++) {
        *a = atom_info(u, &u->editor->pastes.v[i]);
        if (a->kind != ATOM_PASTE && a->kind != ATOM_IMAGE) continue;
        char *own = card_key(a);
        bool hit = !strcmp(own, key);
        free(own);
        if (hit) return &u->editor->pastes.v[i];
    }
    return NULL;
}

/* pictureDraftImage: a picture Tern's annotator handed back takes the place of the one it was made from */
static void replace_image(ui_t *u, const tui_editor_paste_t *p, atom_info_t a, const json_t *picture) {
    const char *mime = json_get_str(picture, "mime"), *data = json_get_str(picture, "data");
    int64_t w = json_get_int(picture, "w", 0), h = json_get_int(picture, "h", 0);
    if (a.kind != ATOM_IMAGE || !a.image || !data || !*data || w < 1 || h < 1) return;
    if (!str_eq(mime, "image/png") && !str_eq(mime, "image/jpeg")) return;
    json_t *image = json_get(a.image, "image");
    json_set_str(image, "data", data);
    json_set_str(image, "mimeType", mime);
    json_set_int(a.image, "w", w);
    json_set_int(a.image, "h", h);
    json_del(a.image, "path"); /* the file still holds the old picture */
    json_del(a.image, "blob");
    char *marker = xasprintf("[Image #%d, %lldx%lld]", a.n, (long long)w, (long long)h);
    tui_editor_set_expansion(u->editor, p->marker, marker);
    free(marker);
}

/* a JSON block's body; the source when its fence went (docText) */
static char *doc_text(const char *source, const char *format) {
    size_t run = strspn(source, "`");
    const char *body = strchr(source, '\n');
    if (strcmp(format, "json") || run < 3 || !body) return xstrdup(source);
    char *trimmed = str_trim(body + 1);
    size_t n = strlen(trimmed);
    free(trimmed);
    const char *end = body + 1 + strspn(body + 1, " \t\r\n") + n;
    if (n < run || strspn(end - run, "`") < run) return xstrdup(source);
    end -= run;
    if (end > body + 1 && end[-1] == '\n') end--;
    return xstrndup(body + 1, end > body + 1 ? (size_t)(end - body - 1) : 0);
}

static void edit_paste(ui_t *u, const tui_editor_paste_t *p, atom_info_t a, const char *source) {
    if (a.kind != ATOM_PASTE || !g_preview.format) return;
    free(g_preview.typed);
    g_preview.typed = xstrdup(source);
    char *text = doc_text(source, g_preview.format);
    /* clearing it while typing keeps the chip: only the draft removes one */
    if (*text) {
        char *sent = a.wrapped ? xasprintf("<attachment>\n%s\n</attachment>", text) : NULL;
        tui_editor_set_text_attachment(u->editor, p->marker, text, sent);
        free(sent);
    }
    free(text);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    if (ev->type == TUI_EV_ACTION && str_eq(ev->act, "close")) return composer_close_preview(u);
    atom_info_t a;
    const tui_editor_paste_t *p = atom_of(u, n, &a);
    if (!p) return false;
    if (ev->type == TUI_EV_ACTION && str_eq(ev->act, "preview")) {
        char *key = card_key(&a);
        bool again = str_eq(g_preview.key, key);
        composer_close_preview(u);
        if (again) {
            free(key);
        } else {
            char *text = tui_editor_get_text(u->editor);
            g_preview.key = key;
            g_preview.draft = draft_state(u, text);
            free(text);
        }
    } else if (ev->type == TUI_EV_CHANGE && ev->json) {
        replace_image(u, p, a, ev->json);
    } else if (ev->type == TUI_EV_DOC_CHANGE) {
        char *source = xstrndup(ev->text, ev->text_len);
        edit_paste(u, p, a, source);
        free(source);
    } else {
        return false;
    }
    tui_request_render(u->tui);
    return true;
}

/* ---------- cards ---------- */

static json_t *extent(const char *w, const char *h) {
    json_t *max = json_obj();
    json_set_str(max, "w", w);
    if (h) json_set_str(max, "h", h);
    return max;
}

/* textCaption */
static char *text_caption(const char *content) {
    size_t lines = 1 + str_count(content, "\n");
    if (lines > 1) return xasprintf("+%zu lines", lines);
    return xasprintf("%lld chars", (long long)pt_utf16_at(content, strlen(content)));
}

static char *size_caption(const json_t *image) {
    int64_t w = json_get_int(image, "w", 0), h = json_get_int(image, "h", 0);
    return w && h ? xasprintf("%lldx%lld", (long long)w, (long long)h) : NULL;
}

static tui_node_t *picture(tui_node_t *parent, const char *key, json_t *entry, const char *label, const char *w, const char *h) {
    const char *blob = image_blob(entry);
    if (!blob) return NULL;
    tui_node_t *n = msg_node(parent, "image", key, NULL);
    tui_node_set_str(n, "blob", blob);
    if (json_get(entry, "w")) {
        tui_node_set_int(n, "w", json_get_int(entry, "w", 0));
        tui_node_set_int(n, "h", json_get_int(entry, "h", 0));
    }
    tui_node_set_str(n, "alt", label);
    tui_node_set(n, "max", extent(w, h));
    if (tui_native_feature("annotate")) {
        msg_click(n, "annotate");
        tui_node_set_str(n, "title", "Annotate");
    }
    return n;
}

static void card(ui_t *u, tui_node_t *row, const tui_editor_paste_t *p, const atom_info_t *a) {
    char *key = card_key(a);
    tui_node_t *n = msg_node(row, "card", key, "omp.composer.chip");
    free(key);
    tui_node_set_str(n, "tone", "accent");
    tui_node_set_str(n, "kind", a->kind == ATOM_PASTE ? "paste" : "image");
    msg_click(n, "preview");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_event, .ud = u});
    json_t *head = msg_span(NULL, p->marker, "strong");
    char *path = a->kind == ATOM_IMAGE ? image_path(u, a->image) : NULL, *caption;
    if (path) json_set_str(json_at(head, 0), "href", path);
    tui_node_set(n, "head", head);
    free(path);
    if (a->kind == ATOM_PASTE) {
        const char *end = a->content;
        for (int i = 0; end && i < PREVIEW_LINES; i++)
            if ((end = strchr(end, '\n')) && i + 1 < PREVIEW_LINES) end++;
        char *lines = end ? xstrndup(a->content, (size_t)(end - a->content)) : xstrdup(a->content);
        tui_node_t *text = msg_spans(n, NULL, NULL, msg_span(NULL, lines, "muted"));
        tui_node_set_str(text, "wrap", "none");
        tui_node_set_int(text, "lines", PREVIEW_LINES);
        free(lines);
        caption = text_caption(a->content);
    } else {
        picture(n, NULL, a->image, p->marker, "12ch", "4lines");
        caption = size_caption(a->image);
    }
    if (caption) tui_node_set_str(msg_spans(n, NULL, NULL, msg_span(NULL, caption, "dim")), "wrap", "none");
    free(caption);
}

tui_node_t *composer_chips(ui_t *u, const char *text, const tui_editor_atoms_t *atoms) {
    tui_node_t *row = msg_node(NULL, "row", "chips", "omp.composer.chips");
    (void)text;
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_bool(row, "wrap", true);
    for (size_t i = 0; i < atoms->n; i++) {
        const tui_editor_paste_t *p = atoms->v[i].atom;
        atom_info_t a = atom_info(u, p);
        bool again = false; /* a label typed or yanked twice is still one attachment */
        for (size_t k = 0; k < i && !again; k++) again = atoms->v[k].atom == p;
        if (!again && (a.kind == ATOM_PASTE || a.kind == ATOM_IMAGE)) card(u, row, p, &a);
    }
    if (!tui_node_count(row)) tui_node_set_bool(row, "hidden", true);
    return row;
}

/* ---------- the popover ---------- */

/* pasteFormat: "json", "md" or "text" */
static const char *paste_format(const char *text) {
    static rx_t *markdown;
    char *trimmed = str_trim(text);
    json_t *parsed = *trimmed == '{' || *trimmed == '[' ? json_parse_str(trimmed) : NULL;
    bool json = parsed != NULL;
    json_free(parsed);
    free(trimmed);
    if (json) return "json";
    if (!markdown) markdown = rx_compile("^(?:#{1,6} |```)|\\[[^\\]\\n]+\\]\\([^)\\s]+\\)|\\*\\*[^*\\n]+\\*\\*", RX_MULTILINE, NULL);
    return markdown && rx_matches(markdown, text) ? "md" : "text";
}

/* docSource: JSON as one fenced block, anything else as it is */
static char *doc_source(const char *text, const char *format) {
    if (strcmp(format, "json")) return xstrdup(text);
    size_t run = 2;
    for (const char *p = text; *p; p++) {
        size_t n = strspn(p, "`");
        run = MAX(run, n);
        if (n) p += n - 1;
    }
    sb_t b = SB_INIT;
    sb_repeat(&b, "`", (int)run + 1);
    sb_appendf(&b, "json\n%s\n", text);
    sb_repeat(&b, "`", (int)run + 1);
    return sb_detach(&b);
}

/* what the doc shows: what was typed there while it still stands for the paste */
static char *shown_source(const char *content) {
    if (g_preview.typed) {
        char *meant = doc_text(g_preview.typed, g_preview.format);
        bool same = !*meant || !strcmp(meant, content);
        free(meant);
        if (same) return xstrdup(g_preview.typed);
    }
    return doc_source(content, g_preview.format);
}

tui_node_t *composer_chip_preview(ui_t *u, const char *text, const tui_editor_atoms_t *atoms) {
    if (!g_preview.key) return NULL;
    const tui_editor_paste_t *p = NULL;
    atom_info_t a = {0};
    for (size_t i = 0; i < atoms->n && !p; i++) {
        a = atom_info(u, atoms->v[i].atom);
        char *key = card_key(&a);
        if (!strcmp(key, g_preview.key)) p = atoms->v[i].atom;
        free(key);
    }
    if (!p || g_preview.draft != draft_state(u, text)) {
        composer_close_preview(u);
        return NULL;
    }
    tui_node_t *n = msg_node(NULL, "overlay", "preview", "omp.composer.chipPreview");
    json_t *anchor = json_obj(), *actions = json_obj();
    json_set(anchor, "node", json_str_own(xasprintf("chips/%s", g_preview.key)));
    json_set_str(anchor, "side", "above");
    tui_node_set(n, "anchor", anchor);
    tui_node_set_str(n, "size", "md");
    tui_node_set_bool(n, "modal", true);
    tui_node_set(n, "head", msg_str(p->marker));
    json_set_str(actions, "outside", "close");
    tui_node_set(n, "actions", actions);
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_event, .ud = u});
    char *meta = a.kind == ATOM_PASTE ? text_caption(a.content) : size_caption(a.image);
    if (meta) tui_node_set_str(n, "meta", meta);
    free(meta);
    if (a.kind != ATOM_PASTE) {
        picture(n, "body", a.image, p->marker, "80ch", "24lines");
        return n;
    }
    if (!g_preview.format) g_preview.format = xstrdup(paste_format(a.content));
    bool doc = tui_native_supports("doc"), md = !strcmp(g_preview.format, "md"), json = !strcmp(g_preview.format, "json");
    tui_node_t *body = msg_node(n, doc ? "doc" : md ? "md" : "code", "body", NULL);
    tui_node_set(body, "max", extent("80ch", NULL));
    if (doc) {
        char *source = shown_source(a.content);
        tui_node_set_str(body, "text", source);
        tui_node_set_bool(body, "edit", true);
        tui_node_set_str(body, "title", "Double-click to edit");
        free(source);
    } else {
        tui_node_set_str(body, "text", a.content);
        if (json) tui_node_set_str(body, "lang", "json");
    }
    return n;
}
