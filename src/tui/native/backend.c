/* backend.c - see backend_surface.h (omp packages/tui/src/native/backend.ts) */
#include "tui/native/backend_surface.h"

#include "tui/native/stylesheets.h"
#include "tui/paint.h"

/* how soon a full output queue is asked again */
#define BACKLOG_POLL_MS 10

typedef struct {
    int64_t s, at;
} sent_t;

typedef struct {
    char *name, *css;
} sent_sheet_t;

struct tsp_backend {
    tsp_conn_t *conn;
    tui_surface_t *surface;
    tui_native_opts_t opts;
    tsp_backend_cfg_t cfg;
    char *id, *title, *role;
    tsp_recon_t *recon;
    bool running, opened, held;
    enum { SURFACE_OPEN, SURFACE_REOPENING, SURFACE_LOST } state;
    int64_t seq, opened_after; /* frames up to `opened_after` went to an earlier surface of this id */
    tsp_ops_t pending;         /* ops of a reconciliation not sent yet, from `start` on */
    size_t start;
    VEC(sent_t) unacked; /* oldest first */
    bool stalled;
    bool sending;
    bool resync;           /* describe the surface again with the next frame */
    int64_t resync_at;     /* when that last happened */
    int64_t resync_due;    /* a loss within the interval waits until then; 0: none */
    bool input_pending;    /* unsent changes echo user input */
    bool routed;           /* input was handled since the last flush... */
    uint64_t route_stamp;  /* ...on this state */
    int routing;           /* handlers being called */
    bool freed;            /* by one of them */
    int wait_ms;           /* until a held frame may go out; -1: nothing is held */
    VEC(sent_sheet_t) sheets; /* what the open surface has */
};

static int64_t clock_ms(const tsp_backend_t *b) { return b->opts.now_ms ? b->opts.now_ms(b->opts.ud) : mono_ms(); }
static bool is_active(const tsp_backend_t *b) { return b->cfg.active(b->cfg.ud); }
static int pane_rows(const tsp_backend_t *b) { return b->opts.rows ? b->opts.rows(b->opts.ud) : 24; }

/* ---------- the reconciler's environment ---------- */

static void env_views(void *ud, tsp_view_t out[TUI_REGIONS]) {
    const tsp_backend_t *b = ud;
    b->cfg.views(b->cfg.ud, out);
}
static tui_node_t *env_focused(void *ud) { return tui_surface_focused(((const tsp_backend_t *)ud)->surface); }
static int env_cols(void *ud) { return tsp_conn_cols(((const tsp_backend_t *)ud)->conn); }
static int env_rows(void *ud) { return pane_rows(ud); }
static bool env_feature(void *ud, const char *name) { return tsp_conn_feature(((const tsp_backend_t *)ud)->conn, name); }

/* ---------- surface messages ---------- */

static void field(sb_t *b, const char *name, const char *val) {
    if (!val) return;
    sb_appendf(b, "%s\"%s\":", b->len > 1 ? "," : "", name);
    json_js_quote_sb(b, val, strlen(val));
}

static void clear_sheets(tsp_backend_t *b) {
    for (size_t i = 0; i < b->sheets.n; i++) {
        free(b->sheets.v[i].name);
        free(b->sheets.v[i].css);
    }
    b->sheets.n = 0;
}

static void open_surface(tsp_backend_t *b, bool adopt) {
    b->opened_after = b->seq;
    b->opened = true;
    if (!adopt) clear_sheets(b);
    sb_t o = SB_INIT;
    sb_putc(&o, '{');
    field(&o, "id", b->id);
    field(&o, "mode", b->cfg.screen ? "screen" : "inline");
    field(&o, "title", b->title);
    field(&o, "role", b->role);
    if (adopt) sb_append(&o, ",\"adopt\":true");
    if (b->cfg.in_place) sb_append(&o, ",\"inline\":true");
    sb_putc(&o, '}');
    tsp_conn_send(b->conn, "o", o.s, o.len);
    sb_free(&o);
}

