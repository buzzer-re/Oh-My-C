/* todo + ask tools */
#include "tools.h"

#include <ctype.h>

#include "coding/agents.h"
#include "config/settings.h"
#include "prompt/template.h"
#include "text/htmlform.h"
#include "tui/symbols.h"

/* ---------- todo (port of omp tools/todo.ts) ---------- */

static bool is_open(const char *st) { return str_eq(st, "pending") || str_eq(st, "in_progress"); }
static bool is_closed(const char *st) { return str_eq(st, "completed") || str_eq(st, "abandoned"); }

static json_t *new_task(const char *content) {
    json_t *t = json_obj();
    json_set_str(t, "content", content);
    json_set_str(t, "status", "pending");
    return t;
}

static json_t *find_task(json_t *phases, const char *content, json_t **phase_out) {
    json_t *p, *t;
    json_arr_foreach(phases, i, p) {
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            if (str_eq(json_get_str(t, "content"), content)) {
                if (phase_out) *phase_out = p;
                return t;
            }
        }
    }
    return NULL;
}

static json_t *find_phase(json_t *phases, const char *name) {
    json_t *p;
    json_arr_foreach(phases, i, p) if (str_eq(json_get_str(p, "name"), name)) return p;
    return NULL;
}

/* taskNotFoundHint: one hint per failed lookup batch, saying `task` takes exact task text (never an index or ID) and
 * quoting the first open labels so the model can retry without a `view` round trip (omp 2847f53b50, #20822) */
#define NOT_FOUND_LABEL_LIMIT 5

static bool index_or_id(const char *s) { /* ^(?:task-)?\d+$ */
    if (!strncmp(s, "task-", 5)) s += 5;
    if (!*s) return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9') return false;
    return true;
}

static char *not_found_hint(json_t *phases, const strvec_t *missing) {
    size_t total = 0, open = 0;
    sb_t shown = SB_INIT;
    json_t *p, *t;
    json_arr_foreach(phases, i, p) json_arr_foreach(json_get(p, "tasks"), k, t) {
        total++;
        const char *st = json_get_str(t, "status");
        if (!str_eq(st, "pending") && !str_eq(st, "in_progress")) continue;
        if (open++ < NOT_FOUND_LABEL_LIMIT) {
            char *q = json_quote(json_get_str(t, "content") ? json_get_str(t, "content") : "");
            sb_appendf(&shown, "%s%s", shown.len ? ", " : "", q);
            free(q);
        }
    }
    if (!total) {
        sb_free(&shown);
        return xstrdup("The todo list is empty — was it replaced or not yet created?");
    }
    bool by_index = false;
    for (size_t i = 0; i < missing->n; i++) by_index |= index_or_id(missing->v[i]);
    const char *lead = by_index ? "Tasks are referenced by their exact text, not by index or ID (task-1)."
                                : "`task` must be a task's exact text.";
    char *r;
    if (!open) r = xasprintf("%s No open tasks remain; use view to list all tasks.", lead);
    else if (open > NOT_FOUND_LABEL_LIMIT)
        r = xasprintf("%s Open tasks: %s (+%zu more; use view)", lead, sb_cstr(&shown), open - NOT_FOUND_LABEL_LIMIT);
    else r = xasprintf("%s Open tasks: %s", lead, sb_cstr(&shown));
    sb_free(&shown);
    return r;
}

/* one lookup of resolveTasksOrError: records "Task … not found" and the content in *missing */
static json_t *resolve_task(json_t *phases, const char *content, strvec_t *errs, json_t **phase_out, strvec_t *missing) {
    json_t *t = find_task(phases, content, phase_out);
    if (!t) {
        strvec_push_own(errs, xasprintf("Task \"%s\" not found", content));
        strvec_push(missing, content);
    }
    return t;
}

/* the batch's closing hint (resolveTasksOrError) */
static void finish_lookups(json_t *phases, strvec_t *missing, strvec_t *errs) {
    if (missing->n) strvec_push_own(errs, not_found_hint(phases, missing));
    strvec_free(missing);
}

/* resolvePhaseOrError */
static json_t *resolve_phase(json_t *phases, const char *name, strvec_t *errs) {
    if (!name || !*name) {
        strvec_push(errs, "Missing phase name");
        return NULL;
    }
    json_t *p = find_phase(phases, name);
    if (!p) strvec_push_own(errs, xasprintf("Phase \"%s\" not found", name));
    return p;
}

/* namedTaskContents: the tasks `done`/`drop`/`rm` name: `task`, else `items` (the list models pass alongside) */
static void named_task_contents(json_t *phases, const json_t *args, strvec_t *out) {
    todo_task_targets(phases, json_get(args, "task"), out);
    if (out->n) return;
    json_t *it;
    json_arr_foreach(json_get_arr(args, "items"), i, it) if (json_is_str(it)) strvec_push(out, json_sv(it));
}

/* getTaskTargets: borrowed task objects */
typedef VEC(json_t *) jvec_t;

static void task_targets(json_t *phases, const json_t *args, const char *op, const char *phase, strvec_t *errs, jvec_t *out) {
    strvec_t contents = {0};
    named_task_contents(phases, args, &contents);
    if (contents.n) {
        strvec_t missing = {0};
        for (size_t i = 0; i < contents.n; i++) {
            json_t *t = resolve_task(phases, contents.v[i], errs, NULL, &missing);
            if (t) vec_push(out, t);
        }
        finish_lookups(phases, &missing, errs);
        strvec_free(&contents);
        return;
    }
    json_t *p, *t;
    if (phase && *phase) {
        p = resolve_phase(phases, phase, errs);
        if (p) json_arr_foreach(json_get(p, "tasks"), k, t) vec_push(out, t);
        return;
    }
    UNUSED(t);
    strvec_push_own(errs, xasprintf("%s needs a task, items or a phase", op));
}

/* normalizeInProgressTask: one in_progress task, else the first pending one */
static void normalize(json_t *phases) {
    json_t *p, *t, *first_active = NULL, *first_pending = NULL;
    json_arr_foreach(phases, i, p) {
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            if (str_eq(st, "in_progress")) {
                if (!first_active) first_active = t;
                else json_set_str(t, "status", "pending");
            } else if (str_eq(st, "pending") && !first_pending) {
                first_pending = t;
            }
        }
    }
    if (!first_active && first_pending) json_set_str(first_pending, "status", "in_progress");
}

#define INIT_SHAPE_HINT "init wants list: [{\"phase\": \"Name\", \"items\": [\"task\", ...]}] or flat items: [\"task\", ...] (JSON arrays, not strings)"
#define APPEND_SHAPE_HINT "append wants items: [\"task\", ...] and optional phase: \"Name\" (one phase per call)"

/* isEncodedContainer: a task entry that is a JSON object/array rather than text (argument repair stringifies a phase
 * object passed in `items`): stored as a label it would be unaddressable */
static bool encoded_container(const char *c) {
    while (isspace((unsigned char)*c)) c++;
    if (*c != '{' && *c != '[') return false;
    json_t *j = json_parse_str(c);
    bool r = j && (json_is_obj(j) || json_is_arr(j));
    json_free(j);
    return r;
}

/* rejectNonTextTasks (omp 1c479ebe85): whether any entry of `items` is one */
static bool reject_non_text(const json_t *items, const char *shape_hint, strvec_t *errs) {
    bool rejected = false;
    const json_t *it;
    json_arr_foreach(items, i, it) {
        const char *c = json_sv(it);
        if (!c || !encoded_container(c)) continue;
        size_t cut = 0, cps = 0;
        while (c[cut] && cps < 80) {
            uint32_t cp;
            cut += (size_t)utf8_decode(c + cut, strlen(c + cut), &cp);
            cps++;
        }
        char *preview = c[cut] ? xasprintf("%.*s\xe2\x80\xa6", (int)cut, c) : xstrdup(c);
        strvec_push_own(errs, xasprintf("Task entries must be plain strings, got %s; %s", preview, shape_hint));
        free(preview);
        rejected = true;
    }
    return rejected;
}

