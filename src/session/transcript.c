/* transcript.c - portable session transcripts (see transcript.h). */
#include "session/transcript.h"

#include "core/fs.h"
#include "tools/artifacts.h"

#include <ctype.h>
#include <errno.h>
#include <string.h>

#define FILE_TYPE "omc-transcript-file"

/* ---------- folder rewriting ---------- */

static bool name_char(unsigned char c) { return isalnum(c) || c == '.' || c == '_' || c == '-' || c >= 0x80; }

/* a match ends at a path boundary: end, a non-name character, or a sentence's closing '.' */
static bool ends_path(const char *s, size_t len, size_t at) {
    if (at >= len || !name_char((unsigned char)s[at])) return true;
    return s[at] == '.' && (at + 1 >= len || (!name_char((unsigned char)s[at + 1])));
}

char *transcript_rewrite_paths(const char *s, size_t len, const strvec_t *from, const strvec_t *to, size_t *out_len) {
    sb_t b = SB_INIT;
    bool changed = false;
    size_t last = 0;
    for (size_t i = 0; i < len;) {
        size_t best = 0, best_k = 0;
        if (i == 0 || !name_char((unsigned char)s[i - 1]))
            for (size_t k = 0; k < from->n; k++) {
                size_t fl = strlen(from->v[k]);
                if (fl > best && fl <= len - i && s[i] == from->v[k][0] && !memcmp(s + i, from->v[k], fl) &&
                    ends_path(s, len, i + fl)) {
                    best = fl;
                    best_k = k;
                }
            }
        if (!best) {
            i++;
            continue;
        }
        sb_appendn(&b, s + last, i - last);
        sb_append(&b, to->v[best_k]);
        i += best;
        last = i;
        changed = true;
    }
    if (!changed) {
        sb_free(&b);
        return NULL;
    }
    sb_appendn(&b, s + last, len - last);
    *out_len = b.len;
    return sb_detach(&b);
}

/* provider-signed or encrypted payloads must come back byte-identical, or the provider rejects the replay (Anthropic:
 * "`compaction` block `content` does not match its `signature`") */
static bool keep_key(const char *k) {
    return strstr(k, "ignature") || strstr(k, "ncrypt") || !strncmp(k, "redacted", 8) || str_eq(k, "reasoning_details") ||
           str_eq(k, "id") || str_eq(k, "parentId");
}

static void rewrite_json(json_t *j, const strvec_t *from, const strvec_t *to) {
    if (json_is_str(j)) {
        size_t n;
        char *r = transcript_rewrite_paths(j->u.str.s, j->u.str.len, from, to, &n);
        if (r) {
            free(j->u.str.s);
            j->u.str.s = r;
            j->u.str.len = n;
        }
    } else if (json_is_arr(j)) {
        json_t *x;
        json_arr_foreach(j, i, x) rewrite_json(x, from, to);
    } else if (json_is_obj(j)) {
        const char *t = json_get_str(j, "type");
        if (str_eq(t, "thinking") || str_eq(t, "redactedThinking") || str_eq(t, "image")) return;
        /* a payload carrying a provider signature (an Anthropic compaction: {content, signature}) signs its content */
        bool is_signed = json_get_str(j, "signature") != NULL;
        const char *k;
        json_t *v;
        json_obj_foreach(j, i, k, v) if (!keep_key(k) && !(is_signed && str_eq(k, "content"))) rewrite_json(v, from, to);
    }
}

static void add_map(strvec_t *from, strvec_t *to, const char *old, const char *now) {
    if (!old || !*old || !now || str_eq(old, now) || path_is_root(old)) return;
    strvec_push(from, old);
    strvec_push(to, now);
    if (strchr(old, '\\')) { /* a Windows source also wrote its paths with forward slashes */
        char *fwd = str_replace(old, "\\", "/");
        if (strcmp(fwd, old) != 0) {
            strvec_push(from, fwd);
            strvec_push(to, now);
        }
        free(fwd);
    }
}

/* ---------- export ---------- */

static void add_files(sb_t *b, const char *dir, const char *rel, size_t *n) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return;
    for (size_t i = 0; i < dl.n; i++) {
        const dirent_info_t *d = &dl.v[i];
        if (d->is_link) continue; /* never follow a link out of the session's own files */
        char *path = path_join(dir, d->name), *r = xasprintf("%s/%s", rel, d->name);
        if (d->is_dir) add_files(b, path, r, n);
        else {
            size_t len;
            char *data = fs_read(path, &len);
            if (data) {
                json_t *rec = json_obj();
                json_set_str(rec, "type", FILE_TYPE);
                json_set_str(rec, "path", r);
                bool text = !memchr(data, 0, len) && utf8_valid(data, len);
                json_set_str(rec, "encoding", text ? "utf8" : "base64");
                json_set(rec, "data", text ? json_strn(data, len) : json_str_own(base64_encode(data, len)));
                json_dump_sb(b, rec, 0);
                sb_putc(b, '\n');
                json_free(rec);
                free(data);
                (*n)++;
            }
        }
        free(path);
        free(r);
    }
    dirlist_free(&dl);
}