/* the program stylesheets the surface lacks, ahead of a frame whose `el` nodes use them */
static void send_stylesheets(tsp_backend_t *b) {
    const tsp_sheet_t *all;
    size_t n = tsp_sheets(&all);
    if (!n || !tsp_conn_feature(b->conn, "styles")) return;
    for (size_t i = 0; i < n; i++) {
        size_t at = 0;
        while (at < b->sheets.n && strcmp(b->sheets.v[at].name, all[i].name) != 0) at++;
        if (at < b->sheets.n && strcmp(b->sheets.v[at].css, all[i].css) == 0) continue;
        sb_t s = SB_INIT;
        sb_putc(&s, '{');
        field(&s, "sf", b->id);
        field(&s, "name", all[i].name);
        field(&s, "css", all[i].css);
        sb_putc(&s, '}');
        tsp_conn_send(b->conn, "s", s.s, s.len);
        sb_free(&s);
        if (at == b->sheets.n) vec_push(&b->sheets, ((sent_sheet_t){xstrdup(all[i].name), NULL}));
        free(b->sheets.v[at].css);
        b->sheets.v[at].css = xstrdup(all[i].css);
    }
}

/* ---------- frames ---------- */

static void drop_pending(tsp_backend_t *b) {
    for (size_t i = b->start; i < b->pending.n; i++) tsp_op_free(&b->pending.v[i]);
    vec_free(&b->pending);
    b->start = 0;
}

static void clear_frames(tsp_backend_t *b) {
    drop_pending(b);
    b->unacked.n = 0;
    b->stalled = b->resync = false;
    b->resync_due = 0;
}

static void reopen(tsp_backend_t *b) {
    clear_frames(b);
    tsp_recon_reset(b->recon);
    open_surface(b, false);
}

/* Describe the whole surface again in place: whatever a lost message carried is missing from the terminal's document for
 * good, since later frames only send changes. Losses within the interval wait for its end. */
static void request_resync(tsp_backend_t *b) {
    if (!b->running || !b->opened || b->state != SURFACE_OPEN || b->resync || b->resync_due) return;
    int64_t due = b->resync_at + TSP_RESYNC_INTERVAL_MS;
    /* A dropped chunk sequence can produce several errors: they are coalesced until the frame can actually go out. */
    if (clock_ms(b) < due) b->resync_due = due;
    else b->resync = true;
}

static bool wait_for(tsp_backend_t *b, int64_t ms) {
    b->wait_ms = (int)MAX(ms, 0);
    return false;
}

static bool can_send(tsp_backend_t *b) {
    if (b->resync_due) return false;
    /* an expired ack or an input overdraft cannot make space in the local output queue */
    if (b->opts.backlog && b->opts.backlog(b->opts.ud)) return wait_for(b, BACKLOG_POLL_MS);
    /* let what the terminal evicts because of one batch reach us before the next one of a split reconciliation */
    size_t credits = b->pending.n ? 1 : (size_t)tsp_conn_credits(b->conn);
    if (b->unacked.n < credits) return true;
    int64_t now = clock_ms(b), waited = now - b->unacked.v[0].at;
    if (waited >= TSP_STALLED_ACK_MS) {
        /* it acknowledges what it draws, and draws no hidden pane: that silence is no stall */
        if (!b->stalled && tsp_conn_visible(b->conn)) {
            b->stalled = true;
            LOGW("TSP: terminal stopped acknowledging frames; resetting credits sf=%s unacked=%zu", b->id, b->unacked.n);
        }
        b->unacked.n = 0;
        return true;
    }
    int64_t wait = TSP_STALLED_ACK_MS - waited;
    if (b->input_pending && !b->pending.n && !b->resync) {
        /* An echo counts only young frames against credits + overdraft: the frame that many from the newest decides. */
        size_t back = credits + TSP_INPUT_OVERDRAFT;
        if (b->unacked.n < back) return true;
        int64_t age = now - b->unacked.v[b->unacked.n - back].at;
        if (age >= TSP_INPUT_STALLED_ACK_MS) return true;
        wait = MIN(wait, TSP_INPUT_STALLED_ACK_MS - age);
    }
    return wait_for(b, wait);
}