static json_t *init_phases(const json_t *args, strvec_t *errs) {
    json_t *items = json_get_arr(args, "items"), *list = json_get_arr(args, "list");
    const char *phase = json_get_str(args, "phase");
    json_t *flat = NULL;
    if (json_len(items)) {
        flat = json_arr();
        json_t *e = json_obj();
        if (phase) json_set_str(e, "phase", phase);
        json_set(e, "items", json_clone(items));
        json_push(flat, e);
    }
    const json_t *use = json_len(list) ? list : flat ? flat : list;
    json_t *out = json_arr();
    if (!use) {
        strvec_push(errs, "Missing list for init operation; " INIT_SHAPE_HINT);
        return out;
    }
    strvec_t seen_ph = {0}, seen_t = {0};
    json_t *e, *it;
    json_arr_foreach(use, i, e) {
        if (reject_non_text(json_get_arr(e, "items"), INIT_SHAPE_HINT, errs)) continue;
        /* an empty phase name cannot be explicitly targeted, so it gets the default */
        const char *nm = json_get_str(e, "phase");
        if (!nm || !*nm) nm = "Tasks";
        bool dup = false;
        for (size_t k = 0; k < seen_ph.n; k++) dup |= !strcmp(seen_ph.v[k], nm);
        if (dup) strvec_push_own(errs, xasprintf("Duplicate phase \"%s\" in init list", nm));
        strvec_push(&seen_ph, nm);
        json_t *p = json_obj(), *tasks = json_arr();
        json_set_str(p, "name", nm);
        json_arr_foreach(json_get_arr(e, "items"), k, it) {
            const char *c = json_sv(it);
            if (!c) continue;
            bool d2 = false;
            for (size_t m = 0; m < seen_t.n; m++) d2 |= !strcmp(seen_t.v[m], c);
            if (d2) strvec_push_own(errs, xasprintf("Duplicate task \"%s\" in init list", c));
            strvec_push(&seen_t, c);
            json_push(tasks, new_task(c));
        }
        json_set(p, "tasks", tasks);
        json_push(out, p);
    }
    strvec_free(&seen_ph);
    strvec_free(&seen_t);
    json_free(flat);
    return out;
}

static void append_items(json_t *phases, const json_t *args, strvec_t *errs) {
    const char *phase = json_get_str(args, "phase");
    json_t *items = json_get_arr(args, "items"), *it;
    /* a blank `phase` is how schema-filling models spell "omitted": both pick the default phase (omp 6b7b973a90) */
    if (phase && !phase[strspn(phase, " \t\r\n\f\v")]) phase = NULL;
    if (!json_len(items)) {
        strvec_push(errs, "Missing items for append operation");
        return;
    }
    if (reject_non_text(items, APPEND_SHAPE_HINT, errs)) return;
    strvec_t seen = {0};
    bool dup = false;
    json_arr_foreach(items, i, it) {
        const char *c = json_sv(it);
        if (!c) continue;
        bool d = find_task(phases, c, NULL) != NULL;
        for (size_t k = 0; k < seen.n; k++) d |= !strcmp(seen.v[k], c);
        if (d) {
            strvec_push_own(errs, xasprintf("Task \"%s\" already exists", c));
            dup = true;
        }
        strvec_push(&seen, c);
    }
    strvec_free(&seen);
    if (dup) return;
    /* an omitted phase: the in-progress task's, else the first pending task's, else the last phase, else `Tasks` */
    if (!phase) {
        json_t *active = NULL, *first_pending = NULL, *q, *t;
        json_arr_foreach(phases, i, q) {
            json_arr_foreach(json_get(q, "tasks"), k, t) {
                const char *st = json_get_str(t, "status");
                if (!active && str_eq(st, "in_progress")) active = q;
                if (!first_pending && str_eq(st, "pending")) first_pending = q;
            }
        }
        json_t *sel = active ? active : first_pending ? first_pending : json_len(phases) ? json_at(phases, json_len(phases) - 1) : NULL;
        phase = sel ? json_get_str(sel, "name") : NULL;
        if (!phase) phase = "Tasks";
    }
    json_t *p = find_phase(phases, phase);
    if (!p) {
        p = json_obj();
        json_set_str(p, "name", phase);
        json_set(p, "tasks", json_arr());
        json_push(phases, p);
    }
    json_arr_foreach(items, i, it) if (json_sv(it)) json_push(json_get(p, "tasks"), new_task(json_sv(it)));
}

static void remove_tasks(json_t *phases, const json_t *args, strvec_t *errs) {
    const char *phase = json_get_str(args, "phase");
    json_t *p;
    strvec_t contents = {0};
    named_task_contents(phases, args, &contents);
    if (contents.n) {
        strvec_t missing = {0};
        for (size_t c = 0; c < contents.n; c++) {
            json_t *owner = NULL;
            json_t *t = resolve_task(phases, contents.v[c], errs, &owner, &missing);
            if (!t) continue;
            json_t *tasks = json_get(owner, "tasks");
            for (size_t k = 0; k < json_len(tasks); k++)
                if (json_at(tasks, k) == t) {
                    json_free(json_arr_remove(tasks, k));
                    break;
                }
        }
        finish_lookups(phases, &missing, errs);
        strvec_free(&contents);
        return;
    }
    if (phase && *phase) {
        p = resolve_phase(phases, phase, errs);
        if (p) json_set(p, "tasks", json_arr());
        return;
    }
    strvec_push(errs, "rm needs a task, items or a phase");
}

/* applyEntry; returns the (possibly replaced) phases */
static json_t *apply_entry(json_t *phases, const char *op, const json_t *args, strvec_t *errs) {
    const json_t *task_arg = json_get(args, "task");
    const char *phase = json_get_str(args, "phase");
    jvec_t targets = {0};
    if (!strcmp(op, "init")) {
        json_free(phases);
        return init_phases(args, errs);
    } else if (!strcmp(op, "start")) {
        strvec_t contents = {0};
        todo_task_targets(phases, task_arg, &contents);
        json_t *t = NULL;
        if (contents.n > 1) strvec_push(errs, "start takes a single task: only one task can be in progress");
        else if (!contents.n || !*contents.v[0]) strvec_push(errs, "Missing task content");
        else {
            strvec_t missing = {0};
            t = resolve_task(phases, contents.v[0], errs, NULL, &missing);
            finish_lookups(phases, &missing, errs);
        }
        strvec_free(&contents);
        if (t) {
            json_t *p, *x;
            json_arr_foreach(phases, i, p) json_arr_foreach(json_get(p, "tasks"), k, x) {
                if (x != t && str_eq(json_get_str(x, "status"), "in_progress")) json_set_str(x, "status", "pending");
            }
            json_set_str(t, "status", "in_progress");
        }
    } else if (!strcmp(op, "done") || !strcmp(op, "drop")) {
        task_targets(phases, args, op, phase, errs, &targets);
        for (size_t i = 0; i < targets.n; i++) json_set_str(targets.v[i], "status", op[1] == 'o' ? "completed" : "abandoned");
    } else if (!strcmp(op, "rm")) {
        remove_tasks(phases, args, errs);
    } else if (!strcmp(op, "append")) {
        append_items(phases, args, errs);
    }
    vec_free(&targets);
    return phases;
}

/* ---------- /todo helpers (applyOpsToPhases, Markdown round-trip) ---------- */

json_t *todo_apply_op(const json_t *phases, const char *op, const json_t *args, strvec_t *errors) {
    json_t *next = json_is_arr(phases) ? json_clone(phases) : json_arr();
    next = apply_entry(next, op, args, errors);
    normalize(next);
    return next;
}

