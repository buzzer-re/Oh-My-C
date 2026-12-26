/* login.c - provider sign-in UI shared by the setup wizard and /login (ports of omp
 * overlays/oauth-selector.ts and overlays/login-dialog.ts, v18.14.2): a searchable provider list in a
 * "Select provider to login" panel, then a "Login to <provider>" dialog that shows the authorize URL,
 * instructions (device codes: "Enter code: XXXX-XXXX"), progress, and the flow's prompts (API keys, enterprise
 * domains, regions, OTP codes) while a worker thread runs the provider's login from src/config/auth.c. */
#include "tui/native/backend.h"
#include "ui/overlays.h"
#include "ui/ui.h"

#include "config/auth.h"
#include "config/settings.h"
#include "core/fs.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

static char *S(tui_tc_t slot, const char *s) { return tui_fgs(NULL, slot, s); }

/* ======================================================================================= */
/* login dialog + worker                                                                     */
/* ======================================================================================= */

typedef enum { DI_TEXT, DI_INPUT, DI_URL } ditem_kind_t;

typedef struct {
    ditem_kind_t kind;
    char *text; /* styled text (wrapped at render); "" = Spacer(1); DI_URL: the bare link */
} ditem_t;

struct ui_login {
    ui_t *u;
    char *provider, *name;
    pthread_mutex_t mu;
    VEC(ditem_t) items;
    /* active input */
    bool input_open, input_secret, input_is_code, manual_pending;
    long input_idx;         /* item index of the mounted input field, -1 when none */
    sb_t input;
    char *pasted;           /* handed to the worker (code paste) */
    /* worker prompt (OAuthPrompt) waiting for an answer */
    pthread_cond_t cv;
    bool prompt_waiting;
    char *prompt_answer;
    volatile int abort_flag;
    bool closed;            /* dialog dismissed (cancel or finished) */
    int refcount;
    ui_login_done_fn done;
    void *done_ud;
    /* worker result */
    int rc;
    char *err;
};

static void dpush(ui_login_t *l, ditem_kind_t kind, char *text_owned) {
    ditem_t d = {kind, text_owned};
    vec_push(&l->items, d);
}

static void dspacer(ui_login_t *l) { dpush(l, DI_TEXT, xstrdup("")); }

static void login_release(ui_login_t *l) {
    pthread_mutex_lock(&l->mu);
    int rc = --l->refcount;
    pthread_mutex_unlock(&l->mu);
    if (rc > 0) return;
    for (size_t i = 0; i < l->items.n; i++) free(l->items.v[i].text);
    vec_free(&l->items);
    sb_free(&l->input);
    free(l->pasted);
    free(l->prompt_answer);
    pthread_cond_destroy(&l->cv);
    free(l->provider);
    free(l->name);
    free(l->err);
    pthread_mutex_destroy(&l->mu);
    free(l);
}

static void request(ui_login_t *l) {
    if (l->u && l->u->tui) tui_request_render(l->u->tui);
}

#ifdef _WIN32
/* open.ts windowsOpenerCommand: PowerShell's Start-Process, anchored to %SystemRoot%\System32, with the target in a
 * single-quoted literal inside an -EncodedCommand (UTF-16LE, base64) so no cmd/PowerShell parsing sees its `&`s;
 * spawned hidden with stdio ignored */
static void win_open(const char *target) {
    const char *sr = env_get("SystemRoot");
    if (!sr) sr = env_get("SYSTEMROOT");
    char *abs = xasprintf("%s\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", sr ? sr : "C:\\Windows");
    char *ps = fs_is_file(abs) ? abs : xstrdup("powershell.exe");
    if (ps != abs) free(abs);
    sb_t q = SB_INIT;
    for (const char *p = target; *p; p++) {
        if (*p == '\'') sb_putc(&q, '\'');
        sb_putc(&q, *p);
    }
    char *script = xasprintf("$ErrorActionPreference='Stop';Start-Process '%s'", sb_cstr(&q));
    sb_free(&q);
    /* UTF-8 -> UTF-16LE bytes */
    sb_t u16 = SB_INIT;
    for (size_t i = 0; script[i];) {
        uint32_t cp;
        int k = utf8_decode(script + i, strlen(script + i), &cp);
        i += (size_t)(k > 0 ? k : 1);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            uint16_t hi = (uint16_t)(0xD800 + (cp >> 10)), lo = (uint16_t)(0xDC00 + (cp & 0x3FF));
            sb_putc(&u16, (char)(hi & 0xff)), sb_putc(&u16, (char)(hi >> 8));
            sb_putc(&u16, (char)(lo & 0xff)), sb_putc(&u16, (char)(lo >> 8));
        } else {
            sb_putc(&u16, (char)(cp & 0xff)), sb_putc(&u16, (char)(cp >> 8));
        }
    }
    char *enc = base64_encode(u16.s ? u16.s : "", u16.len);
    char *argv[] = {ps, "-NoProfile", "-NonInteractive", "-EncodedCommand", enc, NULL};
    omc_win_spawn_opts_t so = {.fd_in = -1, .fd_out = -1, .fd_err = -1, .hidden = true};
    omc_win_spawn(argv, &so);
    free(enc);
    sb_free(&u16);
    free(script);
    free(ps);
}
#endif