static void write_frame(tsp_backend_t *b) {
    sb_t f = SB_INIT;
    sb_putc(&f, '{');
    field(&f, "sf", b->id);
    sb_appendf(&f, ",\"s\":%lld,\"ops\":[", (long long)++b->seq);
    size_t first = b->start;
    for (; b->start < b->pending.n; b->start++) {
        size_t len = f.len;
        if (b->start > first) sb_putc(&f, ',');
        tsp_op_write(&f, &b->pending.v[b->start]);
        /* an op is indivisible: an oversized one goes by itself */
        if (b->start > first && f.len + 2 > TSP_MAX_FRAME_BYTES) {
            sb_truncate(&f, len);
            break;
        }
        tsp_op_free(&b->pending.v[b->start]);
    }
    if (b->start == b->pending.n) {
        vec_free(&b->pending);
        b->start = 0;
    }
    sb_append(&f, "]}");
    /* accounted for before it is written: an ack can arrive while it is */
    vec_push(&b->unacked, ((sent_t){b->seq, clock_ms(b)}));
    tsp_conn_send(b->conn, "f", f.s, f.len);
    sb_free(&f);
}

/* sends frames until nothing is left or one must wait; false when none went out */
static bool send_frames(tsp_backend_t *b, bool force) {
    if (b->state == SURFACE_LOST || (b->held && !force)) return false;
    bool active = is_active(b);
    if (!active && !force) return false;
    if (!b->resync && !b->pending.n && (!active || !tsp_recon_dirty(b->recon))) {
        b->input_pending = false; /* input that changed nothing has no echo to send */
        return false;
    }
    if (!force && !can_send(b)) return false;
    if (b->resync) {
        b->resync = false;
        b->resync_at = clock_ms(b);
        LOGW("TSP: the terminal lost a message; describing the surface again sf=%s", b->id);
        drop_pending(b);
        tsp_recon_resync(b->recon);
    }
    int64_t opened_after = b->opened_after;
    bool sent = false, reconciled = false;
    do {
        if (!b->pending.n) {
            reconciled = true;
            strvec_t blobs = {0};
            tsp_recon_frame(b->recon, &b->pending, &blobs);
            /* never waited for: what the terminal is asked about follows its answer */
            if (b->pending.n && blobs.n) tsp_conn_ensure_blobs(b->conn, &blobs);
            strvec_free(&blobs);
            if (!b->pending.n) break;
        }
        send_stylesheets(b);
        write_frame(b);
        sent = true;
    } while (b->opened && b->opened_after == opened_after && !b->resync &&
             (b->pending.n || (force && active && !reconciled && tsp_recon_dirty(b->recon))) && (force || can_send(b)));
    if (!b->pending.n && !tsp_recon_dirty(b->recon)) b->input_pending = false;
    return sent;
}

int tsp_backend_flush(tsp_backend_t *b) {
    if (!b->running || b->sending) return -1;
    b->sending = true;
    if (b->routed && tsp_recon_stamp(b->recon) != b->route_stamp) b->input_pending = true;
    b->routed = false;
    if (b->resync_due && clock_ms(b) >= b->resync_due) {
        b->resync_due = 0;
        request_resync(b);
    }
    b->wait_ms = -1;
    /* a frame can leave something for another: a sheet that turns out to fill the pane, input during a split */
    while (send_frames(b, false)) {}
    b->sending = false;
    if (!b->resync_due) return b->wait_ms;
    int due = (int)MAX(b->resync_due - clock_ms(b), 0);
    return b->wait_ms < 0 ? due : MIN(b->wait_ms, due);
}

/* The terminal evicted settled main blocks. Those of queued ops that name lost nodes go, and insertions whose `before`
 * sibling was lost keep their place before the next one that stays. */
static void forget(tsp_backend_t *b, const strvec_t *ids) {
    bool covered = !is_active(b);
    if (!b->pending.n) {
        tsp_recon_forget(b->recon, ids, covered, NULL);
        return;
    }
    hmap_t gone;
    hmap_init(&gone);
    tsp_recon_forget(b->recon, ids, covered, &gone);
    /* an evicted id the reconciler still holds (a changed settled block queued as del and add) keeps its ops, so the add
     * creates it again */
    for (size_t i = 0; i < ids->n; i++)
        if (!hmap_has(&gone, ids->v[i]) && !tsp_recon_node(b->recon, ids->v[i])) hmap_put(&gone, ids->v[i], NULL);
    size_t end = b->start;
    for (size_t i = b->start; gone.n && i < b->pending.n; i++) {
        tsp_op_t *op = &b->pending.v[i];
        if ((op->id && hmap_has(&gone, op->id)) || (op->parent && hmap_has(&gone, op->parent))) {
            tsp_op_free(op);
            continue;
        }
        if (op->before && hmap_has(&gone, op->before)) {
            const char *next = hmap_get(&gone, op->before);
            char *before = next ? xstrdup(next) : NULL;
            free(op->before);
            op->before = before;
        }
        b->pending.v[end++] = *op;
    }
    if (gone.n) b->pending.n = end;
    if (b->pending.n == b->start) {
        vec_free(&b->pending);
        b->start = 0;
    }
    hmap_free(&gone, free);
}