static const char *status_marker(const char *st) {
    if (str_eq(st, "in_progress")) return "/";
    if (str_eq(st, "completed")) return "x";
    if (str_eq(st, "abandoned")) return "-";
    return " ";
}

static bool is_sp(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }

/* a task line continues on lines indented by this (omp 3e2bb05b17) */
#define TODO_CONTINUATION_INDENT "  "

/* a continuation line whose text after its indent starts like a heading or list item (or is blank) gets a `\` there:
 * /^(\s*)(?=[#*+\\-]|$)/ -> "$1\\" */
static void push_continuation(sb_t *b, const char *line, size_t len) {
    size_t ws = 0;
    while (ws < len && is_sp(line[ws])) ws++;
    sb_append(b, TODO_CONTINUATION_INDENT);
    sb_appendn(b, line, ws);
    if (ws == len || strchr("#*+\\-", line[ws])) sb_putc(b, '\\');
    sb_appendn(b, line + ws, len - ws);
    sb_putc(b, '\n');
}

char *todo_phases_to_markdown(const json_t *phases) {
    if (!json_len(phases)) return xstrdup("# Todos\n");
    sb_t b = SB_INIT;
    json_t *p, *t;
    json_arr_foreach(phases, i, p) {
        if (i) sb_putc(&b, '\n');
        sb_appendf(&b, "# %s\n", json_get_str(p, "name") ? json_get_str(p, "name") : "");
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            const char *c = json_get_str(t, "content") ? json_get_str(t, "content") : "";
            const char *nl = strchr(c, '\n');
            sb_appendf(&b, "- [%s] %.*s\n", status_marker(st), (int)(nl ? (size_t)(nl - c) : strlen(c)), c);
            while (nl) {
                const char *line = nl + 1;
                nl = strchr(line, '\n');
                push_continuation(&b, line, nl ? (size_t)(nl - line) : strlen(line));
            }
        }
    }
    return sb_detach(&b);
}

/* TODO_HEADING_PATTERN ^#{1,6}\s+(.+?)\s*$ on a trimmed line: the name (owned) or NULL */
static char *todo_heading(const char *tr) {
    size_t h = 0;
    while (tr[h] == '#') h++;
    if (h < 1 || h > 6 || !is_sp(tr[h])) return NULL;
    char *name = str_trim(tr + h);
    if (*name) return name;
    free(name);
    return NULL;
}

/* TODO_CHECKBOX_PATTERN ^[-*+]\s*\\?\[(.?)\\?\](?:\s(.*))?$ (dotall): the marker (0 or 1 code point) and the text after
 * the first whitespace (NULL when the line ends at the bracket) */
static bool todo_checkbox(const char *s, char marker[8], const char **rest) {
    if (*s != '-' && *s != '*' && *s != '+') return false;
    s++;
    while (is_sp(*s)) s++;
    if (*s == '\\') s++;
    if (*s != '[') return false;
    s++;
    size_t ml = 0;
    if (*s) {
        uint32_t cp;
        ml = (size_t)utf8_decode(s, strlen(s), &cp);
    }
    /* (.?) is greedy: one code point first, then none */
    for (int take = ml ? 1 : 0; take >= 0; take--) {
        const char *q = s + (take ? ml : 0);
        if (*q == '\\') q++;
        if (*q != ']') continue;
        q++;
        if (*q && !is_sp(*q)) continue;
        snprintf(marker, 8, "%.*s", (int)(take ? ml : 0), s);
        *rest = *q ? q + 1 : NULL;
        return true;
    }
    return false;
}

json_t *todo_markdown_to_phases(const char *md, strvec_t *errors) {
    json_t *phases = json_arr(), *cur = NULL;
    strvec_t lines = str_split_lines(md, strlen(md));
    for (size_t ln = 0; ln < lines.n; ln++) {
        char *tr = str_trim(lines.v[ln]);
        if (!*tr) {
            free(tr);
            continue;
        }
        char *name = todo_heading(tr);
        if (name) {
            cur = json_obj();
            json_set_str(cur, "name", name);
            json_set(cur, "tasks", json_arr());
            json_push(phases, cur);
            free(name);
            free(tr);
            continue;
        }
        const char *start = lines.v[ln];
        while (is_sp(*start)) start++;
        char marker[8] = "";
        const char *rest = NULL;
        size_t task_line = ln + 1;
        if (!todo_checkbox(start, marker, &rest)) {
            strvec_push_own(errors, xasprintf("Line %zu: unrecognized syntax \"%s\"", task_line, tr));
            free(tr);
            continue;
        }
        /* the lines indented by TODO_CONTINUATION_INDENT continue the task; a blank one, an indented heading or checkbox
         * ends it */
        strvec_t parts = {0};
        strvec_push(&parts, rest ? rest : "");
        while (ln + 1 < lines.n && str_starts(lines.v[ln + 1], TODO_CONTINUATION_INDENT)) {
            const char *line = lines.v[ln + 1] + strlen(TODO_CONTINUATION_INDENT);
            char *tl = str_trim(line);
            char mk[8];
            const char *rs;
            char *hd = *tl ? todo_heading(tl) : NULL;
            bool stop = !*tl || hd || todo_checkbox(tl, mk, &rs);
            free(hd);
            free(tl);
            if (stop) break;
            /* /^(\s*)\\(?=[#*+\\-]|$)/ -> "$1" */
            size_t ws = 0;
            while (is_sp(line[ws])) ws++;
            if (line[ws] == '\\' && (!line[ws + 1] || strchr("#*+\\-", line[ws + 1])))
                strvec_push_own(&parts, xasprintf("%.*s%s", (int)ws, line, line + ws + 1));
            else strvec_push(&parts, line);
            ln++;
        }
        char *content = parts.n == 1 ? str_trim(parts.v[0]) : strvec_join(&parts, "\n");
        strvec_free(&parts);
        if (!*content) {
            strvec_push_own(errors, xasprintf("Line %zu: unrecognized syntax \"%s\"", task_line, tr));
            free(content);
            free(tr);
            continue;
        }
        if (!cur) {
            cur = json_obj();
            json_set_str(cur, "name", "Todos");
            json_set(cur, "tasks", json_arr());
            json_push(phases, cur);
        }
        const char *st = !strcmp(marker, " ") || !*marker ? "pending"
                         : !strcmp(marker, "x") || !strcmp(marker, "X") ? "completed"
                         : !strcmp(marker, "/") || !strcmp(marker, ">") ? "in_progress"
                         : !strcmp(marker, "-") || !strcmp(marker, "~") ? "abandoned" : NULL;
        if (!st) {
            strvec_push_own(errors, xasprintf("Line %zu: unknown status marker \"[%s]\" (use [ ], [x], [/], [-])", task_line, marker));
            free(content);
            free(tr);
            continue;
        }
        json_t *t = json_obj();
        json_set_str(t, "content", content);
        json_set_str(t, "status", st);
        json_push(json_get(cur, "tasks"), t);
        free(content);
        free(tr);
    }
    strvec_free(&lines);
    normalize(phases);
    return phases;
}