/* best-effort browser launch (omp ctx.openInBrowser / utils/open.ts openPath) */
void ui_open_in_browser(const char *url) {
    if (env_truthy("OMC_NO_BROWSER")) return;
#ifdef _WIN32
    win_open(url);
#else
    const char *opener = which("xdg-open") ? "xdg-open" : which("open") ? "open" : NULL;
    if (!opener) return;
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) _exit(0); /* double fork: the opener is reparented, never a zombie */
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            dup2(dn, 1);
            dup2(dn, 2);
        }
        execlp(opener, opener, url, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
#endif
}

/* LoginDialogComponent.showAuth */
static void show_auth(ui_login_t *l, const char *url, const char *instructions, const char *launch) {
    for (size_t i = 0; i < l->items.n; i++) free(l->items.v[i].text);
    l->items.n = 0;
    l->input_idx = -1; /* the cleared container no longer mounts the field */
    dspacer(l);
    dpush(l, DI_URL, xstrdup(url));
    /* the click happens in the terminal: Cmd on a Mac terminal, even with omc on another machine (omp: its platform) */
    char *k = ui_key_hint_terminal(ui_terminal_is_mac() ? "super" : "ctrl");
    char *hint = xasprintf("\x1b]8;;%s\x07%s+click to open sign-in page\x1b]8;;\x07", url, k);
    dpush(l, DI_TEXT, S(TUI_TC_DIM, hint));
    free(hint);
    free(k);
    if (launch && strcmp(launch, url)) {
        char *t = xasprintf("Local shortcut (this machine only): %s", launch);
        dpush(l, DI_TEXT, S(TUI_TC_DIM, t));
        free(t);
    }
    if (instructions && *instructions) {
        dspacer(l);
        dpush(l, DI_TEXT, S(TUI_TC_WARNING, instructions));
    }
    if (l->u && l->u->tui) tui_term_copy_osc52(tui_term(l->u->tui), url, strlen(url));
    ui_open_in_browser(url);
}

static void open_input(ui_login_t *l, bool secret, bool code) {
    l->input_open = true;
    l->input_secret = secret;
    l->input_is_code = code;
    sb_clear(&l->input);
    l->input_idx = (long)l->items.n;
    dpush(l, DI_INPUT, xstrdup(""));
}

/* showPrompt: multi-step flows keep prior answers visible ("> value", secrets masked), then the new question */
static void show_prompt(ui_login_t *l, const char *message, const char *placeholder, bool secret) {
    if (l->input_idx >= 0 && (size_t)l->input_idx < l->items.n && l->items.v[l->input_idx].kind == DI_INPUT) {
        char *ans = xasprintf("> %s", l->input_secret ? "********" : sb_cstr(&l->input));
        free(l->items.v[l->input_idx].text);
        l->items.v[l->input_idx].kind = DI_TEXT;
        l->items.v[l->input_idx].text = S(TUI_TC_DIM, ans);
        free(ans);
        l->input_idx = -1;
    }
    dspacer(l);
    dpush(l, DI_TEXT, S(TUI_TC_TEXT, message));
    if (placeholder && *placeholder) {
        char *t = xasprintf("e.g., %s", placeholder);
        dpush(l, DI_TEXT, S(TUI_TC_DIM, t));
        free(t);
    }
    open_input(l, secret, false);
    char *c = ui_editor_key("tui.select.cancel"), *s = ui_editor_key("tui.input.submit");
    char *t = xasprintf("(%s to cancel, %s to submit)", c, s);
    dpush(l, DI_TEXT, S(TUI_TC_DIM, t));
    free(t);
    free(c);
    free(s);
}