/* ---------- events ---------- */

static void destroy(tsp_backend_t *b);

/* Whatever a handler changes echoes the input it handled. It may also close the surface it is called from (a page's own
 * close button): the backend then goes once the call returned. */
static uint64_t route_begin(tsp_backend_t *b) {
    b->routing++;
    return tsp_recon_stamp(b->recon);
}

static void route_end(tsp_backend_t *b, uint64_t stamp) {
    if (b->running) {
        uint64_t now = tsp_recon_stamp(b->recon);
        if (now != stamp) b->input_pending = true;
        b->routed = true;
        b->route_stamp = now;
    }
    if (--b->routing == 0 && b->freed) destroy(b);
}

/* a delayed send must still address a live, willing field, not merely a node below one that takes sends */
static bool takes_send(const tui_node_t *n, const json_t *text) {
    const char *kind = tui_node_kind(n);
    if (strcmp(kind, "editor") != 0 && strcmp(kind, "input") != 0) return false;
    const json_t *p = tui_node_props(n);
    if (!json_get_bool(p, "sendable", false) || json_truthy(json_get(p, "readonly")) || json_truthy(json_get(p, "hidden")) ||
        json_get_bool(p, "disabled", false) || !json_is_str(text))
        return false;
    char *trimmed = str_trim(text->u.str.s);
    bool blank = !*trimmed;
    free(trimmed);
    return !blank;
}

static void set_text(tui_event_t *ev, const json_t *text) {
    ev->text = json_is_str(text) ? text->u.str.s : "";
    ev->text_len = json_is_str(text) ? text->u.str.len : 0;
}