static char *format_summary(json_t *phases, strvec_t *errors, bool readonly) {
    size_t total = 0, closed = 0, open = 0;
    json_t *p, *t;
    json_arr_foreach(phases, i, p) {
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            total++;
            if (is_closed(st)) closed++;
            if (is_open(st)) open++;
        }
    }
    char *errs = errors->n ? strvec_join(errors, "; ") : NULL;
    sb_t b = SB_INIT;
    if (!total) {
        if (errs) sb_appendf(&b, "Errors: %s", errs);
        else sb_append(&b, readonly ? "Todo list is empty." : "Todo list cleared.");
        free(errs);
        return sb_detach(&b);
    }
    if (errs) sb_appendf(&b, "Errors: %s\n", errs);
    free(errs);
    if (!open) sb_append(&b, "Remaining items: none.\n");
    else {
        sb_appendf(&b, "Remaining items (%zu):\n", open);
        json_arr_foreach(phases, i, p) {
            json_arr_foreach(json_get(p, "tasks"), k, t) {
                if (is_open(json_get_str(t, "status")))
                    sb_appendf(&b, "  - %s [%s] (%s)\n", json_get_str(t, "content"), json_get_str(t, "status"),
                               json_get_str(p, "name"));
            }
        }
    }
    /* the active phase holds the in-progress task (`start` can pick one in any phase); without one, the earliest
     * phase with open work */
    size_t nph = json_len(phases), cur = SIZE_MAX;
    json_arr_foreach(phases, i, p) {
        if (cur != SIZE_MAX) break;
        json_arr_foreach(json_get(p, "tasks"), k, t) if (str_eq(json_get_str(t, "status"), "in_progress")) cur = i;
    }
    json_arr_foreach(phases, i, p) {
        if (cur != SIZE_MAX) break;
        json_arr_foreach(json_get(p, "tasks"), k, t) if (str_eq(json_get_str(t, "status"), "pending")) cur = i;
    }
    if (cur == SIZE_MAX) cur = nph - 1;
    json_t *cp = json_at(phases, cur);
    size_t cdone = 0;
    json_arr_foreach(json_get(cp, "tasks"), k, t) if (is_closed(json_get_str(t, "status"))) cdone++;
    bool ahead = false;
    for (size_t i = cur + 1; i < nph; i++)
        json_arr_foreach(json_get(json_at(phases, i), "tasks"), k, t) if (is_closed(json_get_str(t, "status"))) ahead = true;
    sb_appendf(&b, "Overall: %zu/%zu done, %zu open.\n", closed, total, open);
    sb_appendf(&b, "Active phase %zu/%zu \"%s\" (%zu/%zu)%s\n", cur + 1, nph, json_get_str(cp, "name"), cdone,
               json_len(json_get(cp, "tasks")),
               ahead ? " — the in-progress pointer auto-advances to the earliest open task "
                       "on each completion, so it can sit behind out-of-order work (nothing was un-completed)."
                     : ".");
    json_arr_foreach(phases, i, p) {
        sb_appendf(&b, "  %s:\n", json_get_str(p, "name"));
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            const char *st = json_get_str(t, "status");
            sb_appendf(&b, "    - %s %s", str_eq(st, "completed") ? "[X]" : "[ ]", json_get_str(t, "content"));
            if (str_eq(st, "in_progress")) sb_append(&b, " (in progress)");
            else if (str_eq(st, "abandoned")) sb_append(&b, " (dropped)");
            sb_putc(&b, '\n');
        }
    }
    if (b.len && b.s[b.len - 1] == '\n') sb_truncate(&b, b.len - 1);
    return sb_detach(&b);
}

/* getCompletionTransitions: tasks completed by this call */
static json_t *completion_transitions(const json_t *prev, const json_t *next) {
    json_t *out = json_arr(), *p, *t, *pp, *pt;
    json_arr_foreach(next, i, p) {
        json_arr_foreach(json_get(p, "tasks"), k, t) {
            if (!str_eq(json_get_str(t, "status"), "completed")) continue;
            const char *was = NULL;
            json_arr_foreach(prev, a, pp) {
                if (!str_eq(json_get_str(pp, "name"), json_get_str(p, "name"))) continue;
                json_arr_foreach(json_get(pp, "tasks"), b, pt) if (str_eq(json_get_str(pt, "content"), json_get_str(t, "content")))
                    was = json_get_str(pt, "status");
            }
            if (was && !str_eq(was, "completed")) {
                json_t *x = json_obj();
                json_set_str(x, "phase", json_get_str(p, "name"));
                json_set_str(x, "content", json_get_str(t, "content"));
                json_push(out, x);
            }
        }
    }
    return out;
}

/* inferTodoOp: a missing op recovered from an unambiguous payload */
static const char *infer_op(const json_t *args, bool has_phases) {
    if (json_len(json_get_arr(args, "list"))) return "init";
    if (json_len(json_get_arr(args, "items"))) {
        const char *ph = json_get_str(args, "phase");
        if (ph && *ph) return "append";
        if (!has_phases) return "init";
    }
    return NULL;
}

/* unwrapEncodedOp: models occasionally JSON-encode the whole operation into `op` (`{op: "{\"op\":\"init\",...}"}`);
 * up to three layers are unwrapped, their fields merged over the outer ones (omp 6908d3a94d). Takes ownership. */
static json_t *unwrap_encoded_op(json_t *args) {
    for (int depth = 0; depth < 3; depth++) {
        const char *op = json_is_obj(args) ? json_get_str(args, "op") : NULL;
        if (!op) break;
        char *trimmed = str_trim(op);
        json_t *parsed = trimmed[0] == '{' ? json_parse_str(trimmed) : NULL;
        free(trimmed);
        if (!json_is_obj(parsed)) {
            json_free(parsed);
            break;
        }
        json_del(args, "op");
        const char *k;
        json_t *v;
        json_obj_foreach(parsed, i, k, v) json_set(args, k, json_clone(v));
        json_free(parsed);
    }
    return args;
}

static int todo_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    /* after every earlier call: each todo call rewrites the list the one before it left */
    if (!tools_wait_every(ctx)) return 0;
    tool_env_t *env = self->ud;
    UNUSED(ctx);
    pthread_mutex_lock(&env->mu);
    json_t *prev = json_clone(env->todo.phases);
    /* resolveTodoParams: the tool is lenient, so raw args arrive when the schema rejected them */
    json_t *params = unwrap_encoded_op(json_clone(args));
    char *bad = NULL;
    /* undeclared keys would otherwise drop silently: `{op:"init", tasks:[...]}` fails naming the key (omp ff5c9b2754) */
    if (json_is_obj(params) && (str_eq(json_get_str(params, "op"), "init") || str_eq(json_get_str(params, "op"), "append"))) {
        static const char *const fields[] = {"op", "list", "task", "phase", "items", NULL};
        sb_t names = SB_INIT;
        const char *k;
        json_t *v;
        json_obj_foreach(params, i, k, v) {
            bool known = false;
            for (size_t f = 0; fields[f] && !known; f++) known = !strcmp(fields[f], k);
            if (!known) sb_appendf(&names, "%s\"%s\"", names.len ? ", " : "", k);
        }
        if (names.len)
            bad = xasprintf("unknown field %s; %s", names.s,
                            str_eq(json_get_str(params, "op"), "init") ? INIT_SHAPE_HINT : APPEND_SHAPE_HINT);
        sb_free(&names);
    }
    /* `list` is init-only: ignoring it would drop its tasks (an empty one is a filled-in unused parameter) */
    if (!bad && json_is_obj(params) && str_eq(json_get_str(params, "op"), "append") && json_len(json_get_arr(params, "list")))
        bad = xstrdup("list is only for init; " APPEND_SHAPE_HINT);
    if (!bad) bad = schema_summary(self->parameters, params);
    if (bad && json_is_obj(params) && !json_get(params, "op")) {
        const char *op = infer_op(params, json_len(prev) > 0);
        if (op) {
            json_t *fixed = json_clone(params);
            json_set_str(fixed, "op", op);
            char *bad2 = schema_summary(self->parameters, fixed);
            if (!bad2) {
                free(bad);
                bad = NULL;
                json_free(params);
                params = fixed;
            } else {
                free(bad2);
                json_free(fixed);
            }
        }
    }
    if (bad) {
        tool_result_error(out, "Invalid todo arguments: %s", bad);
        out->details = json_obj();
        json_set(out->details, "phases", prev);
        json_set_str(out->details, "storage", "session");
        free(bad);
        json_free(params);
        pthread_mutex_unlock(&env->mu);
        return 0;
    }
    const char *op = json_get_str(params, "op");
    bool readonly = !strcmp(op, "view");
    strvec_t errs = {0};
    json_t *next = json_clone(prev);
    if (!readonly) {
        next = apply_entry(next, op, params, &errs);
        normalize(next);
    }
    bool failed = errs.n > 0;
    json_t *effective = failed ? json_clone(prev) : json_clone(next);
    json_t *completed = readonly || failed ? NULL : completion_transitions(prev, next);
    if (!readonly && !failed) {
        json_free(env->todo.phases);
        env->todo.phases = json_clone(next);
    }
    char *summary = format_summary(effective, &errs, readonly);
    tool_result_text(out, summary);
    free(summary);
    out->is_error = failed;
    out->details = json_obj();
    json_set_str(out->details, "op", op);
    json_set(out->details, "phases", effective);
    json_set_str(out->details, "storage", "session");
    if (json_len(completed)) json_set(out->details, "completedTasks", completed);
    else json_free(completed);
    json_free(next);
    json_free(prev);
    json_free(params);
    pthread_mutex_unlock(&env->mu);
    strvec_free(&errs);
    return 0;
}