/* showManualInput (paste-code providers) */
static void show_manual_input(ui_login_t *l) {
    char *sk = ui_editor_key("tui.input.submit");
    char *p = xasprintf("Paste the authorization code (or full redirect URL), then press %s:", sk);
    dspacer(l);
    dpush(l, DI_TEXT, S(TUI_TC_DIM, p));
    open_input(l, false, true);
    char *c = ui_editor_key("tui.select.cancel");
    char *t = xasprintf("(%s to cancel)", c);
    dpush(l, DI_TEXT, S(TUI_TC_DIM, t));
    free(t);
    free(c);
    free(p);
    free(sk);
}

static const json_t *find_provider(const char *id) {
    json_t *p;
    json_arr_foreach(auth_oauth_providers(), i, p) if (str_eq(json_get_str(p, "id"), id)) return p;
    return NULL;
}

static void on_progress_cb(void *ud, const char *msg) {
    ui_login_t *l = ud;
    pthread_mutex_lock(&l->mu);
    if (!l->closed) {
        dpush(l, DI_TEXT, S(TUI_TC_DIM, msg));
        if (l->manual_pending) { /* onManualCodeInput starts after the first progress report */
            l->manual_pending = false;
            show_manual_input(l);
        }
    }
    pthread_mutex_unlock(&l->mu);
    request(l);
}

static void on_auth_cb(void *ud, const char *url, const char *launch, const char *instructions) {
    ui_login_t *l = ud;
    pthread_mutex_lock(&l->mu);
    if (!l->closed) {
        show_auth(l, url, instructions, launch);
        l->manual_pending = json_get_bool(find_provider(l->provider), "pasteCode", false);
    }
    pthread_mutex_unlock(&l->mu);
    request(l);
}

static char *poll_code_cb(void *ud) {
    ui_login_t *l = ud;
    pthread_mutex_lock(&l->mu);
    char *p = l->pasted;
    l->pasted = NULL;
    pthread_mutex_unlock(&l->mu);
    return p;
}

/* OAuthController.onPrompt: blocks the worker until the dialog submits or closes */
static char *prompt_cb(void *ud, const auth_prompt_t *p) {
    ui_login_t *l = ud;
    pthread_mutex_lock(&l->mu);
    if (l->closed || l->abort_flag) {
        pthread_mutex_unlock(&l->mu);
        return NULL;
    }
    show_prompt(l, p->message, p->placeholder, p->secret);
    free(l->prompt_answer);
    l->prompt_answer = NULL;
    l->prompt_waiting = true;
    pthread_mutex_unlock(&l->mu);
    request(l);
    pthread_mutex_lock(&l->mu);
    while (l->prompt_waiting && !l->closed && !l->abort_flag) pthread_cond_wait(&l->cv, &l->mu);
    char *a = l->prompt_waiting ? NULL : l->prompt_answer;
    l->prompt_answer = NULL;
    l->prompt_waiting = false;
    pthread_mutex_unlock(&l->mu);
    return a;
}

static void wake_worker(ui_login_t *l) {
    pthread_mutex_lock(&l->mu);
    pthread_cond_broadcast(&l->cv);
    pthread_mutex_unlock(&l->mu);
}

static void login_finish_ui(void *ud) {
    ui_login_t *l = ud;
    bool was_closed = l->closed;
    l->closed = true;
    /* refreshAfterLogin: a session with no model adopts a default, preferring the provider just signed in */
    if (l->rc == 0) app_adopt_default_model(l->u->app, l->provider);
    if (!was_closed && l->done) {
        int outcome = l->rc == 0 ? UI_LOGIN_SUCCESS : UI_LOGIN_ERROR;
        l->done(l->done_ud, outcome, l->name, l->err);
    }
    request(l);
    login_release(l);
}

static void *login_worker(void *ud) {
    ui_login_t *l = ud;
    auth_login_hooks_t h = {0};
    h.on_auth = on_auth_cb;
    h.on_progress = on_progress_cb;
    h.poll_code = poll_code_cb;
    h.prompt = prompt_cb;
    h.abort = &l->abort_flag;
    h.ud = l;
    l->rc = auth_login_hooked(l->provider, &h, &l->err);
    /* the new credential may unlock models: refresh before the dialog reports success, as omp does (#5780) */
    if (l->rc == 0) catalog_discover_provider(l->provider);
    tui_post(l->u->tui, login_finish_ui, l);
    return NULL;
}