/* The terminal's event as the one a node hears; false for one that is not a node's. `*item` and `mods` back it. */
static bool to_ui_event(const tsp_backend_t *b, const tui_node_t *n, const json_t *e, tui_event_t *ev, char **item, strvec_t *mods) {
    const char *what = json_get_str(e, "ev"), *id = json_get_str(e, "id");
    if (strcmp(what, "toggle") == 0) {
        const json_t *open = json_get(e, "open");
        ev->type = TUI_EV_TOGGLE;
        ev->item = json_get_str(e, open ? "item" : "key");
        ev->on = open ? !json_truthy(open) : json_get_bool(e, "collapsed", false);
    } else if (strcmp(what, "select") == 0 || strcmp(what, "activate") == 0) {
        const char *named = json_get_str(e, "item");
        ev->type = *what == 's' ? TUI_EV_SELECT : TUI_EV_ACTIVATE;
        ev->item = *item = tsp_recon_item_key(b->recon, id, named ? named : "");
    } else if (strcmp(what, "range") == 0) {
        ev->type = TUI_EV_RANGE;
        ev->from = json_get_int(e, "from", 0);
        ev->to = json_get_int(e, "to", 0);
    } else if (strcmp(what, "action") == 0) {
        ev->act = json_get_str(e, "act");
        ev->value = json_get_str(e, "value");
        if (ev->value && str_eq(ev->act, "link") && strcmp(tui_node_kind(n), "md") == 0) {
            /* a click on a link of a scheme the `md` claims: the href picked, as the terminal's painter bubbles it */
            *ev = (tui_event_t){.type = TUI_EV_SELECT, .item = ev->value};
            return true;
        }
        json_t *mod;
        json_arr_foreach(json_get(e, "mods"), i, mod) if (json_is_str(mod)) strvec_push(mods, mod->u.str.s);
        ev->type = TUI_EV_ACTION;
        ev->mods = mods;
        ev->has_on = json_is_bool(json_get(e, "checked"));
        ev->on = json_get_bool(e, "checked", false);
    } else if (strcmp(what, "change") == 0) {
        const json_t *text = json_get(e, "text");
        ev->type = text ? TUI_EV_DOC_CHANGE : TUI_EV_CHANGE;
        if (text) set_text(ev, text);
        ev->item = json_get_str(e, "item");
        ev->json = json_get(e, "value");
    } else if (strcmp(what, "comment") == 0) {
        ev->item = json_get_str(e, "comment");
        ev->type = ev->item ? TUI_EV_COMMENT_NOTE : TUI_EV_COMMENT;
        ev->value = json_get_str(e, "note");
        if (!ev->item) {
            set_text(ev, json_get(e, "quote"));
            ev->from = json_get_int(e, "at", 0);
        }
    } else if (strcmp(what, "uncomment") == 0) {
        ev->type = TUI_EV_UNCOMMENT;
        ev->item = json_get_str(e, "comment");
    } else if (strcmp(what, "editing") == 0) {
        ev->type = TUI_EV_EDITING;
        ev->on = json_get_bool(e, "on", false);
    } else if (strcmp(what, "edit") == 0) {
        ev->type = TUI_EV_EDIT;
        ev->from = json_get_int(e, "from", 0);
        ev->to = json_get_int(e, "to", 0);
        ev->cursor = json_get_int(e, "cursor", 0);
        ev->len = json_get_int(e, "len", 0);
        set_text(ev, json_get(e, "text"));
    } else if (strcmp(what, "undo") == 0) {
        ev->type = TUI_EV_UNDO;
    } else if (strcmp(what, "send") == 0) {
        ev->type = TUI_EV_SEND;
        set_text(ev, json_get(e, "text"));
    } else if (strcmp(what, "hold") == 0) {
        ev->type = TUI_EV_HOLD;
        ev->item = json_get_str(e, "key");
        ev->on = json_get_bool(e, "on", false);
    } else if (strcmp(what, "focus") == 0) {
        ev->type = TUI_EV_FOCUS;
    } else {
        return false;
    }
    return true;
}

static bool within(const tui_node_t *n, const tui_node_t *top) {
    for (; n; n = tui_node_parent(n))
        if (n == top) return true;
    return false;
}

/* what keys go to: the focused node, else what the surface names */
static tui_node_t *key_target(const tsp_backend_t *b) {
    tui_node_t *n = tui_surface_focused(b->surface);
    return n ? n : b->cfg.keys(b->cfg.ud);
}

/* An unhandled pointer focus request moves the keys, unless a modal took them meanwhile. Sheets without a modal barrier
 * (docked prefs) still yield them. */
static void take_focus(tsp_backend_t *b, tui_node_t *n) {
    const tui_node_t *modal = key_target(b);
    while (modal && !tui_node_is_modal_overlay(modal)) modal = tui_node_parent(modal);
    if (!modal || within(n, modal)) tui_surface_focus(b->surface, n);
}

static void on_node_event(tsp_backend_t *b, const json_t *e) {
    const char *what = json_get_str(e, "ev"), *id = json_get_str(e, "id");
    if (!id || !str_eq(json_get_str(e, "sf"), b->id) || !is_active(b)) return;
    /* an outside change can rebuild a keyed row before its click arrives in the same read */
    if (tsp_recon_awaits_rebind(b->recon, id)) tsp_backend_flush(b);
    tui_node_t *n = tsp_recon_node(b->recon, id);
    if (!n) {
        LOGD("TSP: event for an unknown node ev=%s id=%s", what, id);
        return;
    }
    if (strcmp(what, "send") == 0 && !takes_send(n, json_get(e, "text"))) return;
    tui_event_t ev = {0};
    char *item = NULL;
    strvec_t mods = {0};
    if (to_ui_event(b, n, e, &ev, &item, &mods)) {
        char *key = tui_node_keypath(n);
        ev.key = key;
        uint64_t stamp = route_begin(b);
        tui_node_ref(n);
        /* a caret move or replacement by the terminal ends a selection made with keys, even when neither changed */
        if ((ev.type == TUI_EV_EDIT || ev.type == TUI_EV_UNDO) && (!strcmp(tui_node_kind(n), "editor") || !strcmp(tui_node_kind(n), "input")))
            tui_field_deselect(n, ev.type == TUI_EV_UNDO ? -1 : ev.len);
        bool taken = tui_node_bubble(n, &ev);
        if (!taken && ev.type == TUI_EV_FOCUS) take_focus(b, n);
        if (!taken && ev.type == TUI_EV_ACTION) LOGD("TSP: unhandled node action sf=%s id=%s act=%s", b->id, id, ev.act ? ev.act : "");
        tui_node_unref(n);
        route_end(b, stamp);
        free(key);
    }
    free(item);
    strvec_free(&mods);
}