agent_tool_t *tool_todo_new(tool_env_t *env) {
    char *desc = tool_prompt("todo", NULL);
    json_t *s = schema_lit(
        "{\"type\":\"object\",\"properties\":{\"op\":{\"enum\":[\"init\",\"start\",\"done\",\"rm\",\"drop\","
        "\"append\",\"view\"],\"type\":\"string\"},\"list\":{\"type\":\"array\",\"items\":{\"type\":"
        "\"object\",\"properties\":{\"phase\":{\"type\":\"string\"},\"items\":{\"type\":\"array\",\"items\":{\"type\":"
        "\"string\"},\"minItems\":1}},\"required\":[\"phase\",\"items\"],\"additionalProperties\":false}},"
        "\"task\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"array\",\"items\":"
        "{\"type\":\"string\"}}]},\"phase\":{\"type\":\"string\"},\"items\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},"
        "\"required\":[\"op\"],\"additionalProperties\":false}");
    agent_tool_t *t = agent_tool_new("todo", "Todo", desc, s, todo_execute);
    t->strict = TOOL_STRICT;
    t->touched_files = tools_touches_nothing; /* later edits and reads need not wait for it */
    t->lenient_args = true; /* omp lenientArgValidation: execute() reports schema errors itself */
    free(desc);
    t->ud = env;
    return t;
}

/* ---------- ask (port of omp tools/ask.ts: one HTML form) ---------- */

#define NO_NAMED_CONTROLS_ERROR                                                                                        \
    "Error: the form has no named controls. Put at least one <input>, <select> or <textarea> with a `name` "          \
    "attribute inside the <form>."
#define OTHER_ROW HF_OTHER_LABEL " (type your own)"

typedef struct {
    tool_env_t *env;
    int64_t timeout;
    volatile sig_atomic_t *cancel;
    char *err; /* the host failed (owned) */
} fb_ui_t;

/* disambiguateDisplayLabels: a label already taken gets ` (2)`, ` (3)`, ... */
static void disambiguate(strvec_t *labels, const strvec_t *reserved) {
    strvec_t taken = {0};
    for (size_t i = 0; reserved && i < reserved->n; i++) strvec_push(&taken, reserved->v[i]);
    for (size_t i = 0; i < labels->n; i++) {
        char *base = xstrdup(labels->v[i]), *cand = xstrdup(base);
        for (int suffix = 2;; suffix++) {
            bool dup = false;
            for (size_t k = 0; k < taken.n && !dup; k++) dup = !strcmp(taken.v[k], cand);
            if (!dup) break;
            free(cand);
            cand = xasprintf("%s (%d)", base, suffix);
        }
        strvec_push(&taken, cand);
        free(labels->v[i]);
        labels->v[i] = cand;
        free(base);
    }
    strvec_free(&taken);
}

static int index_of(const strvec_t *v, const char *s) {
    for (size_t i = 0; s && i < v->n; i++)
        if (!strcmp(v->v[i], s)) return (int)i;
    return -1;
}

/* promptTitle: the field's form context, then `line` (its question, maybe annotated) (owned) */
static char *prompt_title(const char *context, const char *line) {
    return context && *context ? xasprintf("%s\n\n%s", context, line) : xstrdup(line);
}

/* askChoice: checked option indices (and an Other text) for a choice field; *timed_out at a deadline; false
 * when cancelled */
static bool ask_choice(fb_ui_t *ui, const hf_field_t *f, const char *question, const char *context, bool *checked, char **other,
                       bool *timed_out) {
    tool_ui_t *u = &ui->env->ui;
    strvec_t labels = {0};
    VEC(size_t) opts = {0};
    for (size_t i = 0; i < f->opts.n; i++) {
        if (f->opts.v[i].disabled) continue;
        char *t = hf_spans_text(&f->opts.v[i].label), *l = hf_one_line(t);
        free(t);
        if (!*l) {
            free(l);
            l = xstrdup(f->opts.v[i].value);
        }
        strvec_push_own(&labels, l);
        vec_push(&opts, i);
    }
    disambiguate(&labels, NULL);
    strvec_t rows = {0};
    for (size_t i = 0; i < labels.n; i++) strvec_push(&rows, labels.v[i]);
    char *other_row = NULL;
    if (f->other) {
        strvec_t one = {0};
        strvec_push(&one, OTHER_ROW);
        disambiguate(&one, &labels);
        other_row = xstrdup(one.v[0]);
        strvec_free(&one);
        strvec_push(&rows, other_row);
    }
    bool ok = true;
    *timed_out = false;
    *other = NULL;
    /* the first preselected row is focused first */
    int cursor = 0;
    for (size_t r = 0; r < opts.n; r++)
        if (checked[opts.v[r]]) {
            cursor = (int)r;
            break;
        }
    if (!f->multi) {
        for (;;) {
            bool to = false;
            char *pt = prompt_title(context, question);
            tool_select_opts_t so = {.initial_index = cursor, .marker = "radio", .markable = -1};
            char *pick = u->select(u->ud, pt, &rows, &so, ui->timeout, &to, ui->cancel, &ui->err);
            if (other_row && str_eq(pick, other_row)) {
                free(pick);
                bool to2 = false;
                char *typed = u->input(u->ud, pt, NULL, ui->timeout, &to2, ui->cancel, &ui->err);
                free(pt);
                if (to2) {
                    *timed_out = true;
                    ok = false;
                    free(typed);
                    break;
                }
                if (ui->err || (ui->cancel && *ui->cancel)) {
                    free(typed);
                    ok = false;
                    break;
                }
                char *t = typed ? str_trim(typed) : NULL;
                bool blank = !t || !*t;
                free(t);
                cursor = (int)labels.n;
                if (blank) {
                    free(typed);
                    continue;
                }
                memset(checked, 0, f->opts.n * sizeof(bool));
                *other = typed;
                break;
            }
            free(pt);
            int row = index_of(&labels, pick);
            free(pick);
            *timed_out = to;
            if (row < 0) {
                ok = false; /* cancelled, or the deadline (field keeps its default) */
                break;
            }
            memset(checked, 0, f->opts.n * sizeof(bool));
            checked[opts.v[row]] = true;
            break;
        }
    } else {
        char *done = xasprintf("%s Done selecting", tui_sym("status.success"));
        strvec_t one = {0};
        strvec_push_own(&one, done);
        disambiguate(&one, &rows);
        done = xstrdup(one.v[0]);
        strvec_free(&one);
        for (;;) {
            size_t answered = (size_t)(*other != NULL);
            for (size_t i = 0; i < f->opts.n; i++) answered += checked[i];
            strvec_t shown = {0};
            for (size_t i = 0; i < rows.n; i++) strvec_push(&shown, rows.v[i]);
            if (!f->required || answered) strvec_push(&shown, done);
            char *line = answered ? xasprintf("(%zu selected) %s", answered, question) : xstrdup(question);
            char *title = prompt_title(context, line);
            free(line);
            bool to = false;
            int *ci = xcalloc(opts.n + 2, sizeof *ci);
            size_t nci = 0;
            for (size_t r = 0; r < opts.n; r++)
                if (checked[opts.v[r]]) ci[nci++] = (int)r;
            if (*other) ci[nci++] = (int)labels.n;
            tool_select_opts_t so = {.initial_index = cursor, .marker = "checkbox", .checked = ci, .nchecked = nci,
                                     .markable = (int)rows.n};
            char *pick = u->select(u->ud, title, &shown, &so, ui->timeout, &to, ui->cancel, &ui->err);
            free(ci);
            free(title);
            strvec_free(&shown);
            if (to) { /* a deadline keeps whatever was checked so far */
                free(pick);
                *timed_out = true;
                break;
            }
            if (!pick) {
                ok = false;
                break;
            }
            if (!strcmp(pick, done)) {
                free(pick);
                break;
            }
            if (other_row && !strcmp(pick, other_row)) {
                free(pick);
                cursor = (int)labels.n;
                if (*other) {
                    free(*other);
                    *other = NULL;
                    continue;
                }
                bool to2 = false;
                char *pt = prompt_title(context, question);
                char *typed = u->input(u->ud, pt, NULL, ui->timeout, &to2, ui->cancel, &ui->err);
                free(pt);
                if (to2) {
                    free(typed);
                    *timed_out = true;
                    break;
                }
                if (ui->err || (ui->cancel && *ui->cancel)) {
                    free(typed);
                    ok = false;
                    break;
                }
                char *t = typed ? str_trim(typed) : NULL;
                if (t && *t) *other = typed; /* a blank or cancelled answer leaves Other unchecked */
                else free(typed);
                free(t);
                continue;
            }
            int row = index_of(&labels, pick);
            free(pick);
            if (row < 0) continue;
            cursor = row;
            checked[opts.v[row]] = !checked[opts.v[row]];
        }
        free(done);
    }
    strvec_free(&rows);
    strvec_free(&labels);
    free(opts.v);
    free(other_row);
    return ok;
}