ui_login_t *ui_login_start(ui_t *u, const char *provider, ui_login_done_fn done, void *ud) {
    const json_t *p = find_provider(provider);
    ui_login_t *l = xcalloc(1, sizeof *l);
    l->u = u;
    l->provider = xstrdup(provider);
    l->name = p ? auth_login_name(p) : xstrdup(provider);
    l->done = done;
    l->done_ud = ud;
    l->refcount = 1; /* owner */
    l->input_idx = -1;
    pthread_mutex_init(&l->mu, NULL);
    pthread_cond_init(&l->cv, NULL);
    if (!json_get_obj(p, "login")) {
        l->rc = -1;
        l->err = xasprintf("%s has no interactive login", l->name);
        l->refcount++;
        tui_post(u->tui, login_finish_ui, l);
        return l;
    }
    l->refcount++; /* worker */
    pthread_t th;
    if (pthread_create(&th, NULL, login_worker, l) != 0) {
        l->rc = -1;
        l->err = xstrdup("cannot start login thread");
        tui_post(u->tui, login_finish_ui, l);
        return l;
    }
    pthread_detach(th);
    return l;
}

void ui_login_free(ui_login_t *l) {
    if (!l) return;
    l->closed = true;
    l->abort_flag = 1;
    wake_worker(l);
    login_release(l);
}

bool ui_login_active(const ui_login_t *l) { return l && !l->closed; }

/* OverlayPanel("Login to <name>"): the transcript in a titled box, the sign-in link under it spanning the full width
 * with nothing around it so a terminal selection copies only the URL (omp 17b9ac2c32). `max` < 0: no row budget;
 * otherwise the prompt through its input is kept ahead of progress and links, and a link never shows in part. */
void ui_login_render(ui_login_t *l, int width, int max, strvec_t *out) {
    if (width < 6 || max == 0) return;
    int inner = width - 4;
    strvec_t body = {0}, links = {0};
    size_t section_start = 0, prompt_start = 0, field_end = 0;
    pthread_mutex_lock(&l->mu);
    for (size_t i = 0; i < l->items.n; i++) {
        ditem_t *d = &l->items.v[i];
        if (d->kind == DI_INPUT) {
            sb_t in = SB_INIT;
            sb_append(&in, "> ");
            const char *v = sb_cstr(&l->input);
            if (l->input_secret) {
                for (const char *p = v; *p; p++)
                    if (((unsigned char)*p & 0xC0) != 0x80) sb_append(&in, "\xe2\x80\xa2");
            } else {
                sb_append(&in, v);
            }
            if (l->input_open) sb_append(&in, TUI_CURSOR_MARKER); /* focused field: hardware cursor */
            strvec_push_own(&body, tui_truncate_to_width(sb_cstr(&in), inner, NULL));
            sb_free(&in);
            prompt_start = section_start;
            field_end = body.n;
        } else if (d->kind == DI_URL) {
            strvec_t rows = {0};
            tui_wrap_text_with_ansi(d->text, width, &rows);
            for (size_t r = 0; r < rows.n; r++) {
                char *ln = xasprintf("\x1b]8;;%s\x07%s\x1b]8;;\x07", d->text, rows.v[r]);
                strvec_push_own(&links, S(TUI_TC_ACCENT, ln));
                free(ln);
            }
            strvec_free(&rows);
        } else if (!*d->text) {
            strvec_push(&body, "");
            section_start = body.n;
        } else {
            ui_push_text(&body, d->text, inner);
        }
    }
    pthread_mutex_unlock(&l->mu);
    size_t from = 0, to = body.n;
    int borders = 2;
    if (max > 0 && (int)(body.n + links.n) + borders > max) {
        int required = field_end ? (int)(field_end - prompt_start) : MIN(1, (int)body.n);
        borders = MIN(borders, MAX(0, max - required));
        if (required + borders + (int)links.n > max) strvec_free(&links);
        int room = max - borders - (int)links.n;
        to = field_end ? MAX(field_end, MIN(body.n, prompt_start + (size_t)MAX(0, room))) : body.n;
        from = (int)to > room ? to - (size_t)MAX(0, room) : 0;
    }
    if (borders == 2) {
        char *title = xasprintf("Login to %s", l->name);
        strvec_push_own(out, ui_box_top(width, title));
        free(title);
    }
    for (size_t i = from; i < to; i++) strvec_push_own(out, ui_box_row(body.v[i], width));
    if (borders >= 1) strvec_push_own(out, ui_box_bottom(width));
    for (size_t i = 0; i < links.n; i++) strvec_push(out, links.v[i]);
    strvec_free(&links);
    strvec_free(&body);
}