static bool is_current(const tsp_backend_t *b, int64_t s) { return b->opened_after < s && s <= b->seq; }

static void on_ack(tsp_backend_t *b, int64_t s) {
    if (!is_current(b, s) || b->state == SURFACE_LOST) return;
    b->state = SURFACE_OPEN;
    size_t acked = 0;
    while (acked < b->unacked.n && b->unacked.v[acked].s <= s) acked++;
    b->unacked.n -= acked;
    memmove(b->unacked.v, b->unacked.v + acked, b->unacked.n * sizeof *b->unacked.v);
    if (b->stalled) LOGD("TSP: terminal acknowledges frames again sf=%s", b->id);
    b->stalled = false;
}

static void on_gone(tsp_backend_t *b, const char *sf, const json_t *ids) {
    if (sf && strcmp(sf, b->id) != 0) return;
    strvec_t names = {0};
    json_t *id;
    json_arr_foreach(ids, i, id) if (json_is_str(id)) strvec_push(&names, id->u.str.s);
    if (strvec_contains(&names, b->id)) {
        b->state = SURFACE_OPEN;
        reopen(b);
    } else if (sf) {
        forget(b, &names);
    }
    strvec_free(&names);
}

static void on_error(tsp_backend_t *b, const char *sf, const json_t *e) {
    /* a message the terminal could not take whole names no surface: it may have been our frame */
    if (!sf) {
        request_resync(b);
        return;
    }
    char *unknown = xasprintf("unknown surface %s", b->id);
    bool lost = strcmp(sf, b->id) == 0 && str_eq(json_get_str(e, "msg"), unknown);
    free(unknown);
    if (!lost || (json_is_num(json_get(e, "s")) && !is_current(b, json_get_int(e, "s", 0)))) return;
    if (b->state == SURFACE_OPEN) {
        LOGD("TSP: terminal does not know the surface; reopening it sf=%s", b->id);
        b->state = SURFACE_REOPENING;
        reopen(b);
    } else if (b->state == SURFACE_REOPENING) {
        LOGW("TSP: surface lost; frames stop until the terminal reports it gone sf=%s", b->id);
        b->state = SURFACE_LOST;
        b->opened = false;
        clear_frames(b);
    }
}

static void on_message(void *ud, const char *verb, const json_t *e) {
    tsp_backend_t *b = ud;
    if (strcmp(verb, "e") != 0) return;
    const char *what = json_get_str(e, "ev"), *sf = json_get_str(e, "sf");
    if (strcmp(what, "ack") == 0) {
        if (!str_eq(sf, b->id)) return;
        on_ack(b, json_get_int(e, "s", 0));
    } else if (strcmp(what, "gone") == 0) {
        on_gone(b, sf, json_get(e, "ids"));
    } else if (strcmp(what, "error") == 0) {
        on_error(b, sf, e);
    } else {
        on_node_event(b, e);
        return;
    }
    tsp_backend_flush(b);
}

/* ---------- keys ---------- */

/* Tern forwards keys raw (it leaves editing to the program): the focused node's widget edits, moves or selects as in a
 * terminal, its events bubbling like the terminal's own. */
static const tui_widget_t *widget_of(const tui_node_t *n) { return n ? tui_widget_for(n) : NULL; }

bool tsp_backend_key(tsp_backend_t *b, const tui_key_t *k) {
    if (!b->running) return false;
    uint64_t stamp = route_begin(b);
    bool taken = tui_node_bubble_key(key_target(b), k);
    if (!taken) {
        tui_node_t *n = key_target(b);
        const tui_widget_t *w = widget_of(n);
        taken = w && w->key && w->key(n, k, b->surface, MAX(1, pane_rows(b) - 2));
    }
    if (!taken && b->opts.on_key) taken = b->opts.on_key(b->opts.ud, k);
    route_end(b, stamp);
    return taken;
}