int transcript_export(session_t *s, const char *out, transcript_stats_t *st, char **err) {
    *err = NULL;
    memset(st, 0, sizeof *st);
    sb_t b = SB_INIT;
    session_lock(s);
    if (!json_len(s->entries)) {
        session_unlock(s);
        *err = xstrdup("Nothing to export yet: the session has no messages.");
        return -1;
    }
    json_t *meta = json_obj();
    json_set_str(meta, "type", "omc-transcript");
    json_set_int(meta, "version", TRANSCRIPT_VERSION);
    json_set_str(meta, "omcVersion", OMC_VERSION);
    json_set(meta, "exportedAt", json_str_own(iso8601_now()));
    json_set_str(meta, "home", home_dir());
    json_set_str(meta, "agentDir", omc_agent_dir());
    json_set(meta, "sessionDir", s->dir ? json_str(s->dir) : json_null());
    json_set(meta, "sessionFile", s->file ? json_str(s->file) : json_null());
    json_set_str(meta, "cwd", session_cwd(s));
    json_dump_sb(&b, meta, 0);
    sb_putc(&b, '\n');
    json_free(meta);
    json_t *h = json_clone(s->header);
    if (s->title) { /* a title kept only in the title slot travels in the header */
        json_set_str(h, "title", s->title);
        if (s->title_source) json_set_str(h, "titleSource", s->title_source);
    }
    json_dump_sb(&b, h, 0);
    sb_putc(&b, '\n');
    json_free(h);
    json_t *e;
    json_arr_foreach(s->entries, i, e) { /* in memory images are inline: the transcript needs no blob store */
        json_dump_sb(&b, e, 0);
        sb_putc(&b, '\n');
        st->entries++;
    }
    char *adir = artifacts_dir_for_session(s->file);
    char *legacy = s->dir ? xasprintf("%s/%s/local", s->dir, session_id(s)) : NULL;
    session_unlock(s);
    if (adir) add_files(&b, adir, "artifacts", &st->files);
    if (legacy) add_files(&b, legacy, "local", &st->files);
    free(adir);
    free(legacy);
    int rc = fs_write_atomic(out, b.s, b.len, 0600);
    sb_free(&b);
    if (rc != 0) {
        *err = xasprintf("cannot write %s: %s", out, strerror(-rc));
        return -1;
    }
    return 0;
}

/* ---------- import ---------- */