/* askText: re-asked with the validation error until valid; textareas and prefilled inputs open the editor on
 * their current value, empty inputs prompt with their placeholder. NULL when cancelled or timed out */
static char *ask_text(fb_ui_t *ui, const hf_field_t *f, const char *question, const char *context, bool *timed_out) {
    tool_ui_t *u = &ui->env->ui;
    bool use_editor = f->multiline || *f->value;
    char *error = NULL, *current = xstrdup(f->value);
    *timed_out = false;
    for (;;) {
        char *line = error ? xasprintf("%s (%s)", question, error) : xstrdup(question);
        char *title = prompt_title(context, line);
        free(line);
        char *value;
        if (use_editor) value = u->editor(u->ud, title, current, !f->multiline, ui->cancel, &ui->err);
        else value = u->input(u->ud, title, *f->placeholder ? f->placeholder : NULL, ui->timeout, timed_out, ui->cancel, &ui->err);
        free(title);
        if (!value) {
            free(error);
            free(current);
            return NULL;
        }
        json_t *jv = json_str(value);
        free(error);
        error = hf_field_error(f, jv);
        json_free(jv);
        if (!error) {
            free(current);
            return value;
        }
        free(current);
        current = value;
    }
}

static json_t *ask_fields(fb_ui_t *ui, const hf_form_t *form, const char *const *contexts, json_t *data, bool *timed_out);

/* askCard: a card's verdict through one select of its two sides and Skip: 1, 0, or -1 when skipped; false when cancelled or timed out */
static bool ask_card(fb_ui_t *ui, const hf_card_t *card, const char *context, int *verdict, bool *timed_out) {
    tool_ui_t *u = &ui->env->ui;
    strvec_t rows = {0};
    strvec_push(&rows, card->yes);
    strvec_push(&rows, card->no);
    strvec_push(&rows, "Skip");
    disambiguate(&rows, NULL);
    char *question = hf_card_question(card), *title = prompt_title(context, question);
    tool_select_opts_t so = {.initial_index = -1, .markable = -1};
    char *pick = u->select(u->ud, title, &rows, &so, ui->timeout, timed_out, ui->cancel, &ui->err);
    int row = index_of(&rows, pick);
    *verdict = row == 0 ? 1 : row == 1 ? 0 : -1;
    strvec_free(&rows);
    free(question), free(title), free(pick);
    return row >= 0;
}

/* the named cards, the first one titled with the form's text, too; `data` or NULL as ask_field_by_field() */
static json_t *ask_cards(fb_ui_t *ui, const hf_form_t *form, json_t *data, bool *timed_out) {
    strvec_t parts = hf_form_context(form);
    char *intro = strvec_join(&parts, "\n\n");
    strvec_free(&parts);
    for (size_t i = 0; data && !*timed_out && i < form->cards.n; i++) {
        const hf_card_t *card = &form->cards.v[i];
        if (!*card->name) continue;
        char *own = hf_card_context(card), *context = xasprintf("%s%s%s", intro, *intro && *own ? "\n\n" : "", own);
        *intro = 0;
        int verdict;
        bool answered = ask_card(ui, card, context, &verdict, timed_out);
        free(own), free(context);
        if (verdict >= 0) json_set_bool(data, card->name, verdict);
        if (answered || *timed_out) continue;
        json_free(data);
        data = NULL;
    }
    free(intro);
    return data;
}

/* askFieldByField: undefined (NULL) when cancelled; a deadline stops the walk with the rest at their defaults and the remaining
 * cards unanswered. Each prompt is titled with the form text around its field, then its question (fieldContexts) */
static json_t *ask_field_by_field(fb_ui_t *ui, const hf_form_t *form, bool *timed_out) {
    json_t *data = hf_default_data(form);
    *timed_out = false;
    char **contexts = hf_field_contexts(form);
    json_t *result = ask_fields(ui, form, (const char *const *)contexts, data, timed_out);
    if (result && !*timed_out) result = ask_cards(ui, form, result, timed_out);
    for (size_t i = 0; i < form->fields.n; i++) free(contexts[i]);
    free(contexts);
    return result;
}

static json_t *ask_fields(fb_ui_t *ui, const hf_form_t *form, const char *const *contexts, json_t *data, bool *timed_out) {
    for (size_t i = 0; i < form->fields.n; i++) {
        const hf_field_t *f = form->fields.v[i];
        if (!*f->name) continue;
        const char *question = f->question ? f->question : f->name;
        const char *context = contexts[f->index];
        bool to = false;
        if (f->kind == HF_CHOICE) {
            bool *checked = xcalloc(f->opts.n + 1, sizeof *checked);
            for (size_t k = 0; k < f->opts.n; k++) checked[k] = f->opts.v[k].checked;
            char *other = NULL;
            bool ok = ask_choice(ui, f, question, context, checked, &other, &to);
            if (ok || (to && f->multi)) {
                json_t *v = hf_choice_value(f, checked, other);
                if (v) json_set(data, f->name, v);
                else json_del(data, f->name);
            }
            free(other);
            free(checked);
            if (to) {
                *timed_out = true;
                return data;
            }
            if (!ok) {
                json_free(data);
                return NULL;
            }
            continue;
        }
        char *text = ask_text(ui, f, question, context, &to);
        if (to) {
            *timed_out = true;
            return data;
        }
        if (!text) {
            json_free(data);
            return NULL;
        }
        json_set(data, f->name, hf_text_value(f, text));
        free(text);
    }
    return data;
}