bool tsp_backend_paste(tsp_backend_t *b, const char *text, size_t len) {
    if (!b->running) return false;
    uint64_t stamp = route_begin(b);
    bool taken = tui_node_bubble_paste(key_target(b), text, len);
    if (!taken) {
        tui_node_t *n = key_target(b);
        const tui_widget_t *w = widget_of(n);
        taken = w && w->paste && w->paste(n, text, len, b->surface);
    }
    route_end(b, stamp);
    return taken;
}

/* ---------- lifecycle ---------- */

tsp_backend_t *tsp_backend_new(tsp_conn_t *conn, tui_surface_t *s, const tui_native_opts_t *opts, const tsp_backend_cfg_t *cfg) {
    static uint64_t next_surface = 1;
    tsp_backend_t *b = xcalloc(1, sizeof *b);
    b->conn = conn;
    b->surface = s;
    b->opts = *opts;
    b->cfg = *cfg;
    b->id = cfg->id ? xstrdup(cfg->id) : xasprintf("s:%llu", (unsigned long long)next_surface++);
    const char *role = cfg->role ? cfg->role : opts->role;
    b->title = opts->title ? xstrdup(opts->title) : NULL;
    b->role = role ? xstrdup(role) : NULL;
    b->resync_at = INT64_MIN / 2;
    b->recon = tsp_recon_new(b->id, &(tsp_recon_env_t){env_views, env_focused, env_cols, env_rows, env_feature, b});
    return b;
}

static void halt(tsp_backend_t *b) {
    b->running = false;
    clear_frames(b);
    tsp_conn_unlisten(b->conn, on_message, b);
}

static void destroy(tsp_backend_t *b) {
    tsp_recon_free(b->recon);
    vec_free(&b->unacked);
    clear_sheets(b);
    vec_free(&b->sheets);
    free(b->id);
    free(b->title);
    free(b->role);
    free(b);
}

void tsp_backend_free(tsp_backend_t *b) {
    if (!b) return;
    if (b->running) halt(b);
    b->freed = true;
    if (!b->routing) destroy(b);
}

void tsp_backend_start(tsp_backend_t *b, bool held) {
    if (b->running) return;
    bool adopt = b->opened && tsp_conn_feature(b->conn, "adopt");
    if (!adopt) tsp_recon_reset(b->recon);
    b->running = true;
    b->held = held;
    b->state = SURFACE_OPEN;
    b->input_pending = b->routed = false;
    tsp_conn_listen(b->conn, on_message, b);
    open_surface(b, adopt);
    tsp_backend_flush(b);
}

void tsp_backend_stop(tsp_backend_t *b, bool keep) {
    if (!b->running) return;
    if (keep) send_frames(b, true); /* a discarded surface needs no final frame */
    if (b->opened) {
        sb_t x = SB_INIT;
        sb_putc(&x, '{');
        field(&x, "id", b->id);
        sb_appendf(&x, ",\"keep\":%s}", keep ? "true" : "false");
        tsp_conn_send(b->conn, "x", x.s, x.len);
        sb_free(&x);
    }
    halt(b);
    if (keep) {
        tsp_recon_drop_live(b->recon);
    } else {
        b->opened = false;
        tsp_recon_reset(b->recon);
    }
}

void tsp_backend_release(tsp_backend_t *b) {
    if (!b->held) return;
    b->held = false;
    tsp_backend_flush(b);
}

void tsp_backend_renew(tsp_backend_t *b) { tsp_recon_renew(b->recon); }
void tsp_backend_restore_evicted(tsp_backend_t *b) { tsp_recon_restore_evicted(b->recon); }
void tsp_backend_redescribe(tsp_backend_t *b, const tui_node_t *n) { tsp_recon_redescribe(b->recon, n); }
const char *tsp_backend_id(const tsp_backend_t *b) { return b->id; }
const char *tsp_backend_role(const tsp_backend_t *b) { return b->role; }
const char *tsp_backend_id_of(const tsp_backend_t *b, const tui_node_t *n) { return tsp_recon_id(b->recon, n); }