bool ui_login_key(ui_login_t *l, const tui_key_t *k) {
    if (l->closed) return false;
    if (tui_kb(k, "tui.select.cancel")) {
        /* LoginDialogComponent#cancel: abort, close; no outcome */
        l->abort_flag = 1;
        l->closed = true;
        wake_worker(l);
        if (l->done) l->done(l->done_ud, UI_LOGIN_CANCELLED, l->name, NULL);
        return true;
    }
    if (!l->input_open) return true;
    const char *txt = tui_key_text(k);
    pthread_mutex_lock(&l->mu);
    if (tui_kb(k, "tui.input.submit")) {
        if (l->input_is_code) {
            free(l->pasted);
            l->pasted = str_trim(sb_cstr(&l->input));
        } else if (l->prompt_waiting) {
            /* prompt answered: the field stays mounted until the next question replaces it */
            free(l->prompt_answer);
            l->prompt_answer = xstrdup(sb_cstr(&l->input));
            l->prompt_waiting = false;
            l->input_open = false;
            pthread_cond_broadcast(&l->cv);
        }
        pthread_mutex_unlock(&l->mu);
        return true;
    }
    if (k->kind == TUI_KEY_PASTE && k->text) sb_append(&l->input, k->text);
    else if (tui_kb(k, "tui.editor.deleteCharBackward")) {
        size_t n = l->input.len;
        while (n > 0 && ((unsigned char)l->input.s[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0) n--;
        sb_truncate(&l->input, n);
    } else if (tui_kb(k, "tui.editor.deleteToLineStart")) sb_clear(&l->input);
    else if (k->kind == TUI_KEY_CHAR && txt && *txt) sb_append(&l->input, txt);
    pthread_mutex_unlock(&l->mu);
    return true;
}

/* ======================================================================================= */
/* /login and /logout (selector in the editor slot, then the dialog)                         */
/* ======================================================================================= */

typedef struct {
    tui_component_t base;
    ui_t *u;
    ui_oauth_sel_t *sel;
    ui_login_t *login;
    bool logout;
    char *reopen_hub; /* provider whose Models hub entry reopens after a successful login */
} login_view_t;

static void login_view_render(tui_component_t *c, int width, strvec_t *out) {
    login_view_t *v = (login_view_t *)c;
    if (v->login) ui_login_render(v->login, width, -1, out);
    else ui_oauth_sel_render(v->sel, width, out);
}

typedef struct {
    ui_t *u;
    char *msg;
    const char *level;
    char *follow_ups; /* styled loginFollowUps rows (warning runs set apart by a blank row), or NULL */
    char *reopen;     /* reopen the Models hub on this provider */
} login_close_t;

static void login_view_close_cb(void *ud) {
    login_close_t *c = ud;
    ui_close_selector(c->u); /* destroys the view (and frees the login) */
    if (c->msg) add_notice(c->u, c->level, c->msg);
    if (c->follow_ups) add_styled_notice(c->u, c->follow_ups);
    if (c->reopen) ui_overlay_model_provider(c->u, c->reopen);
    free(c->reopen);
    free(c->follow_ups);
    free(c->msg);
    free(c);
}

/* outcomeLinesView over loginFollowUps: a run of `warning` lines forms its own paragraph */
static char *login_follow_up_rows(const char *provider) {
    char *cmd = xasprintf("/login %s", provider);
    json_t *fu = auth_login_follow_ups(provider, cmd), *f;
    free(cmd);
    sb_t b = SB_INIT;
    bool prev_warn = false; /* the success line before them is not a warning */
    json_arr_foreach(fu, i, f) {
        bool warn = str_eq(json_get_str(f, "tone"), "warning");
        if (i > 0) sb_putc(&b, '\n');
        if (warn != prev_warn) sb_putc(&b, '\n');
        char *t = S(warn ? TUI_TC_WARNING : TUI_TC_DIM, json_get_str(f, "text"));
        sb_append(&b, t);
        free(t);
        prev_warn = warn;
    }
    json_free(fu);
    return b.len ? sb_detach(&b) : (sb_free(&b), NULL);
}

static void login_view_done(void *ud, int outcome, const char *name, const char *err) {
    login_view_t *v = ud;
    ui_t *u = v->u;
    char *msg = NULL;
    const char *level = "info";
    if (outcome == UI_LOGIN_SUCCESS) {
        char *path = omc_agent_path("auth.json");
        const char *provider = v->login ? v->login->provider : NULL;
        msg = xasprintf("Logged in to %s. Credentials saved to %s", provider ? catalog_provider_display_name(provider) : name, path);
        free(path);
    } else if (outcome == UI_LOGIN_ERROR) {
        msg = xasprintf("Login failed: %s", err ? err : "unknown error");
        level = "error";
    } else {
        msg = xstrdup("Login cancelled"); /* dialog onComplete -> showStatus, replacing "Logging in to ..." */
    }
    /* close on the next loop turn: we may be inside the view's own key handler */
    login_close_t *c = xcalloc(1, sizeof *c);
    c->u = u;
    c->msg = msg;
    c->level = level;
    if (outcome == UI_LOGIN_SUCCESS && v->login) c->follow_ups = login_follow_up_rows(v->login->provider);
    if (outcome == UI_LOGIN_SUCCESS && v->reopen_hub) c->reopen = xstrdup(v->reopen_hub);
    tui_post(u->tui, login_view_close_cb, c);
}

/* what the provider list came to (UI_SEL_*); may destroy the view */
static void login_selected(login_view_t *v, int r, const char *picked) {
    if (r == UI_SEL_CANCEL) {
        ui_close_selector(v->u);
        return;
    }
    if (r == UI_SEL_PICK && picked) {
        if (v->logout) {
            char *id = xstrdup(picked);
            ui_t *u = v->u;
            ui_close_selector(u);
            if (auth_logout(id) == 0) {
                char *m = xasprintf("Logged out of %s", id);
                add_notice(u, "info", m);
                free(m);
            } else {
                add_notice(u, "error", "Logout failed");
            }
            free(id);
            return;
        }
        char *st = xasprintf("Logging in to %s\xe2\x80\xa6", picked); /* omp showStatus before the dialog */
        add_notice(v->u, "info", st);
        free(st);
        v->login = ui_login_start(v->u, picked, login_view_done, v);
    }
    tui_component_request_render(&v->base);
}

static bool login_view_key(tui_component_t *c, const tui_key_t *k) {
    login_view_t *v = (login_view_t *)c;
    if (v->login) {
        ui_login_key(v->login, k);
        tui_component_request_render(c);
        return true;
    }
    const char *picked = NULL;
    int r = ui_oauth_sel_key(v->sel, k, &picked);
    login_selected(v, r, picked);
    return true;
}

static bool login_view_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    login_view_t *v = ud;
    const char *picked = NULL;
    (void)n;
    if (v->login) return false;
    int r = ui_oauth_sel_event(v->sel, ev, &picked);
    if (r == UI_SEL_IGNORED) return false;
    login_selected(v, r, picked);
    return true;
}

/* natively the provider list is a sheet */
static tui_node_t *login_view_describe(tui_component_t *c) {
    login_view_t *v = (login_view_t *)c;
    return v->login || !tui_native_rendering() ? NULL : ui_oauth_sel_describe(v->sel, c, login_view_event);
}

static void login_view_destroy(tui_component_t *c) {
    login_view_t *v = (login_view_t *)c;
    if (v->login) {
        v->login->done = NULL;
        ui_login_free(v->login);
    }
    ui_oauth_sel_free(v->sel);
    free(v->reopen_hub);
    free(v);
}

static const tui_component_vt LOGIN_VIEW_VT = {"login", login_view_render, login_view_key, NULL, login_view_destroy};

void ui_overlay_login(ui_t *u, bool logout) {
    login_view_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &LOGIN_VIEW_VT);
    v->u = u;
    v->logout = logout;
    v->base.describe = login_view_describe;
    v->sel = ui_oauth_sel_new(logout);
    ui_show_selector(u, &v->base, &v->base);
}

/* omp #loginThenReopenModelHub: that provider's login dialog in the editor slot; a successful login
 * reopens the Models hub on the provider */
void ui_overlay_login_provider(ui_t *u, const char *provider, bool reopen_hub) {
    login_view_t *v = xcalloc(1, sizeof *v);
    tui_component_init(&v->base, &LOGIN_VIEW_VT);
    v->u = u;
    v->sel = ui_oauth_sel_new(false);
    if (reopen_hub) v->reopen_hub = xstrdup(provider);
    char *st = xasprintf("Logging in to %s\xe2\x80\xa6", provider);
    add_notice(u, "info", st);
    free(st);
    v->login = ui_login_start(u, provider, login_view_done, v);
    ui_show_selector(u, &v->base, &v->base);
}
