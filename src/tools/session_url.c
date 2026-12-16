/* session_url.c - `session://` internal URLs (port of omp internal-urls/session-protocol.ts): read-only past
 * conversations stored on disk.
 *   session://       recent sessions of the caller's project (id, title, updated)
 *   session://<id>   that session's transcript (full id or unique prefix; this project's first, then every project's),
 *                    in history://'s concise view: `?detail=brief|normal|full|kind:level,…`, `?budget=<chars>`,
 *                    `?turns=-5|1,3` */
#include "tools/iurl.h"
#include "coding/transcript_view.h"
#include "session/session.h"

#include <ctype.h>
#include <time.h>

#define LIST_CAP 30

static char *flat(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s ? s : ""; *p; p++) {
        if (isspace((unsigned char)*p)) sp = b.len > 0;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *p);
        }
    }
    return sb_detach(&b);
}

/* sessionDisplayName: the title, else the first message, else `Untitled · <time>` */
char *session_info_display_name(const session_info_t *s) {
    char *t = flat(s->title);
    if (*t) return t;
    free(t);
    if (s->first_message && strcmp(s->first_message, "(no messages)")) {
        char *f = flat(s->first_message);
        if (*f) return f;
        free(f);
    }
    time_t ts = (time_t)((s->created_ms ? s->created_ms : s->mtime_ms) / 1000);
    struct tm tm;
    localtime_r(&ts, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%I:%M %p", &tm);
    return xasprintf("Untitled \xc2\xb7 %s", buf);
}

static char *format_age(int64_t ms) {
    int64_t sec = (now_ms() - ms) / 1000;
    if (sec < 0) sec = 0;
    if (sec < 60) return xasprintf("%llds ago", (long long)sec);
    if (sec < 3600) return xasprintf("%lldm ago", (long long)(sec / 60));
    if (sec < 86400) return xasprintf("%lldh ago", (long long)(sec / 3600));
    return xasprintf("%lldd ago", (long long)(sec / 86400));
}

/* matchSession: the exact id, else the one session whose id starts with `q` */
static const session_info_t *match_session(const session_list_t *l, const char *q) {
    for (size_t i = 0; i < l->n; i++)
        if (l->v[i].id && !strcmp(l->v[i].id, q)) return &l->v[i];
    const session_info_t *hit = NULL;
    size_t n = 0, ql = strlen(q);
    for (size_t i = 0; i < l->n; i++)
        if (l->v[i].id && !strncasecmp(l->v[i].id, q, ql)) hit = &l->v[i], n++;
    return n == 1 ? hit : NULL;
}

int session_url_resolve(const char *cwd, const char *url, char **content, char **source_path, char **err) {
    *content = *source_path = *err = NULL;
    const char *rest = url + strlen("session://");
    size_t hl = strcspn(rest, "/?#");
    const char *q = strchr(rest, '?');
    char *raw = xstrndup(rest, hl);
    sb_t dec = SB_INIT; /* decodeURIComponent(host) */
    for (const char *p = raw; *p; p++) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hx[3] = {p[1], p[2], 0};
            sb_putc(&dec, (char)strtol(hx, NULL, 16));
            p += 2;
        } else sb_putc(&dec, *p);
    }
    free(raw);
    char *id = str_trim(sb_cstr(&dec));
    sb_free(&dec);
    char *dir = session_dir_for_cwd(cwd);
    session_list_t local = {0};
    session_list(dir, &local);
    free(dir);
    int rc = 0;
    if (!*id) {
        sb_t b = SB_INIT;
        sb_append(&b, "# Recent Sessions\n\n");
        if (!local.n) sb_append(&b, "No past sessions found for this project.");
        else {
            sb_append(&b, "| id | title | updated |\n|---|---|---|");
            for (size_t i = 0; i < local.n && i < LIST_CAP; i++) {
                char *t = session_info_display_name(&local.v[i]), *te = str_replace(t, "|", "\\|"), *age = format_age(local.v[i].mtime_ms);
                sb_appendf(&b, "\n| %s | %s | %s |", local.v[i].id ? local.v[i].id : "", te, age);
                free(t), free(te), free(age);
            }
            sb_append(&b, "\n\nRead a session transcript with `read session://<id>`.");
        }
        sb_putc(&b, '\n');
        *content = sb_detach(&b);
    } else {
        const session_info_t *found = match_session(&local, id);
        session_list_t all = {0};
        if (!found) {
            session_list_all(&all);
            found = match_session(&all, id);
        }
        if (!found) {
            *err = xasprintf("Session not found: %s. List recent project sessions with session://", id);
            rc = -1;
        } else {
            char *oerr = NULL;
            session_t *s = session_open(found->path, &oerr);
            if (!s) {
                *err = oerr ? oerr : xasprintf("Session not found: %s. List recent project sessions with session://", id);
                rc = -1;
            } else {
                free(oerr);
                json_t *transcript = session_transcript(s); /* compacted turns included (omp bbd292745c) */
                char *name = session_info_display_name(found);
                char *title = xasprintf("# %s (%s)", name, found->id);
                tv_opts_t o;
                char *perr = NULL;
                if (!tv_session_options(q ? q + 1 : NULL, title, &o, &perr)) {
                    *err = perr;
                    rc = -1;
                } else {
                    *content = tv_render_messages(transcript, &o);
                    *source_path = xstrdup(found->path);
                }
                free(name), free(title);
                json_free(transcript);
                session_free(s);
            }
        }
        session_list_free(&all);
    }
    session_list_free(&local);
    free(id);
    return rc;
}