/* ToolAbortError: a cancelled ask ends the run (context.abort()) */
static int ask_cancelled(tool_ctx_t *ctx, tool_result_t *out) {
    tool_result_error(out, "Ask tool was cancelled by the user");
    if (ctx && ctx->agent) agent_abort_user(ctx->agent); /* sdk.ts tool context abort(): USER_INTERRUPT_LABEL */
    return 0;
}

#define ASK_TIMED_OUT_UNANSWERED "The ask timed out before the user answered its required fields; no answer was given."
#define INVALID_ASK_ERROR "Error: ask takes one `html` string holding a <form>."

/* Bun.escapeHTML */
static void esc_html(sb_t *b, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': sb_append(b, "&amp;"); break;
        case '<': sb_append(b, "&lt;"); break;
        case '>': sb_append(b, "&gt;"); break;
        case '"': sb_append(b, "&quot;"); break;
        case '\'': sb_append(b, "&#x27;"); break;
        default: sb_putc(b, *s);
        }
    }
}

/* legacyQuestionsHtml: the pre-HTML `questions` list ({id, question, options: [{label, description?}], multi?,
 * recommended?}) rebuilt as a form; NULL when an entry is malformed */
static char *legacy_questions_html(const json_t *questions) {
    sb_t b = SB_INIT;
    sb_append(&b, "<form>");
    const json_t *item;
    json_arr_foreach(questions, i, item) {
        const char *question = json_get_str(item, "question");
        if (!json_is_obj(item) || !question) {
            sb_free(&b);
            return NULL;
        }
        const char *id = json_get_str(item, "id");
        char *name = id && *id ? xstrdup(id) : xasprintf("q%zu", i + 1);
        const char *kind = json_get_bool(item, "multi", false) && json_is_bool(json_get(item, "multi")) ? "checkbox" : "radio";
        const json_t *rec = json_get(item, "recommended");
        sb_t inputs = SB_INIT;
        const json_t *opt;
        json_arr_foreach(json_get_arr(item, "options"), k, opt) {
            const char *label = json_is_obj(opt) ? json_get_str(opt, "label") : json_sv(opt);
            if (!label) {
                sb_free(&inputs);
                free(name);
                sb_free(&b);
                return NULL;
            }
            const char *desc = json_is_obj(opt) ? json_get_str(opt, "description") : NULL;
            bool checked = json_is_num(rec) && json_get_num(item, "recommended", -1) == (double)k;
            sb_appendf(&inputs, "<label><input type=\"%s\" name=\"", kind);
            esc_html(&inputs, name);
            sb_append(&inputs, "\" value=\"");
            esc_html(&inputs, label);
            sb_appendf(&inputs, "\"%s> ", checked ? " checked" : "");
            esc_html(&inputs, label);
            if (desc) {
                sb_append(&inputs, " \xe2\x80\x94 ");
                esc_html(&inputs, desc);
            }
            sb_append(&inputs, "</label>");
        }
        sb_append(&b, "<fieldset><legend>");
        esc_html(&b, question);
        sb_append(&b, "</legend>");
        if (inputs.len) sb_append(&b, sb_cstr(&inputs));
        else {
            sb_append(&b, "<textarea name=\"");
            esc_html(&b, name);
            sb_append(&b, "\"></textarea>");
        }
        sb_append(&b, "</fieldset>");
        sb_free(&inputs);
        free(name);
    }
    sb_append(&b, "</form>");
    return sb_detach(&b);
}

/* recoverAskHtml: the form an `ask` call asks: its `html`, a bare string, or the legacy `questions` list (owned; NULL
 * when none) */
static char *ask_recover_html(const json_t *args) {
    if (json_is_str(args)) return xstrdup(json_sv(args));
    if (!json_is_obj(args)) return NULL;
    const char *html = json_get_str(args, "html");
    if (html) return xstrdup(html);
    const json_t *q = json_get_arr(args, "questions");
    return json_len(q) ? legacy_questions_html(q) : NULL;
}

/* a note's text for ask-result.md: line breaks kept (CRLF/CR as LF), other whitespace runs as one space, trimmed, each
 * later line indented under its list item (omp 3739fd078b): owned */
static char *note_text(const char *t) {
    sb_t b = SB_INIT;
    for (size_t i = 0; t && t[i];) {
        if (t[i] == '\r' || t[i] == '\n') {
            /* ` *\n\s*` -> "\n  ": spaces before the break, then every whitespace after it, line breaks included */
            while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
            while (t[i] && isspace((unsigned char)t[i])) i++;
            if (b.len && t[i]) sb_append(&b, "\n  ");
        } else if (isspace((unsigned char)t[i])) {
            while (t[i] && isspace((unsigned char)t[i]) && t[i] != '\r' && t[i] != '\n') i++;
            if (b.len && t[i] && t[i] != '\r' && t[i] != '\n') sb_putc(&b, ' ');
        } else sb_putc(&b, t[i++]);
    }
    return sb_detach(&b);
}

/* ask-result.md over form data and its notes: owned */
static char *ask_result_text(const json_t *data, const json_t *notes, bool timed_out, bool interrupted) {
    char *json = hf_data_json(data);
    json_t *c = json_obj();
    json_set_bool(c, "interrupted", interrupted);
    json_set_bool(c, "timedOut", timed_out);
    json_set_str(c, "json", json);
    if (notes && json_len(notes)) {
        json_t *copy = json_clone(notes), *nt;
        json_arr_foreach(copy, i, nt) {
            char *one = note_text(json_get_str(nt, "text"));
            json_set_str(nt, "text", one);
            free(one);
        }
        json_set(c, "notes", copy);
    }
    char *text = prompt_render("coding-agent/prompts/tools/ask-result.md", c);
    json_free(c);
    free(json);
    return text;
}

/* The dialog's signal (AbortSignal.any([signal, userSteering.signal])): the run's abort, or a message the user queued.
 * The user's message closes the dialog without cancelling the turn: they moved on, and the message reaches the agent at
 * the batch boundary. Peer IRC, asides and finished background jobs are not the user's answer, so the dialog stays
 * open for them. */
typedef struct {
    agent_t *agent;
    volatile sig_atomic_t cancel;  /* the dialog's signal, handed to the host */
    volatile sig_atomic_t steered; /* userSteering aborted */
    volatile sig_atomic_t stop;
} ask_signal_t;

static void *ask_signal_main(void *p) {
    ask_signal_t *w = p;
    while (!w->stop) {
        if (w->agent->cancel) w->cancel = 1;
        else if (agent_tool_steering_signal(w->agent) && str_eq(agent_tool_interrupt_source(w->agent), "user")) {
            w->steered = 1;
            w->cancel = 1;
        }
        if (w->cancel) break;
        sleep_ms(20);
    }
    return NULL;
}

/* splitRadioFieldsets: fieldsets whose radios each sit in a group of their own (one `name` per input). HTML submits
 * every checked radio under its own name, so a preselected option would come back next to the user's pick as a
 * second answer to one question. [{legend, names}] (owned array, empty when none). */
static json_t *split_radio_fieldsets(const hf_form_t *form) {
    json_t *split = json_arr();
    for (size_t i = 0; i < form->sections.n; i++) {
        const hf_section_t *sec = &form->sections.v[i];
        if (!sec->fieldset) continue;
        json_t *names = json_arr();
        for (size_t k = 0; k < sec->blocks.n; k++) {
            const hf_block_t *blk = &sec->blocks.v[k];
            if (blk->kind != HF_B_FIELD || !blk->field) continue;
            const hf_field_t *f = blk->field;
            if (f->kind != HF_CHOICE || f->multi || f->select) continue;
            if (f->name && *f->name && f->opts.n == 1) json_push_str(names, f->name);
        }
        if (json_len(names) > 1) {
            json_t *e = json_obj();
            json_set(e, "legend", json_str_own(hf_spans_text(&sec->title)));
            json_set(e, "names", names);
            json_push(split, e);
        } else {
            json_free(names);
        }
    }
    return split;
}