/* "artifacts/<rel>" or "local/<rel>" with no empty, `.` or `..` component and nothing a drive or root could hide in */
static const char *file_rel(const char *path, bool *local) {
    const char *rel = NULL;
    if (str_starts(path, "artifacts/")) rel = path + 10, *local = false;
    else if (str_starts(path, "local/")) rel = path + 6, *local = true;
    if (!rel || !*rel || strchr(rel, '\\') || strchr(rel, ':')) return NULL;
    for (const char *p = rel;;) {
        size_t n = strcspn(p, "/");
        if (!n || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return NULL;
        if (!p[n]) return rel;
        p += n + 1;
    }
}

static int write_file_record(const json_t *rec, const char *adir, const strvec_t *from, const strvec_t *to,
                             char **err) {
    bool local;
    const char *path = json_get_str(rec, "path"), *enc = json_get_str(rec, "encoding");
    const json_t *data = json_get(rec, "data");
    const char *rel = path ? file_rel(path, &local) : NULL;
    if (!rel || !json_is_str(data) || !(str_eq(enc, "utf8") || str_eq(enc, "base64"))) {
        *err = xasprintf("invalid file record \"%s\"", path ? path : "");
        return -1;
    }
    char *dest = local ? path_join3(adir, "local", rel) : path_join(adir, rel);
    size_t n = 0;
    char *bytes;
    if (str_eq(enc, "utf8")) {
        bytes = transcript_rewrite_paths(data->u.str.s, data->u.str.len, from, to, &n);
        if (!bytes) bytes = xstrndup(data->u.str.s, n = data->u.str.len);
    } else {
        bytes = (char *)base64_decode(data->u.str.s, data->u.str.len, &n);
    }
    int rc = bytes ? fs_write_atomic(dest, bytes, n, 0600) : -EINVAL;
    if (rc != 0) *err = xasprintf("cannot write %s: %s", dest, strerror(-rc));
    free(bytes);
    free(dest);
    return rc ? -1 : 0;
}

char *transcript_import(const char *in, const char *cwd, const char *session_dir, const strvec_t *maps,
                        transcript_stats_t *st, char **err) {
    *err = NULL;
    memset(st, 0, sizeof *st);
    size_t len;
    char *text = fs_read(in, &len);
    if (!text) {
        *err = xasprintf("cannot read %s: %s", in, strerror(errno));
        return NULL;
    }
    strvec_t lines = str_split_lines(text, len);
    free(text);
    json_t *meta = NULL, *header = NULL, *entries = json_arr(), *files = json_arr();
    session_t *ns = NULL;
    strvec_t from = {0}, to = {0};
    char *result = NULL, *adir = NULL;
    for (size_t i = 0; i < lines.n && !*err; i++) {
        if (!*lines.v[i]) continue;
        json_t *j = json_parse_str(lines.v[i]);
        const char *type = json_get_str(j, "type");
        if (!meta) {
            if (!str_eq(type, "omc-transcript")) *err = xasprintf("%s is not an omc transcript", in);
            else if (json_get_int(j, "version", 0) > TRANSCRIPT_VERSION)
                *err = xasprintf("%s needs a newer omc (transcript version %lld)", in,
                                 (long long)json_get_int(j, "version", 0));
            meta = j;
            continue;
        }
        if (!json_is_obj(j)) *err = xasprintf("%s: line %zu is not a JSON object", in, i + 1);
        else if (!header) {
            if (str_eq(type, "session")) header = j, j = NULL;
            else *err = xasprintf("%s has no session header", in);
        } else if (str_eq(type, FILE_TYPE)) json_push(files, j), j = NULL;
        else json_push(entries, j), j = NULL;
        json_free(j);
    }
    if (!*err && !meta) *err = xasprintf("%s is empty", in);
    else if (!*err && (!header || !json_len(entries))) *err = xasprintf("%s holds no conversation", in);
    if (*err) goto out;

    ns = session_create(cwd, session_dir);
    adir = artifacts_dir_for_session(ns->file);
    const char *old_id = json_get_str(header, "id"), *old_file = json_get_str(meta, "sessionFile");
    const char *old_dir = json_get_str(meta, "sessionDir");
    for (size_t i = 0; maps && i < maps->n; i++) { /* the user's own maps first: they win a tie */
        const char *eq = strchr(maps->v[i], '=');
        if (!eq || eq == maps->v[i] || !eq[1]) {
            *err = xasprintf("--map takes OLD=NEW, got \"%s\"", maps->v[i]);
            goto out;
        }
        char *old = xstrndup(maps->v[i], (size_t)(eq - maps->v[i]));
        char *now = path_abs(eq + 1, cwd);
        add_map(&from, &to, old, now);
        free(old);
        free(now);
    }
    char *old_adir = artifacts_dir_for_session(old_file);
    add_map(&from, &to, old_adir, adir);
    free(old_adir);
    if (old_dir && old_id) {
        char *legacy = xasprintf("%s/%s/local", old_dir, old_id), *now = path_join(adir, "local");
        add_map(&from, &to, legacy, now);
        free(legacy);
        free(now);
    }
    add_map(&from, &to, old_dir, ns->dir);
    add_map(&from, &to, json_get_str(meta, "agentDir"), omc_agent_dir());
    add_map(&from, &to, json_get_str(meta, "cwd"), session_cwd(ns));
    add_map(&from, &to, json_get_str(meta, "home"), home_dir());

    /* the new session: a fresh id in this cwd, the source's start time and everything it held */
    json_set_str(header, "id", session_id(ns));
    json_set_str(header, "cwd", session_cwd(ns));
    json_del(header, "parentSession"); /* sessions of the other machine */
    json_del(header, "branchOf");
    rewrite_json(header, &from, &to);
    json_t *dirs = json_get_arr(header, "additionalDirectories");
    if (dirs) {
        json_t *keep = json_arr(), *d;
        json_arr_foreach(dirs, i, d) {
            if (json_is_str(d) && fs_is_dir(json_sv(d))) json_push_str(keep, json_sv(d));
            else st->dropped_dirs++;
        }
        if (json_len(keep)) json_set(header, "additionalDirectories", keep);
        else {
            json_free(keep);
            json_del(header, "additionalDirectories");
        }
    }
    if (json_get_str(header, "title")) {
        ns->title = xstrdup(json_get_str(header, "title"));
        ns->title_source = xstrdup(json_get_str(header, "titleSource") ? json_get_str(header, "titleSource") : "user");
    }
    json_free(ns->header);
    ns->header = header;
    header = NULL;
    while (json_len(entries)) {
        json_t *e = json_arr_remove(entries, 0);
        rewrite_json(e, &from, &to);
        json_push(ns->entries, e);
        st->entries++;
    }
    json_t *rec;
    json_arr_foreach(files, i, rec) {
        if (write_file_record(rec, adir, &from, &to, err) != 0) goto out;
        st->files++;
    }
    int rc = session_ensure_on_disk(ns);
    if (rc != 0) {
        *err = xasprintf("cannot write %s: %s", ns->file, strerror(-rc));
        goto out;
    }
    result = xstrdup(ns->file);
out:
    if (!result && adir) fs_rm_rf(adir);
    free(adir);
    if (ns) session_free(ns);
    strvec_free(&from);
    strvec_free(&to);
    strvec_free(&lines);
    json_free(meta);
    json_free(header);
    json_free(entries);
    json_free(files);
    return result;
}