/* deckProblems: what keeps a `<booldeck>` form from being asked, as the reason's template values: named controls beside its
 * cards, cards without a name, names two cards share; NULL for a sound deck or a form without one */
static json_t *deck_problems(const hf_form_t *form) {
    if (!form->cards.n) return NULL;
    json_t *fields = json_arr(), *unnamed = json_arr(), *twice = json_arr(), *x;
    for (size_t i = 0; i < form->fields.n; i++) {
        const char *name = form->fields.v[i]->name;
        bool seen = !*name;
        json_arr_foreach(fields, k, x) seen |= str_eq(json_sv(x), name);
        if (!seen) json_push_str(fields, name);
    }
    for (size_t i = 0; i < form->cards.n; i++) {
        const hf_card_t *c = &form->cards.v[i];
        if (!*c->name) {
            char *q = hf_card_question(c);
            json_push(unnamed, *q ? json_str(q) : json_str_own(xasprintf("card %zu", i + 1)));
            free(q);
            continue;
        }
        bool before = false, told = false;
        for (size_t k = 0; k < i && !before; k++) before = !strcmp(form->cards.v[k].name, c->name);
        json_arr_foreach(twice, k, x) told |= str_eq(json_sv(x), c->name);
        if (before && !told) json_push_str(twice, c->name);
    }
    if (!json_len(fields) && !json_len(unnamed) && !json_len(twice)) {
        json_free(fields), json_free(unnamed), json_free(twice);
        return NULL;
    }
    json_t *c = json_obj();
    json_set(c, "fields", fields);
    json_set(c, "unnamed", unnamed);
    json_set(c, "duplicates", twice);
    return c;
}

static int ask_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    if (!tools_wait_every(ctx)) return 0;
    tool_env_t *env = self->ud;
    if (!env->ui.form && !(env->ui.select && env->ui.input && env->ui.editor)) {
        tool_result_error(out, "Ask tool requires interactive mode");
        return 0;
    }
    char *html = ask_recover_html(args);
    if (!html) {
        tool_result_error(out, INVALID_ASK_ERROR);
        out->details = json_obj();
        json_set(out->details, "answers", json_arr());
        return 0;
    }
    hf_form_t *form = hf_parse(html);
    json_t *unsound = deck_problems(form);
    if (unsound) {
        char *t = tool_prompt("ask-booldeck-invalid", unsound);
        json_free(unsound);
        free(html);
        hf_form_free(form);
        tool_result_text(out, t ? t : "");
        free(t);
        out->details = json_obj();
        json_set(out->details, "answers", json_arr());
        return 0;
    }
    if (!hf_named_count(form)) {
        free(html);
        hf_form_free(form);
        tool_result_text(out, NO_NAMED_CONTROLS_ERROR);
        out->details = json_obj();
        json_set(out->details, "answers", json_arr());
        return 0;
    }
    json_t *split = split_radio_fieldsets(form);
    if (json_len(split)) { /* refused before the user sees the form: the model rewrites it */
        json_t *tctx = json_obj();
        json_set(tctx, "fieldsets", split);
        char *t = tool_prompt("ask-split-radio-groups", tctx);
        json_free(tctx);
        free(html);
        hf_form_free(form);
        tool_result_text(out, t ? t : "");
        free(t);
        out->details = json_obj();
        json_set(out->details, "answers", json_arr());
        return 0;
    }
    json_free(split);
    bool plan = env->plan_mode_active && env->plan_mode_active(env);
    double secs = settings_num("ask.timeout", 0);
    int64_t timeout = plan || !(secs > 0) ? 0 : (int64_t)(secs * 1000);
    ask_signal_t sig = {.agent = ctx ? ctx->agent : NULL};
    pthread_t watcher;
    bool watching = sig.agent && pthread_create(&watcher, NULL, ask_signal_main, &sig) == 0;
    volatile sig_atomic_t *cancel = watching ? &sig.cancel : sig.agent ? &sig.agent->cancel : NULL;
    bool timed_out = false;
    char *err = NULL;
    json_t *data, *notes = NULL, *given = NULL;
    agents_user_wait(env, true);
    if (env->ui.form) data = env->ui.form(env->ui.ud, html ? html : "", timeout, &timed_out, &notes, &given, cancel, &err);
    else {
        fb_ui_t fb = {env, timeout, cancel, NULL};
        data = ask_field_by_field(&fb, form, &timed_out);
        err = fb.err;
        if (err) {
            json_free(data);
            data = NULL;
        }
    }
    agents_user_wait(env, false);
    if (watching) {
        sig.stop = 1;
        pthread_join(watcher, NULL);
    }
    bool steered = sig.steered && !(sig.agent && sig.agent->cancel);
    if (err || !data) json_free(notes);
    free(html);
    if (err) {
        json_free(given);
        tool_result_error(out, "%s", err);
        free(err);
        hf_form_free(form);
        return 0;
    }
    if (!data) {
        hf_form_free(form);
        if (steered) {
            /* what the user answered before a message closed the form: the model gets it with the interruption */
            if (given) {
                char *text = ask_result_text(json_get(given, "data"), json_get(given, "notes"), false, true);
                tool_result_error(out, "%s", text);
                free(text);
                json_free(given);
            } else tool_result_error(out, "Ask interrupted by message");
            return 0;
        }
        json_free(given);
        if (sig.agent && sig.agent->cancel) { /* the turn aborted (Esc in the composer): the dialog's signal */
            tool_result_error(out, "Ask input was cancelled");
            return 0;
        }
        return ask_cancelled(ctx, out);
    }
    /* a timeout submits what the form holds; with a required field still empty that is no answer, not data */
    if (timed_out) {
        bool unanswered = false;
        for (size_t i = 0; i < form->fields.n && !unanswered; i++) {
            const hf_field_t *f = form->fields.v[i];
            if (!*f->name) continue;
            char *fe = hf_field_error(f, json_get(data, f->name));
            unanswered = fe != NULL;
            free(fe);
        }
        if (unanswered) {
            json_free(notes);
            json_free(given);
            json_free(data);
            hf_form_free(form);
            tool_result_text(out, ASK_TIMED_OUT_UNANSWERED);
            out->details = json_obj();
            json_set(out->details, "answers", json_arr());
            json_set_bool(out->details, "timedOut", true);
            return 0;
        }
    }
    json_free(given);
    if (notes && !json_len(notes)) {
        json_free(notes);
        notes = NULL;
    }
    out->details = json_obj();
    json_set(out->details, "answers", hf_answers(form, data));
    if (notes) json_set(out->details, "notes", json_clone(notes));
    if (timed_out) json_set_bool(out->details, "timedOut", true);
    /* ask-result.md: the data, then each selected option's note on one line */
    char *text = ask_result_text(data, notes, timed_out, false);
    tool_result_text(out, text);
    free(text);
    json_free(notes);
    json_free(data);
    hf_form_free(form);
    return 0;
}

agent_tool_t *tool_ask_new(tool_env_t *env) {
    char *desc = tool_prompt("ask", NULL);
    json_t *s = schema_obj();
    /* omp's wire schema (ask.ts askSchema through toolWireSchema) */
    json_t *h = json_parse_str("{\"type\":\"string\",\"description\":\"one HTML <form>\"}");
    schema_prop_json(s, "html", h, true);
    json_set_bool(s, "additionalProperties", false);
    agent_tool_t *t = agent_tool_new("ask", "Ask", desc, s, ask_execute);
    t->strict = TOOL_STRICT;
    /* the form example lives in the description (omp f2c2894ffa), no `examples`; touches no file: later edits run
     * while the user answers */
    t->touched_files = tools_touches_nothing;
    t->lenient_args = true; /* raw args reach execute() on schema failure: a bare string or legacy `questions` still asks */
    free(desc);
    t->ud = env;
    return t;
}
