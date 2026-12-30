/* write + bash tools */
#include "tools.h"
#include "toolcmd.h"
#include "jobs.h"
#include "notify.h"
#include "services.h"
#include "vurl.h"
#include "iurl.h"
#include "coding/agents.h"
#include "prompt/template.h"

#include "config/settings.h"
#include "config/usage.h"
#include "core/fs.h"
#include "core/proc.h"
#include "shell.h"
#include "shjobs.h"
#include "artifacts.h"
#include "outsink.h"
#include "approval.h"
#include "patch.h"
#include "hashline.h"
#include "gh.h"
#include "fuzzy.h"

#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

/* ---------- write ---------- */

static char *node_fs_error(int err, const char *syscall, const char *path) { return fs_node_error(err, syscall, path); }

/* formatPathRelativeToCwd: cwd-relative inside cwd ("." for cwd itself), else absolute */
static char *rel_to_cwd(const char *abs, const char *cwd) {
    size_t cl = strlen(cwd);
    if (!strcmp(abs, cwd)) return xstrdup(".");
    if (cl == 1 && cwd[0] == '/') return xstrdup(abs[0] == '/' && abs[1] ? abs + 1 : abs);
    if (!strncmp(abs, cwd, cl) && abs[cl] == '/') return xstrdup(abs + cl + 1);
    return xstrdup(abs);
}

/* one chunk of a read line selector: L?N, L?N-[L?M], L?N..[L?M], L?N+K, or a -N tail */
static bool sel_chunk(const char *s, size_t n) {
    size_t i = 0;
    if (n >= 2 && s[0] == '-') {
        for (i = 1; i < n; i++)
            if (!isdigit((unsigned char)s[i])) return false;
        return true;
    }
    if (i < n && (s[i] == 'L' || s[i] == 'l')) i++;
    size_t d = i;
    while (i < n && isdigit((unsigned char)s[i])) i++;
    if (i == d) return false;
    if (i == n) return true;
    if (s[i] == '+') {
        i++;
        size_t k = i;
        while (i < n && isdigit((unsigned char)s[i])) i++;
        return i == n && i > k;
    }
    if (s[i] == '-') i++;
    else if (i + 1 < n && s[i] == '.' && s[i + 1] == '.') i += 2;
    else return false;
    if (i < n && (s[i] == 'L' || s[i] == 'l')) i++;
    while (i < n && isdigit((unsigned char)s[i])) i++;
    return i == n && (isdigit((unsigned char)s[n - 1]) || s[n - 1] == '.' || s[n - 1] == '-');
}

static bool sel_list(const char *s) {
    if (!*s) return false;
    for (const char *p = s;;) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        if (!sel_chunk(p, n)) return false;
        if (!c) return true;
        p = c + 1;
    }
}

/* splitPathAndSel(...).sel for a filesystem path: the trailing read selector, or NULL */
static char *read_selector_of(const char *path) {
    const char *colon = strrchr(path, ':');
    if (!colon || colon == path) return NULL;
    const char *cand = colon + 1;
    bool word = !strcasecmp(cand, "raw") || !strcasecmp(cand, "conflicts") || !strcasecmp(cand, "img");
    if (!word && !sel_list(cand)) return NULL;
    if (!strcasecmp(cand, "raw")) {
        /* `path:1-50:raw` */
        const char *inner = colon;
        while (inner > path && inner[-1] != ':') inner--;
        if (inner > path + 1) {
            char *ic = xstrndup(inner, (size_t)(colon - inner));
            bool lst = sel_list(ic);
            if (lst) {
                char *r = xasprintf("%s:%s", ic, cand);
                free(ic);
                return r;
            }
            free(ic);
        }
    } else if (!word) {
        /* `path:raw:1-50` */
        const char *inner = colon;
        while (inner > path && inner[-1] != ':') inner--;
        if (inner > path + 1 && (size_t)(colon - inner) == 3 && !strncasecmp(inner, "raw", 3))
            return xasprintf("%.3s:%s", inner, cand);
    }
    return xstrdup(cand);
}

/* unwrapHashlineHeaderPath: `[PATH]` / `[PATH#XXXX]` -> PATH */
static char *unwrap_header(const char *p) {
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) n--;
    if (n < 2 || p[0] != '[' || p[n - 1] != ']') return xstrdup(p);
    char *inner = xstrndup(p + 1, n - 2);
    size_t il = strlen(inner);
    bool tagged = il >= 5 && inner[il - 5] == '#';
    for (size_t i = il >= 4 ? il - 4 : 0; tagged && i < il; i++) tagged = isxdigit((unsigned char)inner[i]) != 0;
    if (tagged) inner[il - 5] = 0;
    if (!*inner || (!tagged && strchr(inner, '#'))) {
        free(inner);
        return xstrdup(p);
    }
    return inner;
}

/* assertWriteTargetAddressable: URI-like targets no router scheme handles */
static char *write_target_error(const char *target) {
    static const char *const KNOWN[] = {"skill", "rule",  "memory", "agent",      "history",  "local",
                                        "proc",  "cfg",   "ssh",    "security", "vault",      "issue",    "pr",
                                        "mr",    "mcp",   "omp",    "omc",      "help",       "attachment", "conflict",
                                        "jobs",  "file"};
    char *t = str_trim(target);
    char *msg = NULL;
    size_t sl = 0;
    if (isalpha((unsigned char)t[0])) {
        sl = 1;
        while (isalnum((unsigned char)t[sl]) || t[sl] == '+' || t[sl] == '.' || t[sl] == '-') sl++;
    }
    char *scheme = sl ? xstrndup(t, sl) : NULL;
    for (char *c = scheme; c && *c; c++) *c = (char)tolower((unsigned char)*c);
    bool known = false;
    for (size_t i = 0; scheme && i < sizeof KNOWN / sizeof KNOWN[0]; i++)
        if (!strcmp(scheme, KNOWN[i])) known = true;
    if (scheme && t[sl] == ':' && t[sl + 1] == '/' && t[sl + 2] == '/' && known) goto done;
    if (scheme && known && !strcmp(scheme, "local") && t[sl] == ':' && t[sl + 1] == '/') goto done; /* `local:/x` */
    if (scheme && t[sl] == ':' && t[sl + 1] == '/') {
        const char *rest = t + sl + 2;
        if (*rest == '/') rest++;
        char *sugg = known ? xasprintf(" Did you mean '%s://%s'?", scheme, rest) : xstrdup("");
        msg = xasprintf("Unknown URI-like write target '%s'.%s Prefix the path with './' to write it as a filesystem path.",
                        t, sugg);
        free(sugg);
    }
done:
    free(scheme);
    free(t);
    return msg;
}

static char *apply_text_convention(const char *abs, const char *content, bool *crlf_applied, bool *bom_applied) {
    *crlf_applied = *bom_applied = false;
    int fd = open(abs, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    char buf[8192];
    ssize_t n = read(fd, buf, sizeof buf);
    bool binary = n > 0 && memchr(buf, 0, (size_t)n) != NULL;
    bool bom = n >= 3 && (unsigned char)buf[0] == 0xEF && (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF;
    bool crlf = false;
    char prev = 0;
    while (n > 0 && !binary) {
        char *lf = memchr(buf, '\n', (size_t)n);
        if (lf) {
            crlf = (lf > buf ? lf[-1] : prev) == '\r';
            break;
        }
        prev = buf[n - 1];
        n = read(fd, buf, sizeof buf);
    }
    close(fd);
    if (binary) return NULL;
    sb_t b = SB_INIT;
    bool has_cr = strchr(content, '\r') != NULL;
    if (bom && *content && !str_starts(content, "\xEF\xBB\xBF")) {
        sb_append(&b, "\xEF\xBB\xBF");
        *bom_applied = true;
    }
    if (crlf && strchr(content, '\n') && !has_cr) {
        for (const char *p = content; *p; p++) {
            if (*p == '\n') sb_append(&b, "\r\n");
            else sb_putc(&b, *p);
        }
        *crlf_applied = true;
    } else {
        sb_append(&b, content);
    }
    if (!*crlf_applied && !*bom_applied) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

/* ---- write.ts read-projection guard ---- */

/* the last non-blank line of `content`, bounded in the raw text by CR or LF (owned), NULL when blank */
static char *last_content_line(const char *content) {
    size_t end = strlen(content), n = end;
    while (end && isspace((unsigned char)content[end - 1])) end--;
    if (!end) return NULL;
    size_t start = end;
    while (start && content[start - 1] != '\n' && content[start - 1] != '\r') start--;
    while (end < n && content[end] != '\n' && content[end] != '\r') end++;
    return xstrndup(content + start, end - start);
}

/* isReadProjectionNotice: a `read` truncation notice, or the column-cap notice of a page whose long lines are shown cut */
static bool ends_with_read_projection_notice(const char *content) {
    char *line = last_content_line(content);
    bool r = line && (hl_is_read_truncation_notice(line) || out_is_column_truncation_notice(line));
    free(line);
    return r;
}

/* JS string length (UTF-16 units) of `n` bytes */
static int64_t js_length(const char *s, size_t n) {
    int64_t units = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        units += cp >= 0x10000 ? 2 : 1;
        i += (size_t)k;
    }
    return units;
}

/* normalizeToLF(text).length: each CRLF collapses to one LF */
static int64_t lf_normalized_length(const char *s) {
    int64_t len = js_length(s, strlen(s));
    for (const char *p = s; (p = strstr(p, "\r\n")); p += 2) len--;
    return len;
}

/* readProjectionPayloadLength: length of the shown payload, everything up to but excluding the trailing notice and the
 * blank separator before it. A single line truncated just past the budget renders longer than its source yet covers
 * strictly less of it: the marker, not the rendered length, proves the page incomplete. */
static int64_t read_projection_payload_length(const char *content) {
    char *text = fz_normalize_to_lf(content);
    size_t end = strlen(text), payload_end = 0;
    bool found = false;
    while (end > 0) {
        size_t start = end;
        while (start && text[start - 1] != '\n') start--;
        char *line = xstrndup(text + start, end - start);
        char *trimmed = str_trim(line);
        bool blank = !*trimmed;
        bool notice = !blank && (hl_is_read_truncation_notice(line) || out_is_column_truncation_notice(line));
        free(trimmed);
        free(line);
        if (!blank) {
            found = notice;
            payload_end = start;
            break;
        }
        if (!start) break;
        end = start - 1;
    }
    int64_t r = -1;
    if (found) {
        while (payload_end > 0) { /* back over the blank lines separating the payload from the notice */
            size_t prev = payload_end > 1 ? payload_end - 1 : 0;
            while (prev && text[prev - 1] != '\n') prev--;
            char *line = xstrndup(text + prev, payload_end - 1 - prev);
            char *trimmed = str_trim(line);
            bool blank = !*trimmed;
            free(trimmed);
            free(line);
            if (!blank) break;
            payload_end = prev;
        }
        r = payload_end ? js_length(text, payload_end - 1) : 0;
    }
    free(text);
    return r;
}

/* assertNotShorterReadProjection: owned refusal message or NULL. `write_content` is the text after display prefixes
 * were stripped. */
static char *read_projection_refusal(const char *display, const char *raw_content, const char *current, const char *write_content) {
    int64_t raw_payload = read_projection_payload_length(raw_content);
    if (raw_payload < 0) return NULL;
    /* no source to discard, but the new file would be a silently incomplete copy ending in the notice (omp 4719ce36c0) */
    if (!current)
        return xasprintf("Refusing to create '%s' from an incomplete read projection: the content ends with an omp read truncation notice, "
                         "so the new file would be missing the omitted content and contain the notice. Re-read the omitted ranges and "
                         "write the complete file.",
                         display);
    /* A column-cap notice proves the page lossy at any length: a cut line ends in `…` in place of its tail, and a line one
     * column past the cap renders exactly as long as its source. So does a truncation notice carrying the column clause,
     * whose line-number prefixes pad the payload. */
    char *last = last_content_line(raw_content);
    bool column_cut = last && out_has_column_truncation_clause(last);
    free(last);
    if (!column_cut) {
        int64_t payload = !strcmp(write_content, raw_content) ? raw_payload : lf_normalized_length(write_content);
        if (payload >= lf_normalized_length(current)) return NULL;
    }
    return column_cut
               ? xasprintf("Refusing to overwrite '%s' with an incomplete read projection: the content ends with an omp read column-cap notice, so its cut "
                           "lines would replace the full ones. Re-read the cut lines in raw mode and write the complete file, or use edit for a partial change.",
                           display)
               : xasprintf("Refusing to overwrite '%s' with an incomplete read projection: the content ends with an omp read truncation notice and covers "
                           "less than the current source, so it would discard unseen content. Re-read the omitted ranges and write the complete file, or use "
                           "edit for a partial change.",
                           display);
}

static int write_bridge_text(void *ud, const char *abs, const char *content, char **err) {
    tool_env_t *env = ud;
    return env->bridge->write_text(env->bridge, abs, content, err);
}

static int write_local(tool_env_t *env, tool_ctx_t *ctx, const char *raw_path, const char *raw_content, tool_result_t *out) {
    char *path = unwrap_header(raw_path);
    if (!raw_content) {
        tool_result_error(out, "content is required for %s.", path);
        free(path);
        return 0;
    }
    bool stripped = false;
    char *clean = str_eq(env->edit_mode, "hashline") ? hl_strip_write_content(raw_content, &stripped) : xstrdup(raw_content);
    char *abs = NULL, *display = NULL, *final = NULL;
    char *terr = write_target_error(path);
    if (terr) {
        tool_result_error(out, "%s", terr);
        free(terr);
        goto done;
    }
    abs = tool_resolve_path(env, path);
    /* assertNotReadSelectorMisfire */
    if (strchr(path, ';') && !fs_exists(abs)) {
        strvec_t segs = str_split(path, ";");
        bool all = segs.n >= 2;
        for (size_t i = 0; all && i < segs.n; i++) {
            char *s = str_trim(segs.v[i]);
            char *sel = *s ? read_selector_of(s) : NULL;
            all = sel != NULL;
            free(sel);
            free(s);
        }
        size_t nseg = segs.n;
        strvec_free(&segs);
        if (all) {
            tool_result_error(out,
                              "write target '%s' is a semicolon-joined list of %zu read-tool selectors, not a filesystem "
                              "path — refusing to create it. write creates a single file; issue one read() per path to "
                              "read these ranges (e.g. read({ path: \"<one path>:<range>\" })).",
                              path, nseg);
            goto done;
        }
    }
    if (!*raw_content) {
        char *sel = read_selector_of(path);
        if (sel && !fs_exists(abs)) {
            tool_result_error(out,
                              "write target '%s' ends with a read-tool selector ':%s' and no such file exists — refusing "
                              "to create a literal file by that name. If you meant to read it, use read({ path: \"%s\" }). "
                              "If you truly intend to create this file, pass its contents in `content` (a non-empty write "
                              "is never blocked).",
                              path, sel, path);
            free(sel);
            goto done;
        }
        free(sel);
    }
    display = str_starts(path, "local://") ? xstrdup(path) : rel_to_cwd(abs, env->cwd);
    struct stat st;
    bool existed = stat(abs, &st) == 0;
    if (existed && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        const char *kind = S_ISCHR(st.st_mode)    ? "character device"
                           : S_ISBLK(st.st_mode)  ? "block device"
                           : S_ISFIFO(st.st_mode) ? "FIFO"
                           : S_ISSOCK(st.st_mode) ? "socket"
                                                  : "special file";
        tool_result_error(out, "Cannot write '%s': it is a %s, not a regular file or directory.", path, kind);
        goto done;
    }
    /* omp assertEditableFile: an existing generated file is not overwritten */
    if (existed && settings_bool("edit.blockAutoGenerated", true)) {
        char *guard = pe_auto_generated_file_message(abs, path);
        if (guard) {
            tool_result_error(out, "%s", guard);
            free(guard);
            goto done;
        }
    }
    bool crlf_applied = false, bom_applied = false;
    /* an ACP editor that advertises fs.writeTextFile owns editor-visible files (routeWriteThroughBridge): the write
     * goes as given (its buffer keeps its own line endings); OMP-owned artifacts (internal URLs, local://) stay local */
    bool bridged = env->bridge && env->bridge->write_text && !strstr(path, "://") &&
                   !(env->local_dir && str_starts(abs, env->local_dir));
    if (ends_with_read_projection_notice(raw_content)) { /* assertNotTruncatedFileReadProjection */
        char *current = NULL;
        if (bridged && env->bridge->read_text) { /* readCurrentWriteSource: the editor's buffer, else the disk */
            char *berr = NULL;
            current = env->bridge->read_text(env->bridge, abs, &berr);
            free(berr);
        }
        if (!current && existed && S_ISREG(st.st_mode)) current = fs_read(abs, NULL);
        char *refusal = read_projection_refusal(display, raw_content, current, clean);
        free(current);
        if (refusal) {
            tool_result_error(out, "%s", refusal);
            free(refusal);
            goto done;
        }
    }
    char *conv = !bridged && existed && S_ISREG(st.st_mode) ? apply_text_convention(abs, clean, &crlf_applied, &bom_applied) : NULL;
    final = conv ? conv : xstrdup(clean);
    size_t n = strlen(final);
    if (ctx && ctx->update) { /* emitWriteProgress */
        tool_result_t pr = {0};
        tool_result_textf(&pr, "Writing %zu bytes to %s...", n, display);
        pr.details = json_obj();
        json_set_str(pr.details, "resolvedPath", abs);
        ctx->update(ctx, &pr);
        tool_result_free(&pr);
    }
    if (bridged) {
        /* routeWriteThroughBridge: a write the client acknowledged but never persisted fails; the client may also have
         * transformed the text (format on save): what is on disk now is what callers see */
        char *berr = NULL, *back = NULL;
        if (pe_bridge_write_verified(abs, path, final, write_bridge_text, env, &back, &berr) != 0) {
            tool_result_error(out, "%s", berr ? berr : "write failed");
            free(berr);
            goto done;
        }
        if (back) { /* the bytes the client saved, after its format-on-save (omp 1e8267fc2d) */
            free(final);
            final = back;
            n = strlen(final);
        }
        goto written;
    }
    {
        char *dir = path_dirname(abs);
        fs_mkdir_p(dir, 0755);
        free(dir);
    }
    int fd = open(abs, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        char *m = node_fs_error(errno, "open", abs);
        tool_result_error(out, "%s", m);
        free(m);
        goto done;
    }
    size_t off = 0;
    int werr = 0;
    while (off < n) {
        ssize_t w = write(fd, final + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            werr = errno;
            break;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0 && !werr) werr = errno;
    if (werr) {
        char *m = node_fs_error(werr, "write", abs);
        tool_result_error(out, "%s", m);
        free(m);
        goto done;
    }
written:;
    /* shebang: chmod a+x */
    bool made_exec = false;
    if (str_starts(final, "#!") && !str_starts(final, "#![")) {
        struct stat s2;
        if (stat(abs, &s2) == 0) {
            mode_t cur = s2.st_mode & 07777, nm = cur | 0111;
            if (nm != cur && chmod(abs, nm) == 0 && stat(abs, &s2) == 0) made_exec = (s2.st_mode & 0111) == 0111;
        }
    }
    sb_t b = SB_INIT;
    if (str_eq(env->edit_mode, "hashline")) {
        char *lf = fz_normalize_to_lf(str_starts(final, "\xEF\xBB\xBF") ? final + 3 : final);
        const char *tag = edit_store_record(&env->store, abs, lf, 0, 0);
        sb_appendf(&b, "[%s#%s]\n", display, tag);
        free(lf);
    }
    sb_appendf(&b, "Successfully wrote %zu bytes to %s", n, display);
    if (stripped) sb_append(&b, "\nNote: auto-stripped hashline display prefixes from content before writing.");
    if (crlf_applied || bom_applied)
        sb_appendf(&b, "\nNote: kept the replaced file's %s%s%s.", crlf_applied ? "CRLF line endings" : "",
                   crlf_applied && bom_applied ? " and " : "", bom_applied ? "UTF-8 BOM" : "");
    if (made_exec) sb_append(&b, "\n[Notice: Made executable via chmod +x]");
    if (env->after_write) {
        char *diag = env->after_write(env, abs);
        if (diag) {
            sb_appendf(&b, "\n\n%s", diag); /* omp: diagnostics notice at the message boundary */
            free(diag);
        }
    }
    tool_result_text(out, sb_cstr(&b));
    sb_free(&b);
    out->details = json_obj();
    json_set_str(out->details, "resolvedPath", abs);
    if (made_exec) json_set_bool(out->details, "madeExecutable", true);
done:
    free(final);
    free(clean);
    free(abs);
    free(display);
    free(path);
    return 0;
}

static int write_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    /* after the batch's earlier commands and its earlier calls on this file; writes to other files run alongside */
    if (!tools_wait_touched(ctx, self, TOOL_EFFECT_WRITE, args)) return 0;
    tool_env_t *env = self->ud;
    const char *path = json_get_str(args, "path");
    const char *raw_content = json_get_str(args, "content");
    const char *content = raw_content;
    if (!path) {
        tool_result_error(out, "path is required");
        return 0;
    }
    /* coordination writes (peer messages, background-work cancellation) and replies touch no files: the flag tells
     * the prewalk gate the write was not implementation work (write.ts fileFreeDetails) */
    bool touches_no_files = str_starts(path, "agent://") || !strncasecmp(path, "out:", 4) ||
                            (str_starts(path, "proc://") && str_ends(path, "/kill"));
    bool handled = false;
    if (vurl_is(path)) {
        vurl_write(env, path, content, out);
        handled = true;
    } else if (iurl_write(env, path, content, out)) {
        handled = true;
    }
    if (handled) {
        /* proc:// service stdin and mode writes change no files either (omp 60ef4a2e80) */
        if (str_starts(path, "proc://") && !out->is_error) touches_no_files = true;
        if (touches_no_files) {
            if (!json_is_obj(out->details)) {
                json_free(out->details);
                out->details = json_obj();
            }
            json_set_bool(out->details, "touchesNoFiles", true);
        }
        return 0;
    }
    if (!content) content = "";
    if (!str_starts(path, "ssh://")) return write_local(env, ctx, path, raw_content, out);
    char *err = NULL;
    size_t n = strlen(content);
    if (ends_with_read_projection_notice(raw_content)) {
        /* not shorter than the resource a read projected; a missing target would be an incomplete copy, as a new disk file */
        char *current = NULL;
        size_t clen = 0;
        bool is_dir = false, missing = false;
        if (ssh_fetch_ex(env, path, &current, &clen, &is_dir, &missing, &err) != 0 && !missing) {
            tool_result_error(out, "%s", err ? err : "ssh:// read failed");
            free(err);
            return 0;
        }
        free(err);
        err = NULL;
        char *refusal = read_projection_refusal(path, raw_content, current, content);
        free(current);
        if (refusal) {
            tool_result_error(out, "%s", refusal);
            free(refusal);
            return 0;
        }
    }
    if (ssh_store(env, path, content, n, &err) != 0) {
        tool_result_error(out, "%s", err);
    } else {
        size_t lines = n ? str_count(content, "\n") + (content[n - 1] != '\n') : 0;
        tool_result_textf(out, "Successfully wrote %zu bytes to %s", n, path); /* omp handler-written URL result */
        out->details = json_obj();
        json_set_str(out->details, "path", path);
        json_set_int(out->details, "lines", (int64_t)lines);
    }
    free(err);
    return 0;
}

/* WriteTool.description: the archive/SQLite target grammar lives in help://read/sources; it is inlined when that doc
 * is unreachable (`read` off: docTopicsReadable) */
static char *write_description(bool read_active) {
    json_t *ctx = json_obj();
    json_set_bool(ctx, "readActive", read_active);
    char *d = tool_prompt("write", ctx);
    json_free(ctx);
    return d;
}

void write_set_read_active(agent_tool_t *t, bool read_active) {
    char *d = write_description(read_active);
    free(t->description);
    t->description = d;
}

agent_tool_t *tool_write_new(tool_env_t *env) {
    char *desc = write_description(true);
    json_t *s = schema_lit("{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":"
                           "\"string\"}},\"required\":[\"path\",\"content\"],\"additionalProperties\":false}");
    agent_tool_t *t = agent_tool_new("write", "Write", desc, s, write_execute);
    t->strict = TOOL_STRICT;
    t->effect = TOOL_EFFECT_WRITE; /* a write for later calls of its batch, whatever its tier (local:// needs none, omp eefe1ff73d) */
    t->touched_files = tools_write_touched;
    free(desc);
    t->ud = env;
    return t;
}

/* ---------- bash ---------- */

typedef struct {
    tool_ctx_t *ctx;
    out_sink_t *sink;
    size_t pushed; /* raw bytes fed to the sink */
    int64_t last_emit;
    toolcmd_run_t *tc_run; /* the call's tool command run (NULL: none): every frame carries its dispatches so far */
    pthread_mutex_t mu;    /* output (reader thread) and dispatch changes (command threads) both emit frames */
} bash_stream_t;

#define CARD_TOOL_COMMANDS 10 /* tool command calls a live frame carries */

/* one live frame of the card: the output preview, details.toolCommands while the run dispatched any (bash.ts
 * withReplies). Called with s->mu held. */
static void bash_emit_frame(bash_stream_t *s) {
    char *pv = out_sink_preview(s->sink);
    tool_result_t partial = {0};
    tool_result_text(&partial, pv);
    json_t *recs = s->tc_run ? toolcmd_run_records(s->tc_run) : NULL;
    if (json_len(recs)) {
        partial.details = json_obj();
        /* a loop can make thousands of calls: a frame carries the latest and counts the rest, the result has them all */
        size_t n = json_len(recs), omitted = n > CARD_TOOL_COMMANDS ? n - CARD_TOOL_COMMANDS : 0;
        if (omitted) {
            json_t *latest = json_arr();
            for (size_t i = omitted; i < n; i++) json_push(latest, json_clone(json_at(recs, i)));
            json_free(recs);
            recs = latest;
        }
        json_set(partial.details, "toolCommands", recs);
        if (omitted) json_set_int(partial.details, "toolCommandsOmitted", (int64_t)omitted);
        recs = NULL;
    }
    json_free(recs);
    s->ctx->update(s->ctx, &partial);
    tool_result_free(&partial);
    free(pv);
}

static void bash_on_output(void *ud, int stream, const char *data, size_t len) {
    bash_stream_t *s = ud;
    UNUSED(stream);
    pthread_mutex_lock(&s->mu);
    out_sink_push(s->sink, data, len);
    s->pushed += len;
    int64_t now = mono_ms();
    if (s->ctx && s->ctx->update && now - s->last_emit >= 50) {
        s->last_emit = now;
        bash_emit_frame(s);
    }
    pthread_mutex_unlock(&s->mu);
}

/* a tool command dispatch started, progressed or finished: re-emit the run's frame (the nested card moves) */
static void bash_on_tool_command(void *ud) {
    bash_stream_t *s = ud;
    pthread_mutex_lock(&s->mu);
    if (s->ctx && s->ctx->update) bash_emit_frame(s); /* output throttling stays keyed to output frames */
    pthread_mutex_unlock(&s->mu);
}

/* an internal-URL style target (`local://x`): never a host directory */
static bool has_url_scheme(const char *s) {
    if (!isalpha((unsigned char)*s)) return false;
    while (isalnum((unsigned char)*s) || *s == '+' || *s == '-' || *s == '.') s++;
    return str_starts(s, "://");
}

/* extractLeadingCdTarget: a leading `cd <path> && rest` or `cd <path>; rest` → (literal path, rest, separator ';' or '&').
 * Bails (false) on anything but exactly `cd`, one path token and a top-level `&&`/`;`: redirects, extra arguments,
 * paths needing expansion (unquoted `$`, backticks, parentheses, globs, braces; `$`/backticks inside double quotes), directory-stack operands, named-user tildes, line continuations, `;;`/`;&` case terminators. */
bool bash_extract_leading_cd(const char *cmd, char **dir, char **rest, char *sep) {
    if (strncmp(cmd, "cd", 2) != 0 || (cmd[2] != ' ' && cmd[2] != '\t')) return false;
    size_t i = 2;
    while (cmd[i] == ' ' || cmd[i] == '\t') i++;
    bool unquoted_tilde = cmd[i] == '~';
    sb_t path = SB_INIT;
    bool in_single = false, in_double = false;
    for (; cmd[i]; i++) {
        char ch = cmd[i];
        if (in_single) {
            if (ch == '\'') in_single = false;
            else sb_putc(&path, ch);
            continue;
        }
        if (in_double) {
            if (ch == '\\' && cmd[i + 1]) {
                char next = cmd[i + 1];
                if (next == '\n' || next == '\r') goto fail;
                if (next == '"' || next == '\\' || next == '$' || next == '`') {
                    sb_putc(&path, next);
                    i++;
                    continue;
                }
            }
            if (ch == '"') in_double = false;
            else if (ch == '$' || ch == '`') goto fail;
            else sb_putc(&path, ch);
            continue;
        }
        if (ch == '\'') {
            in_single = true;
            continue;
        }
        if (ch == '"') {
            in_double = true;
            continue;
        }
        if (ch == '\\' && cmd[i + 1]) {
            if (cmd[i + 1] == '\n' || cmd[i + 1] == '\r') goto fail;
            sb_putc(&path, cmd[++i]);
            continue;
        }
        if (strchr("$`()*?[]{}", ch)) goto fail; /* CD_TARGET_EXPANSION_CHARS: the shell expands these */
        if (strchr(" \t\n\r&|;<>", ch)) break;
        sb_putc(&path, ch);
    }
    if (in_single || in_double || !path.len) goto fail;
    {
        /* directory-stack operands (`-`, `+N`, `-N`) and named-user tildes are the shell's own */
        const char *p = sb_cstr(&path);
        bool stack = !strcmp(p, "-") || ((p[0] == '+' || p[0] == '-') && p[1] && !p[1 + strspn(p + 1, "0123456789")]);
        if (stack || (unquoted_tilde && strcmp(p, "~") != 0 && !str_starts(p, "~/"))) goto fail;
    }
    while (cmd[i] == ' ' || cmd[i] == '\t') i++;
    if (cmd[i] == '&' && cmd[i + 1] == '&') {
        *sep = '&';
        i += 2;
    } else if (cmd[i] == ';' && cmd[i + 1] != ';' && cmd[i + 1] != '&') {
        *sep = ';';
        i++;
    } else {
        goto fail;
    }
    while (cmd[i] == ' ' || cmd[i] == '\t') i++;
    *dir = sb_detach(&path);
    *rest = xstrdup(cmd + i);
    return true;
fail:
    sb_free(&path);
    return false;
}

#define BASH_TIMEOUT_DESC                                                                                              \
    "timeout in seconds; 0 disables the command deadline unless tools.maxTimeout caps it; nonzero values are clamped to 1-3600"

/* formatBackgroundNotice: `reason` names why the call left the foreground before its threshold (`incoming message`) */
char *tool_background_notice(const char *jid, double tsec, const char *reason) {
    char *deadline = tsec > 0 ? xasprintf("deadline %.0fs total", tsec) : xstrdup("no deadline");
    char *r = xasprintf("[backgrounded as %s%s%s%s, %s; result arrives as follow-up; never poll]", jid, reason ? " (" : "",
                        reason ? reason : "", reason ? ")" : "", deadline);
    free(deadline);
    return r;
}

static void background_result(tool_result_t *out, const char *jid, const char *preview, const strvec_t *notices, double tsec,
                              const char *reason) {
    sb_t b = SB_INIT;
    size_t pl = preview ? strlen(preview) : 0;
    while (pl && isspace((unsigned char)preview[pl - 1])) pl--;
    if (pl) {
        sb_appendn(&b, preview, pl);
        sb_append(&b, "\n\n");
    }
    for (size_t i = 0; notices && i < notices->n; i++) sb_appendf(&b, "%s\n", notices->v[i]);
    if (notices && notices->n) sb_putc(&b, '\n');
    char *n = tool_background_notice(jid, tsec, reason);
    sb_append(&b, n);
    free(n);
    tool_result_text(out, sb_cstr(&b));
    sb_free(&b);
    out->details = json_obj();
    json_t *as = json_obj();
    json_set_str(as, "state", "running");
    json_set_str(as, "jobId", jid);
    json_set_str(as, "type", "bash");
    json_set(out->details, "async", as);
    if (tsec > 0) json_set_int(out->details, "timeoutSeconds", (int64_t)tsec);
    else json_set_bool(out->details, "timeoutDisabled", true);
}

/* completed foreground command -> tool result (omp BashTool #buildCompletedResult / #throwIfUnfinished) */
/* utils/image-temp.ts appendImageLinks: each image saved under the temp dir as omc-image-<Bun.hash>.<ext> (omp names
 * it omp-image-…, like generate_image) and one `Image saved: <path>` line per image after the output text */
static char *append_image_links(char *text, const json_t *images) {
    if (!json_len(images)) return text;
    const char *tmp = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = getenv("TMP");
#endif
    if (!tmp || !*tmp) tmp = "/tmp";
    sb_t lines = SB_INIT;
    const json_t *im;
    json_arr_foreach(images, i, im) {
        const char *mt = json_get_str(im, "mimeType"), *data = json_get_str(im, "data");
        const char *ext = str_eq(mt, "image/jpeg") ? "jpg" : str_eq(mt, "image/gif") ? "gif" : str_eq(mt, "image/webp") ? "webp" : "png";
        size_t n = 0;
        unsigned char *raw = data ? base64_decode(data, strlen(data), &n) : NULL;
        char *p = xasprintf("%s/omc-image-%llx.%s", tmp, (unsigned long long)gh_wyhash(raw ? raw : (const unsigned char *)"", raw ? n : 0, 0), ext);
        fs_write_atomic(p, raw ? (const void *)raw : "", raw ? n : 0, 0644);
        free(raw);
        sb_appendf(&lines, "%sImage saved: %s", lines.len ? "\n" : "", p);
        free(p);
    }
    char *r = !*text ? sb_detach(&lines) : xasprintf("%s%s%s", text, text[strlen(text) - 1] == '\n' ? "" : "\n", sb_cstr(&lines));
    sb_free(&lines);
    free(text);
    return r;
}

static void bash_finish(tool_env_t *env, tool_result_t *out, proc_result_t *r, bash_stream_t *bs, double tsec, double req_tsec,
                        int64_t timeout_ms, const char *cwd, int64_t dur, const strvec_t *notices, const json_t *images) {
    if (r->spawn_errno && !r->out_len && !bs->pushed) {
        tool_result_error(out, "Failed to spawn shell: %s", strerror(r->spawn_errno));
        return;
    }
    /* output the streaming callbacks did not deliver (e.g. a held-back tail when the shell exits) */
    if (r->out && r->out_len > bs->pushed && !r->truncated) out_sink_push(bs->sink, r->out + bs->pushed, r->out_len - bs->pushed);
    bool timed_out = r->timed_out, cancelled = r->cancelled && !r->timed_out;
    char *tnotice = timed_out ? tool_timeout_notice(timeout_ms) : NULL;
    out_summary_t sum;
    out_sink_dump(bs->sink, timed_out ? tnotice : cancelled ? "cancelled" : NULL, &sum);
    free(tnotice);
    sum.output = append_image_links(sum.output, images);
    char *errn = sum.artifact_error ? xasprintf("\n\n[Full output was not saved completely (artifact %s failed)]", sum.artifact_error)
                                    : xstrdup("");
    if (cancelled) {
        /* omp throws: the local executor output already leads with `[cancelled]` */
        char *msg = str_starts(sum.output, "[cancelled]") ? xstrdup(sum.output)
                    : *sum.output                         ? xasprintf("%s\n\n[aborted]", sum.output)
                                                          : xstrdup("[aborted]");
        tool_result_textf(out, "%s%s", msg, errn);
        out->is_error = true;
        free(msg);
        free(errn);
        out_summary_free(&sum);
        return;
    }
    int exit_code = r->term_signal ? 128 + r->term_signal : r->exit_code;
    bool failed = !timed_out && exit_code != 0;
    sb_t b = SB_INIT;
    /* a failed exit gets its own notice; a clean one says so, or an empty result reads like a broken command */
    sb_append(&b, *sum.output ? sum.output : !timed_out && exit_code == 0 ? "(no output, exit code 0)" : "(no output)");
    bool wall_notice = dur >= 1000;
    if (wall_notice || (notices && notices->n)) {
        sb_append(&b, "\n");
        if (wall_notice) {
            char *w = tool_wall_time_notice(dur);
            sb_appendf(&b, "\n%s", w);
            free(w);
        }
        for (size_t i = 0; notices && i < notices->n; i++)
            if (notices->v[i] && *notices->v[i]) sb_appendf(&b, "\n%s", notices->v[i]);
    }
    if (failed) {
        char *x = tool_exit_code_notice(exit_code);
        sb_appendf(&b, "\n\n%s", x);
        free(x);
    }
    if (timed_out) {
        char *m = tool_timeout_notice(tsec > 0 ? (int64_t)(tsec * 1000) : 0);
        char *lead = xasprintf("[%s]\n", m);
        /* the sink's own leading notice: exactly once in the text sent */
        if (strncmp(sum.output, lead, strlen(lead) - 1) || (sum.output[strlen(lead) - 1] && sum.output[strlen(lead) - 1] != '\n'))
            sb_appendf(&b, "\n\n[%s]", m);
        free(lead);
        free(m);
    }
    /* final-defense inline cap (spill threshold + notice slack); reuses the sink's artifact */
    size_t cap = tool_spill_threshold() + OUT_INLINE_CAP_SLACK_BYTES;
    char *aid = NULL;
    if (b.len > cap && !sum.artifact_error)
        aid = sum.artifact_id ? xstrdup(sum.artifact_id) : artifacts_save(env->artifacts, "bash-original", b.s, b.len);
    char *text = out_enforce_inline_cap(b.s ? b.s : "", b.len, cap, aid, NULL);
    free(aid);
    tool_result_text(out, text);
    free(text);
    sb_free(&b);
    out->is_error = timed_out || failed;
    out->details = json_obj();
    json_set_bool(out->details, "wallTimeNoticeEmitted", wall_notice);
    if (tsec > 0) json_set_int(out->details, "timeoutSeconds", (int64_t)tsec);
    else json_set_bool(out->details, "timeoutDisabled", true);
    if (req_tsec >= 0 && req_tsec != tsec) json_set_num(out->details, "requestedTimeoutSeconds", req_tsec);
    json_set_int(out->details, "wallTimeMs", dur);
    if (failed) json_set_int(out->details, "exitCode", exit_code);
    if (timed_out) json_set_bool(out->details, "timedOut", true);
    json_t *meta = NULL;
    out_meta_from_summary(&meta, &sum, "tail", 1, 0);
    if (meta) json_set(out->details, "meta", meta);
    free(errn);
    out_summary_free(&sum);
}

/* ENDED_BY_EXIT_NOTICE when the command ended the session shell (`exit`, errexit; omp d84d8de6d5), then
 * formatShellResetNotice: what the command changed in the session shell that the next call starts without, a `cd`
 * (calls start in the session cwd) and `set -e` (omp cc3a18faa4) */
static void bash_reset_notice(const proc_result_t *r, const char *session_cwd, strvec_t *notices) {
    if (r->exited) strvec_push(notices, "[ended by exit/errexit]");
    if (!r->moved_cwd && !r->errexit) return;
    sb_t b = SB_INIT;
    sb_append(&b, "[next call: ");
    if (r->moved_cwd) sb_appendf(&b, "cwd \xe2\x86\x92 %s", session_cwd);
    if (r->errexit) sb_appendf(&b, "%sset -e off", r->moved_cwd ? ", " : "");
    sb_putc(&b, ']');
    strvec_push_own(notices, sb_detach(&b));
}

static const char *blank_null(const char *s) {
    if (!s) return NULL;
    while (isspace((unsigned char)*s)) s++;
    return *s ? s : NULL;
}

static void bash_service(tool_env_t *env, tool_ctx_t *ctx, const char *name, const char *cmd, const char *cwd, const strvec_t *senv,
                         const json_t *args,
                         strvec_t *notices, tool_result_t *out) {
    const json_t *rj = json_get(args, "ready");
    service_ready_t ready = {0};
    bool has_ready = false;
    if (json_is_obj(rj)) {
        ready.log = blank_null(json_get_str(rj, "log"));
        ready.host = blank_null(json_get_str(rj, "host"));
        ready.port = (int)json_d2i(json_get_num(rj, "port", 0));
        ready.timeout = json_get_num(rj, "timeout", 0);
        /* normalizeReady: a readiness condition needs a log pattern or a port */
        has_ready = ready.log || ready.port != 0;
    }
    bool pty = json_get_bool(args, "pty", true);
    json_t *snap = NULL;
    bool timed_out = false;
    char *err = NULL;
    const char *notify = blank_null(json_get_str(args, "notify"));
    if (services_start(env->jobs, env->cwd, name, cmd, cwd, pty, has_ready ? &ready : NULL, notify, senv, ctx ? ctx->cancel : NULL,
                       &snap, &timed_out, &err) != 0) {
        tool_result_error(out, "%s", err ? err : "service start failed");
        free(err);
        return;
    }
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s: %s", json_get_str(snap, "name"), json_get_str(snap, "state"));
    if (json_get(snap, "pid")) sb_appendf(&b, " pid=%lld", (long long)json_get_int(snap, "pid", 0));
    if (json_get(snap, "readyAt")) sb_append(&b, " ready");
    if (timed_out)
        sb_appendf(&b, "\n[not ready: timed out after %gs]", ready.timeout > 0 ? ready.timeout : 30);
    for (size_t i = 0; i < notices->n; i++) sb_appendf(&b, "\n%s", notices->v[i]);
    if (notify) sb_appendf(&b, "\n[/%s/ matches arrive as follow-ups]", notify);
    char *log = services_logs(env->cwd, name);
    if (*log) sb_appendf(&b, "\n%s", log);
    free(log);
    tool_result_text(out, sb_cstr(&b));
    sb_free(&b);
    const char *st = json_get_str(snap, "state");
    out->details = json_obj();
    json_t *sv = json_obj();
    json_set_str(sv, "name", name);
    json_set_str(sv, "state", st);
    json_set_bool(sv, "ready", json_get(snap, "readyAt") || str_eq(st, "running"));
    json_set_bool(sv, "timedOut", timed_out);
    if (json_get(snap, "pid")) json_set_int(sv, "pid", json_get_int(snap, "pid", 0));
    json_set(out->details, "service", sv);
    out->is_error = has_ready && str_eq(st, "failed") && !json_get(snap, "readyAt");
    json_free(snap);
}

/* omp ctx.toolCall.steeringSignal: queued steering (or a peer interrupt) outside interruptMode "wait" */
static bool steer_signal(tool_ctx_t *ctx) {
    return ctx && agent_tool_steering_signal(ctx->agent);
}

/* the interruptible `wait`'s signal: queued steering or a peer interrupt cuts it short in either interruptMode */
static bool steer_queued(tool_ctx_t *ctx) {
    return ctx && agent_tool_interrupted(ctx->agent);
}

/* applyPatchShellInput (omp 04833e5623): the patch text of a Codex-style `apply_patch` shell call (`apply_patch <<'EOF'
 * … EOF`, `apply_patch '<patch>'`, `apply_patch "<patch>"`), taken literally. *is_call false when the command does not run
 * apply_patch; NULL with *is_call true for any other apply_patch command. Owned. */
/* ---------- stray line continuations after heredoc operators (omp 362e328e68) ----------
 * `cmd <<EOF && \` continues the line, so bash reads the body only after the next line, which runs as a command.
 * Without the `\` the body starts on the next line and the operator still chains the command after the delimiter.
 * The scan finds the first `\`-newline after `&&`, `||`, `|` or `|&` while a here-document waits for its body (outside
 * subshells and substitutions); omc has no bash parser of its own, so real bash (`bash -n`) decides whether the
 * repaired script parses. */

/* offset of the first such `\` in s, or -1 */
static ptrdiff_t heredoc_cont_at(const char *s) {
    size_t n = strlen(s);
    strvec_t pending = {0}; /* delimiters waiting for their bodies ("-" prefix: <<- strips tabs) */
    int depth = 0;          /* (, $(, ${, ` nesting */
    int last_op = 0;        /* the last token was && || | |& */
    bool word_start = true;
    ptrdiff_t hit = -1;
    for (size_t i = 0; i < n && hit < 0;) {
        char c = s[i];
        if (c == '\\') {
            if (i + 1 < n && s[i + 1] == '\n') {
                if (pending.n && depth == 0 && last_op) hit = (ptrdiff_t)i;
                i += 2;
                continue;
            }
            last_op = 0;
            word_start = false;
            i += 2;
            continue;
        }
        if (c == '\'' || (c == '$' && i + 1 < n && s[i + 1] == '\'')) {
            bool ansi = c == '$';
            i += ansi ? 2 : 1;
            while (i < n && s[i] != '\'') i += ansi && s[i] == '\\' && i + 1 < n ? 2 : 1;
            i++;
            last_op = 0;
            word_start = false;
            continue;
        }
        if (c == '"') {
            i++;
            while (i < n && s[i] != '"') i += s[i] == '\\' && i + 1 < n ? 2 : 1;
            i++;
            last_op = 0;
            word_start = false;
            continue;
        }
        if (c == '#' && word_start) {
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (c == '\n') {
            i++;
            last_op = 0;
            word_start = true;
            /* the bodies of the here-documents this line opened */
            for (size_t d = 0; d < pending.n; d++) {
                bool strip = pending.v[d][0] == '-';
                const char *delim = pending.v[d] + 1;
                while (i < n) {
                    size_t e = i;
                    while (e < n && s[e] != '\n') e++;
                    size_t b = i;
                    if (strip)
                        while (b < e && s[b] == '\t') b++;
                    bool end = e - b == strlen(delim) && !memcmp(s + b, delim, e - b);
                    i = e < n ? e + 1 : e;
                    if (end) break;
                }
            }
            strvec_free(&pending);
            continue;
        }
        if (c == ' ' || c == '\t') {
            i++;
            word_start = true;
            continue;
        }
        if (c == '(' || (c == '$' && i + 1 < n && (s[i + 1] == '(' || s[i + 1] == '{'))) {
            depth++;
            i += c == '$' ? 2 : 1;
            last_op = 0;
            word_start = true;
            continue;
        }
        if (c == ')' || (c == '}' && depth > 0)) {
            if (depth > 0) depth--;
            i++;
            last_op = 0;
            word_start = false;
            continue;
        }
        if (c == '`') { /* a command substitution: skipped to its closing backtick */
            i++;
            while (i < n && s[i] != '`') i += s[i] == '\\' && i + 1 < n ? 2 : 1;
            i++;
            last_op = 0;
            word_start = false;
            continue;
        }
        if ((c == '&' && i + 1 < n && s[i + 1] == '&') || (c == '|' && i + 1 < n && (s[i + 1] == '|' || s[i + 1] == '&'))) {
            i += 2;
            last_op = 1;
            word_start = true;
            continue;
        }
        if (c == '|') {
            i++;
            last_op = 1;
            word_start = true;
            continue;
        }
        if (c == '<' && i + 1 < n && s[i + 1] == '<' && !(i + 2 < n && s[i + 2] == '<')) {
            i += 2;
            bool strip = i < n && s[i] == '-';
            if (strip) i++;
            while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
            /* the delimiter word, quotes removed */
            sb_t d = SB_INIT;
            while (i < n && !strchr(" \t\n;&|<>()", s[i])) {
                if (s[i] == '\'' || s[i] == '"') {
                    char q = s[i++];
                    while (i < n && s[i] != q) sb_putc(&d, s[i++]);
                    i++;
                } else if (s[i] == '\\' && i + 1 < n) {
                    sb_putc(&d, s[i + 1]);
                    i += 2;
                } else sb_putc(&d, s[i++]);
            }
            if (d.len) strvec_push_own(&pending, xasprintf("%c%s", strip ? '-' : '+', d.s));
            sb_free(&d);
            last_op = 0;
            word_start = false;
            continue;
        }
        if (c == ';' || c == '&' || c == '<' || c == '>') word_start = true;
        else word_start = false;
        last_op = 0;
        i++;
    }
    strvec_free(&pending);
    return hit;
}

/* repairHeredocContinuations: `src` with each such `\` dropped (owned), or NULL when nothing needs repair or the result
 * does not parse */
char *bash_repair_heredoc_continuations(const char *src) {
    if (!strstr(src, "<<") || !strstr(src, "\\\n")) return NULL;
    char *fixed = NULL;
    for (int guard = 0; guard < 256; guard++) { /* one repair per scan: a misread body desynchronizes the rest */
        const char *cur = fixed ? fixed : src;
        ptrdiff_t at = heredoc_cont_at(cur);
        if (at < 0) break;
        char *next = xasprintf("%.*s%s", (int)at, cur, cur + at + 1);
        free(fixed);
        fixed = next;
    }
    if (!fixed) return NULL;
    const char *sh = proc_shell_path();
    if (!str_ends(sh, "bash") && !str_ends(sh, "bash.exe")) {
        free(fixed);
        return NULL;
    }
    const char *argv[] = {sh, "-n", NULL};
    proc_opts_t o = {.stdin_data = fixed, .stdin_len = strlen(fixed), .timeout_ms = 5000, .merge_stderr = true};
    proc_result_t r = {0};
    bool ok = proc_run(argv, &o, &r) == 0 && !r.timed_out && r.exit_code == 0 && !r.term_signal;
    proc_result_free(&r);
    if (!ok) {
        free(fixed);
        return NULL;
    }
    return fixed;
}

static bool sp_ch(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
static char *apply_patch_shell_input(const char *command, bool *is_call) {
    const char *p = command;
    while (sp_ch(*p)) p++;
    *is_call = false;
    if (strncmp(p, "apply_patch", 11) || (p[11] && !sp_ch(p[11]))) return NULL;
    *is_call = true;
    const char *q = p + 11;
    const char *end = command + strlen(command);
    const char *te = end; /* trimmed end */
    while (te > q && sp_ch(te[-1])) te--;
    const char *h = q;
    while (sp_ch(*h)) h++;
    if (h[0] == '<' && h[1] == '<') {
        h += 2;
        if (*h == '-') h++;
        while (sp_ch(*h)) h++;
        char quote = 0;
        if (*h == '\'' || *h == '"') quote = *h++;
        const char *ds = h;
        if (!(isalpha((unsigned char)*h) || *h == '_')) return NULL;
        while (isalnum((unsigned char)*h) || *h == '_' || *h == '-') h++;
        size_t dl = (size_t)(h - ds);
        if (quote) {
            if (*h != quote) return NULL;
            h++;
        }
        while (*h == ' ' || *h == '\t') h++;
        if (*h != '\n') return NULL;
        const char *body = h + 1;
        /* the last line (before trailing whitespace) is the delimiter, optionally indented */
        const char *ls = te;
        while (ls > body && ls[-1] != '\n') ls--;
        if (ls <= body) return NULL;
        const char *d = ls;
        while (*d == ' ' || *d == '\t') d++;
        const char *de = te;
        while (de > d && (de[-1] == ' ' || de[-1] == '\t')) de--;
        if ((size_t)(de - d) != dl || strncmp(d, ds, dl)) return NULL;
        return xstrndup(body, (size_t)(ls - 1 - body));
    }
    if (q == h) return NULL; /* `apply_patch` needs whitespace before a quoted argument */
    if (*h == '\'') {
        const char *e = strchr(h + 1, '\'');
        if (!e || e + 1 != te) return NULL;
        return xstrndup(h + 1, (size_t)(e - h - 1));
    }
    if (*h == '"') {
        sb_t b = SB_INIT;
        const char *r = h + 1;
        for (; *r && *r != '"'; r++) {
            if (*r == '\\' && r[1]) {
                r++;
                if (*r == '\n') continue;
                if (!strchr("\\\"$`", *r)) sb_putc(&b, '\\');
                sb_putc(&b, *r);
            } else {
                sb_putc(&b, *r);
            }
        }
        if (*r != '"' || r + 1 != te) {
            sb_free(&b);
            return NULL;
        }
        return sb_detach(&b);
    }
    return NULL;
}

static int bash_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    tool_env_t *env = self->ud;
    const char *command = json_get_str(args, "command");
    if (!command || !*command) {
        tool_result_error(out, "command is required");
        return 0;
    }
    /* commands run beside the batch's other commands and reads (an overlapping run on the session shell runs in a copy
     * of it) but after its earlier writes (edits, writes, a `wait`); a pty takes over the terminal UI, so it follows
     * every earlier call */
    if (!(json_get_bool(args, "pty", false) ? tools_wait_every(ctx) : tools_wait_observed(ctx, TOOL_EFFECT_EXEC))) return 0;
    /* the Windows `powershell` tool runs here too: one PowerShell process per call, in the foreground, without the
     * bash-only parts (tool commands, shellCommandPrefix, client terminals, services, jobs); its schema has none of
     * those arguments */
    bool ps = str_eq(self->name, "powershell");
    bool launch = settings_bool("launch.enabled", true);
    const char *name = blank_null(json_get_str(args, "name"));
    /* `notify` reports matching output lines once the command is backgrounded, or while a named service runs; it does
     * not background a call (omp c1bd7059c0) */
    const char *notify = blank_null(json_get_str(args, "notify"));
    if (ps) name = notify = NULL;
    strvec_t notices = {0};
    /* validateShellJobTimeout: unnamed work in a strict scope needs a deadline */
    bool strict = !ps && shjobs_strict_scope(env->subagent_depth);
    if (!name && json_is_num(json_get(args, "timeout"))) {
        char *refusal = shjobs_timeout_refusal(strict, json_get_num(args, "timeout", 0), settings_int("tools.maxTimeout", 0));
        if (refusal) {
            tool_result_error(out, "%s", refusal);
            free(refusal);
            return 0;
        }
    }
    if (name) {
        if (!launch) {
            tool_result_error(out, "Service launch is disabled in this session.");
            return 0;
        }
        /* without a readiness condition nothing marks this as a service but `name`, while a timeout asks for a finite
         * command: refuse rather than guess (normalizeReady: a condition needs log or port) */
        const json_t *rj = json_get(args, "ready");
        bool ready_cond = json_is_obj(rj) && (blank_null(json_get_str(rj, "log")) || json_get_num(rj, "port", 0) != 0);
        if (!ready_cond && json_get(args, "timeout")) {
            tool_result_error(out, "`name` starts a long-lived service, which takes no command timeout. Omit `name` for a finite "
                                   "command, or drop timeout to start a service.");
            strvec_free(&notices);
            return 0;
        }
        if (json_get(args, "timeout")) strvec_push(&notices, "[timeout ignored: use ready.timeout]");
        /* host and timeout configure a readiness condition without naming one */
        if (!ready_cond && json_is_obj(rj) && (blank_null(json_get_str(rj, "host")) || json_is_num(json_get(rj, "timeout"))))
            strvec_push(&notices, "[ready ignored: needs log or port]");
    } else {
        const json_t *rj = json_get(args, "ready");
        if (json_is_obj(rj) && (blank_null(json_get_str(rj, "log")) || json_get_num(rj, "port", 0) != 0))
            strvec_push(&notices, "[ready ignored: needs name]");
    }
    if (notify && !env->jobs) {
        tool_result_error(out, "notify is unavailable in this session.");
        strvec_free(&notices);
        return 0;
    }
    /* compiled before anything runs: a bad regex fails the call instead of a job that never reports (a service's
     * regex is checked when it starts) */
    if (notify && !name) {
        char *nerr = NULL;
        if (!notify_pattern_ok(notify, &nerr)) {
            tool_result_error(out, "%s", nerr);
            free(nerr);
            strvec_free(&notices);
            return 0;
        }
    }
    /* models trained on Codex call the apply_patch tool as a shell command; omc ships no such program, so a patch given
     * that way goes to the tool (through its own approval) */
    if (!ps && !name && ctx && ctx->agent && str_eq(env->edit_mode, "apply_patch")) {
        bool is_call = false;
        char *patch = apply_patch_shell_input(command, &is_call);
        char *found = is_call ? which("apply_patch") : NULL;
        agent_tool_t *ed = is_call && !found ? agent_find_tool(ctx->agent, "edit") : NULL;
        free(found);
        if (ed) {
            if (!patch) {
                tool_result_error(out, "apply_patch is a tool, not a shell command: call it with the patch text.");
            } else {
                json_t *ea = json_obj();
                json_set_str(ea, "input", patch);
                char *reason = NULL;
                agent_t *a = ctx->agent;
                bool blocked = false;
                if (a->hooks.approve_tool) {
                    json_t *call = json_obj();
                    json_set_str(call, "type", "toolCall");
                    json_set_str(call, "id", ctx->tool_call_id ? ctx->tool_call_id : "");
                    json_set_str(call, "name", "edit");
                    json_set(call, "arguments", json_clone(ea));
                    blocked = a->hooks.approve_tool(a->hooks.ud, a, call, ea, NULL, &reason) == TOOL_BLOCK;
                    /* a reminder waits on the bash call's own id, whose result this is */
                    if (!blocked && a->hooks.bridged_call) blocked = a->hooks.bridged_call(a->hooks.ud, a, call, &reason);
                    json_free(call);
                }
                if (blocked) {
                    tool_result_error(out, "%s", reason ? reason : "Tool call was blocked");
                } else {
                    tool_result_t r = {0};
                    ed->execute(ed, ctx, ea, &r);
                    out->content = r.content;
                    r.content = NULL;
                    out->is_error = r.is_error;
                    tool_result_free(&r);
                    out->details = json_obj();
                }
                free(reason);
                json_free(ea);
            }
            free(patch);
            strvec_free(&notices);
            return 0;
        }
        free(patch);
    }

    char *cmd = xstrdup(command);
    strvec_t tc_names = {0};
    strvec_t senv = {0}; /* BashTool #sessionEnv */
    if (!ps) tool_session_env(env, ctx ? ctx->tool_call_id : NULL, &senv);
    toolcmd_run_t *tc_run = NULL;
    bool in_copy = false; /* the session shell was busy: the run had a copy of it */
    shjobs_launch_t *launch_jobs = NULL; /* the run's shell children become jobs (ShellJobLaunch) */
    json_t *published = NULL;
    bool auto_bg_run = false;
    json_t *tc_records = NULL;
    /* bash takes no `cwd` (omp 558861fbe5): commands start in the session directory, a leading `cd <dir> && …` runs
     * them elsewhere. omc's Windows `powershell` tool keeps it: each call is a new process. */
    const char *cwd_arg = ps ? json_get_str(args, "cwd") : NULL;
    char *cwd = NULL;
    char *full = NULL;
    /* the directory the command ran in when the call named one (explicit cwd or a hoisted cd), stamped on the
     * result's details; cd_sep is ';' when the hoisted cd was written with `;` */
    bool ran_cwd = false;
    char cd_sep = 0;
    if (cwd_arg && *cwd_arg) {
        cwd = tool_resolve_path(env, cwd_arg);
        ran_cwd = true;
    } else {
        /* `&&` always hoists (a missing directory fails early, as the shell would short-circuit); `;` runs the rest
         * even when cd fails, so it hoists only onto an existing host directory. The target is a shell path: `/` is
         * the filesystem root, not the workspace alias an explicit tool cwd keeps. */
        char *d, *rest;
        char sep;
        if (bash_extract_leading_cd(command, &d, &rest, &sep)) {
            bool virt = has_url_scheme(d);
            char *cand = virt ? tool_resolve_path(env, d) : path_abs(d, env->cwd);
            if (sep == '&' || (!virt && fs_is_dir(cand))) {
                cwd = cand;
                free(cmd);
                cmd = rest;
                ran_cwd = true;
                if (sep == ';') cd_sep = ';';
            } else {
                free(cand);
                free(rest);
            }
            free(d);
        }
    }
    if (!cwd) cwd = xstrdup(env->cwd);
    if (!ps) {
        char *repaired = bash_repair_heredoc_continuations(cmd);
        if (repaired) {
            strvec_push(&notices, "[dropped stray `\\` after `<<EOF &&`]");
            free(cmd);
            cmd = repaired;
        }
    }
    if (!fs_is_dir(cwd)) {
        tool_result_error(out, "Working directory does not exist: %s", cwd);
        goto done;
    }
    const char *prefix = ps ? "" : settings_str("shellCommandPrefix", "");
    full = (prefix && *prefix) ? xasprintf("%s\n%s", prefix, cmd) : xstrdup(cmd);
    if (name) {
        bash_service(env, ctx, name, full, cwd, &senv, args, &notices, out);
        goto done;
    }
    /* tool commands exist only in the session shell: a line naming one never leaves it */
    if (!ps) toolcmd_names(ctx ? ctx->agent : NULL, &tc_names);
    {
        char *invoked = toolcmd_invoked(cmd, &tc_names);
        if (invoked && json_get_bool(args, "pty", false)) {
            tool_result_error(out, "`%s` is a session tool command and cannot run in a PTY; run it without `pty`.", invoked);
            free(invoked);
            goto done;
        }
        free(invoked);
    }
    double tsec = json_get_num(args, "timeout", 300);
    double req_tsec = json_get(args, "timeout") ? tsec : -1;
    int64_t max_to = settings_int("tools.maxTimeout", 0);
    if (tsec == 0 && max_to > 0) tsec = (double)max_to; /* a positive tools.maxTimeout caps `0` too (omp #21164) */
    if (tsec > 0 && max_to > 0 && tsec > (double)max_to) tsec = (double)max_to;
    if (tsec > 0 && tsec < 1) tsec = 1;
    if (tsec > 3600) tsec = 3600;
    int64_t timeout_ms = tsec > 0 ? (int64_t)(tsec * 1000) : 0;
    if (tsec > 0 && req_tsec >= 0 && tsec != req_tsec) { /* formatTimeoutClampNotice */
        sb_t cb = SB_INIT;
        sb_append(&cb, "[timeout clamped: ");
        json_js_num_sb(&cb, req_tsec);
        sb_append(&cb, "s \xe2\x86\x92 ");
        json_js_num_sb(&cb, tsec);
        sb_append(&cb, "s]");
        strvec_push_own(&notices, sb_detach(&cb));
    }
    bool pty = json_get_bool(args, "pty", false);
    if (!ps && env->jobs) {
        launch_jobs = shjobs_launch_new(cwd, ctx ? ctx->intent : NULL, req_tsec, timeout_ms, notify, strict, env->artifacts);
        strvec_push(&senv, shjobs_launch_env(launch_jobs));
    }

    /* the spill is claimed on the first overflow (omp 4fa93996d4): output that fits inline leaves no empty N.log */
    out_sink_opts_t so;
    out_sink_opts_from_settings(&so);
    so.artifact_alloc = env->artifacts ? artifacts_alloc_lazy : NULL;
    so.artifact_alloc_ud = env->artifacts;
    bash_stream_t bs = {.ctx = ctx, .sink = out_sink_new(&so), .mu = PTHREAD_MUTEX_INITIALIZER};
    /* the client terminal (an ACP client advertising `terminal`) shows a live terminal card in the editor; it wins
     * over auto-backgrounding. PTY runs need the local terminal UI. */
    if (!ps && !pty && env->bridge && env->bridge->run_terminal) {
        strvec_t targs = {0};
        const char *nologin = env_get("PI_BASH_NO_LOGIN");
        if (!nologin || !*nologin) nologin = env_get("CLAUDE_BASH_NO_LOGIN");
        if (!nologin || !*nologin) strvec_push(&targs, "-l");
        strvec_push(&targs, "-c");
        const char *sprefix = env_get("PI_SHELL_PREFIX");
        if (!sprefix || !*sprefix) sprefix = env_get("CLAUDE_CODE_SHELL_PREFIX");
        strvec_push_own(&targs, sprefix && *sprefix ? xasprintf("%s %s", sprefix, full) : xstrdup(full));
        char *shell = NULL;
        const char *sp = settings_str("shellPath", NULL);
        const char *ushell = env_get("SHELL");
        if (sp && *sp) shell = xstrdup(sp);
        else if (ushell && (strstr(ushell, "bash") || strstr(ushell, "zsh")) && fs_is_exec(ushell)) shell = xstrdup(ushell);
        else if (proc_shell_is_powershell()) {
            /* Windows without a bash: the client terminal runs the PowerShell command line */
            char *script = proc_ps_script(full);
            strvec_t pa = proc_ps_argv(script, NULL);
            strvec_free(&targs);
            shell = xstrdup(pa.v[0]);
            for (size_t i = 1; i < pa.n && pa.v[i]; i++) strvec_push(&targs, pa.v[i]);
            strvec_free(&pa);
            free(script);
        } else shell = xstrdup(proc_shell_path());
        tool_terminal_req_t req = {.command = shell, .args = &targs, .cwd = cwd, .timeout_ms = timeout_ms, .output_limit = 51200};
        tool_terminal_res_t tr = {.exit_code = -1};
        char *terr = NULL;
        int64_t tt0 = mono_ms();
        int trc = env->bridge->run_terminal(env->bridge, ctx, &req, &tr, &terr);
        int64_t tdur = mono_ms() - tt0;
        free(shell);
        strvec_free(&targs);
        if (trc != 0) {
            tool_result_error(out, "%s", terr ? terr : "terminal failed");
            free(terr);
            free(tr.output);
            out_sink_free(bs.sink);
            goto done;
        }
        proc_result_t r = {0};
        r.out = tr.output ? tr.output : xstrdup("");
        r.out_len = strlen(r.out);
        r.timed_out = tr.timed_out;
        r.cancelled = tr.aborted;
        r.exit_code = tr.exit_code >= 0 ? tr.exit_code : 0;
        /* a supplied exit code is kept; a signal maps to 128 + its number only when none is, an unknown name to 128
         * (omp fcaf6e36a6, 522a1e0ba8) */
        if (tr.signaled && tr.exit_code < 0) {
            r.term_signal = tr.signal_no;
            if (!tr.signal_no) r.exit_code = 128;
        }
        if (tr.truncated) strvec_push(&notices, "[output truncated]");
        bash_finish(env, out, &r, &bs, tsec, req_tsec, timeout_ms, cwd, tdur, &notices, NULL);
        out_sink_free(bs.sink);
        proc_result_free(&r);
        goto done;
    }
    bool persistent = !ps && settings_bool("bash.persistent", true);
    if (!pty && persistent) {
        pthread_mutex_lock(&env->mu);
        if (!env->shell) env->shell = shell_new();
        pthread_mutex_unlock(&env->mu);
    }
    int64_t cap = MIN(100, settings_int("async.maxJobs", 100));
    /* at the running-job cap the command runs in the direct foreground instead of failing every call */
    bool auto_bg = !ps && !pty && env->jobs && (int64_t)jobs_running(env->jobs) < cap;
    /* the run also serves `o2ctl` while services can launch (omp db0979e973) */
    if ((tc_names.n || toolcmd_o2ctl_available()) && !pty && !ps) tc_run = toolcmd_run_begin(ctx, env);
    if (tc_run) {
        bs.tc_run = tc_run;
        toolcmd_run_on_change(tc_run, bash_on_tool_command, &bs);
    }
    auto_bg_run = auto_bg && tc_run;
    int64_t t0 = mono_ms();
    proc_result_t r;
    if (auto_bg) {
        /* bash and eval share one foreground window (FOREGROUND_WINDOW_MS), bounded by the deadline less a second; with
         * timed promotion off (print mode without print wake) only steering or an approval backgrounds it */
        int64_t wait_ms = !tools_timed_promotion() ? -1 : timeout_ms ? MAX(0, MIN(FOREGROUND_WINDOW_MS, timeout_ms - 1000)) : FOREGROUND_WINDOW_MS;
        toolcmd_run_ref(tc_run); /* the job ends the run with its shell; this call still reads its records */
        job_fg_spec_t fs = {.cmd = full,
                            .cwd = cwd,
                            .intent = ctx ? ctx->intent : NULL,
                            .timeout_ms = timeout_ms,
                            .shell = persistent ? env->shell : NULL,
                            .cb = bash_on_output,
                            .cb_ud = &bs,
                            .run = tc_run,
                            .session_env = &senv,
                            .notify = notify,
                            .children = launch_jobs};
        launch_jobs = NULL; /* the job's now */
        char *fid = jobs_start_bash_fg(env->jobs, &fs);
        bool fin = false, steered = false;
        char *aborted_text = NULL; /* raceJobSettlement "aborted": the job's latest text when the caller cancelled */
        int64_t deadline = wait_ms < 0 ? INT64_MAX : mono_ms() + wait_ms;
        const volatile int *verdict = toolcmd_run_verdict_waits(tc_run);
        /* a zero window (a deadline within a second) backgrounds the command at once ("immediate") */
        bool immediate = wait_ms == 0;
        for (; !immediate;) {
            /* a tool command waiting on the user's verdict holds the wait, steering included; a fresh threshold window
             * starts once it returns. A zero wait backgrounds before anything can hold the run. */
            bool held = wait_ms > 0 && verdict && *verdict;
            if (held) deadline = mono_ms() + wait_ms;
            /* raceJobSettlement: a steering signal already up (or raised mid-wait) backgrounds the command at once. A
             * detaching interrupt lands with its hard abort: the request decides, not which signal won (omp 342a3a6009) */
            bool cancel = ctx && ctx->cancel && *ctx->cancel;
            if (!held && (cancel ? ctx && agent_tool_detach_signal(ctx->agent) : steer_signal(ctx))) {
                steered = true;
                break;
            }
            if (ctx && ctx->cancel && *ctx->cancel && !aborted_text) aborted_text = out_sink_preview(bs.sink);
            fin = jobs_fg_wait(env->jobs, fid, deadline == INT64_MAX ? 100 : MIN(100, MAX(0, deadline - mono_ms())), ctx ? ctx->cancel : NULL);
            if (fin) break;
            if (ctx && ctx->cancel && *ctx->cancel) continue; /* the wait propagated the cancel; let it finish */
            if (mono_ms() >= deadline) break;
        }
        if (aborted_text) {
            /* the abort wins the race before the job settles: ToolAbortError(job.getLatestText() || "[aborted]"),
             * the live output without the executor's `[cancelled]` notice; the job is cancelled */
            char *notice = NULL;
            proc_result_t dropped;
            if (jobs_fg_take(env->jobs, fid, &dropped, &notice, NULL)) proc_result_free(&dropped);
            free(notice);
            tool_result_textf(out, "%s", *aborted_text ? aborted_text : "[aborted]");
            out->is_error = true;
            free(aborted_text);
            free(fid);
            out_sink_free(bs.sink);
            goto done;
        }
        if (!fin) {
            char *jid = jobs_fg_detach(env->jobs, fid, !steered && !immediate);
            if (jid) {
                toolcmd_run_detach(tc_run);
                char *pv = out_sink_preview(bs.sink);
                if (notify) strvec_push_own(&notices, xasprintf("[/%s/ matches arrive as follow-ups]", notify));
                background_result(out, jid, pv, &notices, tsec, steered ? "incoming message" : NULL);
                free(pv);
                free(jid);
                free(fid);
                out_sink_free(bs.sink);
                goto done;
            }
            jobs_fg_wait(env->jobs, fid, 60000, NULL); /* finished right at the threshold */
        }
        char *notice = NULL;
        if (!jobs_fg_take(env->jobs, fid, &r, &notice, &published)) {
            tool_result_error(out, "Failed to run command");
            free(fid);
            out_sink_free(bs.sink);
            goto done;
        }
        bash_reset_notice(&r, env->cwd, &notices);
        in_copy = notice != NULL;
        if (notice) strvec_push_own(&notices, notice);
        free(fid);
    } else {
        const char **envv = tool_bash_env_with(&senv);
        int late_fd = -1;
        char *job_table = NULL;
        proc_opts_t o = {.cwd = cwd,
                         .env_extra = envv,
                         .timeout_ms = timeout_ms,
                         .max_output = 64u << 20,
                         .merge_stderr = true,
                         .new_session = true,
                         .use_pty = pty,
                         .cancel = ctx->cancel,
                         .paused = toolcmd_run_paused(tc_run),
                         .on_output = bash_on_output,
                         .ud = &bs,
                         .powershell = ps,
                         .late_fd = &late_fd,
                         .job_table = &job_table};
        char *tcpre = tc_run ? toolcmd_run_preamble(tc_run) : NULL;
        char *exports = tool_env_exports(&senv);
        char *pre = xasprintf("%s%s", exports, tcpre ? tcpre : "");
        free(exports);
        free(tcpre);
        o.shell_preamble = pre;
        int rc;
        bool forked = false;
        if (launch_jobs) shjobs_launch_begin(launch_jobs);
        if (!pty && persistent) {
            rc = shell_run_try(env->shell, full, cwd, &o, &r);
            /* another call of the batch holds the session shell: this one runs in a copy of it */
            if (rc == -2) rc = shell_exec_fork(env->shell, full, &o, &r), forked = true;
        } else {
            rc = shell_exec_once(full, &o, &r);
        }
        if (rc != 0 && !r.spawn_errno) r.spawn_errno = errno ? errno : EIO;
        /* what the command left running becomes jobs of their own */
        if (launch_jobs && rc == 0)
            published = shjobs_publish(env->jobs, launch_jobs, !pty && persistent && !forked ? shell_pid(env->shell) : 0, late_fd, job_table);
        else shell_drain_fd(late_fd);
        free(job_table);
        free(pre);
        free(envv);
        bash_reset_notice(&r, env->cwd, &notices);
        in_copy = forked;
        if (forked) strvec_push(&notices, "[shell busy; state not kept]");
    }
    if (json_len(published)) strvec_push_own(&notices, shjobs_notice(published, tools_interactive_lifecycle()));
    if (in_copy && json_len(published)) strvec_push(&notices, "[jobs invisible to later bash calls' wait, jobs and %N]");
    int64_t dur = mono_ms() - t0;
    if (tc_run) {
        toolcmd_run_on_change(tc_run, NULL, NULL); /* bs goes away with this call */
        tc_records = toolcmd_run_records(tc_run);
    }
    json_t *imgs = tc_run ? toolcmd_run_images(tc_run) : NULL;
    bash_finish(env, out, &r, &bs, tsec, req_tsec, timeout_ms, cwd, dur, &notices, imgs);
    if (json_len(published) && out->details) {
        json_set(out->details, "backgroundJobs", published);
        published = NULL;
    }
    if (json_len(imgs)) { /* the commands' images follow the output text (bash.ts: [text, ...result.images]) */
        json_t *im;
        if (!out->content) out->content = json_arr();
        json_arr_foreach(imgs, i, im) json_push(out->content, json_clone(im));
    }
    json_free(imgs);
    out_sink_free(bs.sink);
    proc_result_free(&r);
done:
    /* details.toolCommands: each tool command the run dispatched, in invocation order */
    if (json_len(tc_records) && (out->details || !out->is_error)) {
        if (!out->details) out->details = json_obj();
        json_set(out->details, "toolCommands", tc_records);
        tc_records = NULL;
    }
    json_free(tc_records);
    json_free(published);
    shjobs_launch_free(launch_jobs);
    if (tc_run) {
        toolcmd_run_on_change(tc_run, NULL, NULL);
        /* the auto-background job owns the run (its shell may still call); a direct run is over */
        if (auto_bg_run) toolcmd_run_unref(tc_run);
        else toolcmd_run_end(tc_run);
    }
    strvec_free(&tc_names);
    strvec_free(&senv);
    /* details.cwd / cdSeparator: the directory the command actually ran in (a thrown error carries no details) */
    if (ran_cwd && (out->details || !out->is_error)) {
        if (!out->details) out->details = json_obj();
        json_set_str(out->details, "cwd", cwd);
        if (cd_sep) json_set_str(out->details, "cdSeparator", ";");
    }
    strvec_free(&notices);
    free(full);
    free(cwd);
    free(cmd);
    return 0;
}

static bool python_available(void) {
    const char *cfg = settings_str("python.interpreter", NULL);
    if (cfg && *cfg) return true;
    char *p = which("python3");
    if (!p) p = which("python");
    bool ok = p != NULL;
    free(p);
    return ok;
}

/* major.minor of the bash the tool runs (BASH_VERSINFO), once per process; empty when the shell is not bash */
static pthread_once_t g_bash_ver_once = PTHREAD_ONCE_INIT;
static char g_bash_ver[32];

static void probe_bash_version(void) {
    const char *sh = proc_shell_path();
    if (!str_ends(sh, "bash")) return;
    char *out = proc_shell_capture("printf '%s.%s' \"${BASH_VERSINFO[0]}\" \"${BASH_VERSINFO[1]}\"", NULL, 3000);
    if (out && *out && strlen(out) < sizeof g_bash_ver && isdigit((unsigned char)out[0]))
        snprintf(g_bash_ver, sizeof g_bash_ver, "%s", out);
    free(out);
}

static const char *real_bash_version(void) {
    pthread_once(&g_bash_ver_once, probe_bash_version);
    return g_bash_ver[0] ? g_bash_ver : NULL;
}

/* #ptyAvailable: an interactive UI, unless PI_NO_PTY=1 */
static bool pty_available(const tool_env_t *env) {
    const char *np = getenv("PI_NO_PTY");
    return env && (env->ui.form || env->ui.select) && !(np && !strcmp(np, "1"));
}

char *bash_tool_description(bool has_eval, bool pty_ok, bool strict) {
    json_t *ctx = json_obj();
    json_set_bool(ctx, "hasEval", has_eval);
    int64_t max_to = settings_int("tools.maxTimeout", 0);
    json_set_int(ctx, "defaultTimeoutSec", max_to > 0 && max_to < 300 ? max_to : 300);
    json_set_bool(ctx, "strictJobScope", strict);
    json_set_bool(ctx, "timedPromotion", tools_timed_promotion());
    json_set_int(ctx, "autoBackgroundSeconds", FOREGROUND_WINDOW_MS / 1000);
    /* the bash.patterns guidance shows when an allow rule can spare a prompt (omp b1e010c4fa, e72cb9df38, 8fb21c5b3e);
     * omc approves no `&&` chain clause by clause (bash.allowCompoundCommands is not implemented), so the compound
     * exception is never offered */
    json_set_bool(ctx, "approvalPatternsActive", approval_can_allow_avoid_prompt("bash", TIER_EXEC) && approval_bash_has_allow_rule());
    json_set_bool(ctx, "allowCompoundCommands", false);
    json_set_bool(ctx, "hasLaunch", settings_bool("launch.enabled", true));
    /* canManageServices: only an interactive host adopts or manages processes through `o2ctl services` */
    json_set_bool(ctx, "canManageServices", toolcmd_o2ctl_available());
    json_set_bool(ctx, "hasPty", pty_ok || settings_bool("launch.enabled", true));
    /* omp lists its embedded shell's in-process builtins (shellBuiltins); omc runs the system's real bash, which has
     * none, so the line is dropped rather than advertising them */
    json_set(ctx, "builtins", json_arr());
    char *desc = tool_prompt("bash", ctx);
    json_free(ctx);
    char *r = str_replace(desc, "In-process builtins, ahead of PATH: .\n", "");
    free(desc);
    /* "Persistent bash 5.3." names omp's engine; the real bash may be another release (macOS ships 3.2) */
    const char *ver = real_bash_version();
    if (proc_shell_is_powershell()) {
        /* Windows without a bash: the tool keeps its name and runs PowerShell, so the model must write PowerShell */
        const char *sh = proc_shell_path(), *base = strrchr(sh, '/');
        base = base ? base + 1 : sh;
        bool pwsh = !strncasecmp(base, "pwsh", 4);
        char *want = xasprintf("No bash on this system: commands run in %s (`%s`), a new process per call, so variables, "
                               "functions and aliases do not carry over. Use PowerShell syntax and cmdlets; Unix tools are "
                               "not installed.%s",
                               pwsh ? "PowerShell 7" : "Windows PowerShell 5.1", pwsh ? "pwsh.exe" : "powershell.exe",
                               pwsh ? "" : " No `&&`/`||` (use `A; if ($?) { B }`), no ternary, `??` or `?.`.");
        char *v = str_replace(r, "Persistent bash 5.3.", want);
        free(want);
        free(r);
        r = v;
    } else if (ver && !str_eq(ver, "5.3")) {
        char *want = xasprintf("Persistent bash %s.", ver);
        char *v = str_replace(r, "Persistent bash 5.3.", want);
        free(want);
        free(r);
        r = v;
    }
#ifdef _WIN32
    /* no process table to find a command's background children in (shjobs.h): they get no job ids here */
    {
        char *v = str_replace(r, " Each surviving shell job gets a `proc://` ID; `nohup`/`disown` do not hide it.", "");
        free(r);
        r = v;
    }
#endif
    return r;
}

/* bashSchema*: pty only with an interactive UI or launch (a service keeps it), the service fields with launch */
json_t *bash_tool_schema(bool pty_ok) {
    bool launch = settings_bool("launch.enabled", true);
    int64_t max_to = settings_int("tools.maxTimeout", 0);
    sb_t b = SB_INIT;
    sb_append(&b, "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},"
                  "\"timeout\":{\"type\":\"number\",\"description\":\"" BASH_TIMEOUT_DESC);
    if (max_to > 0) /* name the configured ceiling so the model asks for a timeout it can get (omp bb2d66db39) */
        sb_appendf(&b, "; configured tools.maxTimeout: %llds (effective ceiling %llds)", (long long)max_to,
                   (long long)(max_to > 3600 ? 3600 : max_to));
    sb_append(&b, "\"}");
    if (launch || pty_ok) sb_append(&b, ",\"pty\":{\"type\":\"boolean\"}");
    sb_append(&b, ",\"notify\":{\"type\":\"string\"}");
    if (launch)
        sb_append(&b, ",\"name\":{\"type\":\"string\",\"pattern\":\"^(?:\\\\s*|[A-Za-z0-9][A-Za-z0-9._-]{0,47})$\","
                      "\"description\":\"starts a long-lived supervised service under this name; omit for finite commands. "
                      "1-48 of [A-Za-z0-9._-]\"},"
                      "\"ready\":{\"type\":\"object\",\"properties\":{"
                      "\"log\":{\"type\":\"string\"},\"port\":{\"type\":\"number\"},"
                      "\"host\":{\"type\":\"string\",\"description\":\"host for the port probe; default localhost (127.0.0.1 and ::1)\"},"
                      "\"timeout\":{\"type\":\"number\"}},\"additionalProperties\":false}");
    sb_append(&b, "},\"required\":[\"command\"],\"additionalProperties\":false}");
    json_t *s = json_parse_str(sb_cstr(&b));
    sb_free(&b);
    return s;
}

/* Windows next to Git Bash: PowerShell for what only it reaches. Not an omp tool; omc's addition for Windows. NULL when
 * the bash tool runs PowerShell itself (no bash) or off Windows. */
agent_tool_t *tool_powershell_new(tool_env_t *env) {
#ifdef _WIN32
    if (proc_shell_is_powershell()) return NULL;
    const char *sh = proc_powershell_path(), *base = strrchr(sh, '/');
    base = base ? base + 1 : sh;
    bool pwsh = !strncasecmp(base, "pwsh", 4);
    char *desc = xasprintf(
        "%s (`%s`) for Windows-specific work: the registry, services, scheduled tasks, WMI/CIM, .NET, ACLs and file "
        "attributes, Windows-only programs and installers. Use `bash` for everything else and whenever either would do.\n"
        "A new process per call: variables, functions and `cd` do not carry over; pass `cwd` instead.\n%s",
        pwsh ? "PowerShell 7" : "Windows PowerShell 5.1", pwsh ? "pwsh.exe" : "powershell.exe",
        pwsh ? "" : "No `&&`/`||` (use `A; if ($?) { B }`), no ternary, `??` or `?.`; `>` writes UTF-16, so use "
                    "`Out-File -Encoding utf8` or `Set-Content` for text files.\n");
    json_t *schema = json_parse_str("{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},"
                                    "\"timeout\":{\"type\":\"number\",\"description\":\"" BASH_TIMEOUT_DESC "\"},"
                                    "\"cwd\":{\"type\":\"string\"}},\"required\":[\"command\"],\"additionalProperties\":false}");
    agent_tool_t *t = agent_tool_new("powershell", "PowerShell", desc, schema, bash_execute);
    free(desc);
    t->ud = env;
    return t;
#else
    (void)env;
    return NULL;
#endif
}

agent_tool_t *tool_bash_new(tool_env_t *env) {
    char *desc = bash_tool_description(python_available(), pty_available(env), shjobs_strict_scope(env->subagent_depth));
#ifdef _WIN32
    /* both shells on Windows: bash first, PowerShell for what only it does */
    if (!proc_shell_is_powershell()) {
        char *d2 = xasprintf("%s\nWindows: this is Git Bash; prefer it, and use `powershell` only for Windows-specific work.\n", desc);
        free(desc);
        desc = d2;
    }
#endif
    agent_tool_t *t = agent_tool_new("bash", "Bash", desc, bash_tool_schema(pty_available(env)), bash_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    t->ud = env;
    return t;
}

/* ---------- wait (background jobs, services, peer replies) ---------- */

char *jobs_render_results(const json_t *jobs) {
    json_t *c = json_obj(), *rows = json_clone(jobs), *x;
    /* a settled shell job's unseen last lines follow its result (async-job-delivery.ts unseenTerminalOutput) */
    json_arr_foreach(rows, i, x) {
        const char *t = json_get_str(x, "terminal");
        if (!t) continue;
        json_set(x, "result", json_str_own(xasprintf("%s\n%s", json_get_str(x, "result") ? json_get_str(x, "result") : "", t)));
    }
    json_set(c, "jobs", rows);
    json_set_bool(c, "multiple", json_len(jobs) > 1);
    char *s = prompt_render("coding-agent/prompts/tools/async-result.md", c);
    json_free(c);
    return s;
}

/* The windows a blocking wait returns after with nothing new. The first idle wait hands the agent its turn back early
 * (WAIT_SHORT_MS) while work warms up; a back-to-back idle wait means it has nothing else to do, so it takes the long
 * window, and keeps taking it while the waits stay back-to-back. The top-level interactive session's job waits and a job
 * that spent its foreground window start long. The long window stretches to the session's known cache lifetime. */
#define WAIT_SHORT_MS 5000
#define WAIT_TOP_MS 240000
#define WAIT_AGENT_CACHE_MARGIN_MS 60000    /* how long before its cache entry expires a reply wait's top window returns */
#define WAIT_AGENT_TOP_MAX_MS (10 * 60000) /* longest top window, whatever the cache lifetime: how long a stuck job can go unnoticed */
#define WAIT_LADDER_RESET_MS 60000 /* a gap this long since the last idle wait means the agent worked in between */
#define WAIT_SETTLE_WINDOW_MS 1500 /* after one watched job settles, near-simultaneous completions share the result */
#define WAIT_PROGRESS_INTERVAL_MS 500

/* a wait call's entry state: the ids already settled, the settled `wake: "all"` members their wave held, its epoch ms */
typedef struct {
    strvec_t settled, held;
    int64_t started;
} wait_entry_t;

/* job-control.ts describeDelivery for a wait: a wave member held at entry went out with the rest of its wave; a job
 * that settled after the call began was handed over by this wait; one already settled at entry still had its completion
 * push queued (omc delivers every settled job at the next turn boundary), so this snapshot superseded that push. */
static void describe_delivery(sb_t *b, const json_t *job, const wait_entry_t *entry) {
    const char *id = json_get_str(job, "jobId") ? json_get_str(job, "jobId") : "";
    int64_t started_at = entry->started;
    if (strvec_contains(&entry->held, id)) {
        sb_append(b, "Delivery: delivered by this wait with the rest of its wave.\n");
        return;
    }
    if (!strvec_contains(&entry->settled, id)) {
        sb_append(b, "Delivery: delivered by this wait \xE2\x80\x94 it finished while you were waiting.\n");
        return;
    }
    int64_t settled = json_get_int(job, "settledAtMs", 0);
    char *age = settled > 0 && started_at > settled ? usage_fmt_duration((double)(started_at - settled)) : NULL;
    sb_appendf(b, "Delivery: handed over by this snapshot%s%s%s \xE2\x80\x94 this snapshot superseded its queued completion push.\n",
               age ? " (it finished " : "", age ? age : "", age ? " before this call)" : "");
    free(age);
}

typedef struct {
    size_t lines, bytes;
} tail_left_t;

/* one "Still Running" row; `left`: an elapsed wait's budget for its new output lines (NULL: none shown) */
static void running_row(sb_t *b, jobs_t *jobs, const json_t *x, tail_left_t *left, bool *has_new) {
    const char *intent = json_get_str(x, "intent"), *id = json_get_str(x, "id");
    sb_appendf(b, "- `%s` [%s] \xE2\x80\x94 %s%s%s", id, json_get_str(x, "type"), intent ? intent : "",
               intent ? " \xE2\x80\x94 " : "", json_get_str(x, "label") ? json_get_str(x, "label") : "");
    char *block = NULL, *quiet = NULL, *also = NULL;
    if (str_eq(json_get_str(x, "type"), "bash")) {
        /* a terminal result beats an elapsed snapshot: no uncommitted tails beside it */
        int64_t last = 0, now = now_ms();
        if (left) jobs_elapsed_tail(jobs, id, &left->lines, &left->bytes, &block, &quiet, &also, &last);
        int64_t mod = last ? last : json_get_int(x, "outputModified", 0), at = json_get_int(x, "deadlineAt", 0);
        char *up = usage_fmt_duration((double)json_get_int(x, "durationMs", 0));
        char *dl = at ? usage_fmt_duration((double)MAX(0, at - now)) : NULL;
        sb_appendf(b, " \xE2\x80\x94 up %s; %s%s", up, dl ? "deadline in " : "no deadline", dl ? dl : "");
        free(up);
        free(dl);
        if (!quiet) {
            if (mod) {
                char *ago = usage_fmt_duration((double)MAX(0, now - mod));
                sb_appendf(b, "; last output %s ago", ago);
                free(ago);
            } else if (!block) {
                sb_append(b, json_get_bool(x, "hasOutputs", false) ? "; last output time unavailable" : "; no output since launch");
            }
        }
        if (block && has_new) *has_new = true;
    }
    sb_putc(b, '\n');
    if (block) sb_appendf(b, "%s\n", block);
    if (quiet) sb_appendf(b, "%s\n", quiet);
    if (also) sb_appendf(b, "%s\n", also);
    free(block);
    free(quiet);
    free(also);
}

/* describeSettled: what a settled job was, then (after its delivery line) what it left */
static void describe_settled(sb_t *b, const json_t *x) {
    const char *id = json_get_str(x, "jobId"), *status = json_get_str(x, "status");
    const char *intent = json_get_str(x, "intent"), *agent = json_get_str(x, "agentId");
    if (intent) sb_appendf(b, "Intent: %s\n", intent);
    sb_appendf(b, "Label: %s\n", json_get_str(x, "label") ? json_get_str(x, "label") : "");
    if (str_eq(json_get_str(x, "type"), "task") && agent && !str_eq(agent, id)) { /* taskAgentHandles */
        if (str_eq(status, "completed")) sb_appendf(b, "Agent: agent://%s, history://%s\n", agent, agent);
        else sb_appendf(b, "Agent: history://%s\n", agent);
    }
}

static void describe_output(sb_t *b, const json_t *x) {
    const char *res = json_get_str(x, "result");
    if (res && *res) {
        if (json_get_bool(x, "failed", false)) sb_appendf(b, "Error: %s\n", res);
        else sb_appendf(b, "```\n%s\n```\n", res);
    }
    if (json_get_str(x, "terminal")) sb_appendf(b, "%s\n", json_get_str(x, "terminal"));
}

/* Longest a kill waits for a shell child to end: its tree gets SIGTERM at once and SIGKILL a second later, so one still alive
 * now outlived both */
#define KILL_SETTLE_MS 2000

/* executeCancel (omp e7390714f7, 55cd73e606): stops job `id` and reports how it ended, which takes its delivery over; one that
 * outlives the kill is reported as running and delivered later. `agent_killed`: its agent was killed first */
bool job_kill_report(jobs_t *jobs, const char *id, bool agent_killed, char **text) {
    json_t *cur = jobs_get(jobs, id), *row = NULL;
    const char *agent = json_get_str(cur, "agentId"), *status = json_get_str(cur, "status");
    bool child = str_eq(json_get_str(cur, "origin"), "shellChild"), again = jobs_kill_sent(jobs, id), consumed = false;
    bool kill = str_eq(status, "running") && (child || !again);
    sb_t b = SB_INIT;
    if (!kill) { /* already over: the report hands its result over */
        row = jobs_take_settled(jobs, id, 0, &consumed);
        status = row ? json_get_str(row, "status") : "cancelled";
        sb_appendf(&b, "Background job %s is already %s.", id, status);
        if (row) {
            wait_entry_t entry = {.started = now_ms()};
            strvec_push(&entry.settled, id);
            sb_appendf(&b, "\n\n## Completed (1)\n\n### %s [%s] \xE2\x80\x94 %s\n", id, json_get_str(row, "type"), status);
            describe_settled(&b, row);
            if (consumed && !str_eq(status, "cancelled")) sb_append(&b, "Delivery: already delivered or recovered.\n");
            else if (!str_eq(status, "cancelled")) describe_delivery(&b, row, &entry);
            describe_output(&b, row);
            strvec_free(&entry.settled);
        }
    } else {
        jobs_cancel(jobs, id);
        /* anything but a shell child is over for the agent at once; its worker unwinds on its own and delivers nothing */
        if (child) row = jobs_take_settled(jobs, id, KILL_SETTLE_MS, &consumed);
        if (child && !row) {
            sb_appendf(&b, again ? "An earlier kill of background job %s is still in progress; its end will be delivered.\n\n"
                                 : "Kill sent to background job %s, but it is still running; its end will be delivered.\n\n", id);
            sb_append(&b, "## Still Running (1)\n\n");
            running_row(&b, jobs, cur, NULL, NULL);
        } else {
            sb_appendf(&b, "## Cancelled (1)\n\n- Cancelled background job %s.", id);
            if (agent_killed) sb_appendf(&b, " Killed agent %s; its transcript stays at history://%s.", agent, agent);
            sb_putc(&b, '\n');
            if (!row) {
                json_set_str(cur, "jobId", id);
                json_set_str(cur, "status", "cancelled");
            }
            describe_settled(&b, row ? row : cur);
            if (row) describe_output(&b, row);
        }
    }
    json_free(row);
    json_free(cur);
    while (b.len && isspace((unsigned char)b.s[b.len - 1])) sb_truncate(&b, b.len - 1);
    *text = sb_detach(&b);
    return kill;
}

/* buildJobResult("wait"): the settled jobs, each led by what it was for, then what still runs (a member its wave still
 * holds is neither). `tails`: an elapsed wait, whose running bash jobs show their new complete output lines (*has_new
 * when one did). */
static char *job_result_text(jobs_t *jobs, const json_t *done, const wait_entry_t *entry, bool tails, bool *has_new) {
    if (has_new) *has_new = false;
    sb_t b = SB_INIT;
    const json_t *x;
    if (json_len(done)) sb_appendf(&b, "## Completed (%zu)\n\n", json_len(done));
    json_arr_foreach(done, i, x) {
        const char *type = json_get_str(x, "type"), *status = json_get_str(x, "status");
        sb_appendf(&b, "### %s [%s] \xE2\x80\x94 %s\n", json_get_str(x, "jobId"), type ? type : "bash", status ? status : "completed");
        describe_settled(&b, x);
        if (!str_eq(status, "cancelled")) describe_delivery(&b, x, entry);
        describe_output(&b, x);
        sb_putc(&b, '\n');
    }
    json_t *snap = jobs ? jobs_snapshot(jobs) : json_arr();
    size_t running = 0;
    json_arr_foreach(snap, i, x) if (str_eq(json_get_str(x, "status"), "running") && !json_get_bool(x, "quiet", false)) running++;
    if (running) {
        sb_appendf(&b, "## Still Running (%zu)\n\n", running);
        /* TAIL_LIMITS: an elapsed wait's new output lines, per job and in all */
        tail_left_t left = {110, 32 * 1024};
        json_arr_foreach(snap, i, x) {
            if (!str_eq(json_get_str(x, "status"), "running") || json_get_bool(x, "quiet", false)) continue;
            running_row(&b, jobs, x, tails && !json_len(done) ? &left : NULL, has_new);
        }
    }
    json_free(snap);
    while (b.len && isspace((unsigned char)b.s[b.len - 1])) sb_truncate(&b, b.len - 1);
    return sb_detach(&b);
}

/* noReplyText (tools/wait.ts): why a reply wait cannot, or can no longer, get its answer */
static char *wait_ids(const strvec_t *v) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < v->n; i++) sb_appendf(&b, "%s`%s`", i ? ", " : "", v->v[i]);
    return sb_detach(&b);
}

static char *no_reply_text(const agents_replies_t *r) {
    char *ids, *t;
    if (r->blocked.n) {
        ids = wait_ids(&r->blocked);
        t = xasprintf("%s cannot reply before you finish: it is waiting on your result. Finish without the answer.", ids);
    } else if (r->on_user.n) {
        ids = wait_ids(&r->on_user);
        t = xasprintf("%s is waiting on the user and cannot reply until they answer. Go on without the answer; its reply, if it comes, arrives as a message.", ids);
    } else if (r->stopped.n) {
        ids = wait_ids(&r->stopped);
        t = xasprintf("%s finished its turn without replying. Ask again, or finish without the answer.", ids);
    } else {
        return xstrdup("no background job or service you started is running, and no agent you messaged this run owes a reply. "
                       "Other agents' results and messages arrive on their own.");
    }
    free(ids);
    return t;
}

/* interruptedResult: a wait cut short by news that injects right after it as its own turn (a message, steering);
 * not useless, the loop guard counts it as progress */
static void wait_interrupted_result(tool_result_t *out) {
    tool_result_text(out, "Wait interrupted by message.");
    json_set(out->details, "jobs", json_arr());
    json_set_bool(out->details, "interrupted", true);
}

/* omp JobSnapshot rows: {id, type, status, label, durationMs, resultText | errorText}, settled ones then what still runs */
static json_t *wait_job_rows(jobs_t *jobs, const json_t *done) {
    json_t *rows = json_arr();
    const json_t *x;
    json_arr_foreach(done, i, x) {
        json_t *s = json_obj();
        bool failed = json_get_bool(x, "failed", false);
        json_set_str(s, "id", json_get_str(x, "jobId") ? json_get_str(x, "jobId") : "");
        json_set_str(s, "type", json_get_str(x, "type") ? json_get_str(x, "type") : "bash");
        json_set_str(s, "status", failed ? "failed" : "completed");
        json_set_str(s, "label", json_get_str(x, "label") ? json_get_str(x, "label") : "");
        if (json_get_str(x, "intent")) json_set_str(s, "intent", json_get_str(x, "intent"));
        json_set_int(s, "durationMs", json_get_int(x, "durationMs", 0));
        if (json_get(x, "settledAtMs")) json_set_int(s, "settledAtMs", json_get_int(x, "settledAtMs", 0));
        json_set_str(s, failed ? "errorText" : "resultText", json_get_str(x, "result") ? json_get_str(x, "result") : "");
        json_push(rows, s);
    }
    json_t *snap = jobs ? jobs_snapshot(jobs) : json_arr();
    json_arr_foreach(snap, i, x) {
        if (!str_eq(json_get_str(x, "status"), "running") || json_get_bool(x, "quiet", false)) continue;
        json_t *s = json_obj();
        json_set_str(s, "id", json_get_str(x, "id"));
        json_set_str(s, "type", json_get_str(x, "type"));
        json_set_str(s, "status", "running");
        json_set_str(s, "label", json_get_str(x, "label") ? json_get_str(x, "label") : "");
        if (json_get_str(x, "intent")) json_set_str(s, "intent", json_get_str(x, "intent"));
        json_set_int(s, "durationMs", json_get_int(x, "durationMs", 0));
        json_push(rows, s);
    }
    json_free(snap);
    return rows;
}

/* elapsedReport (wait-elapsed.md): the window an elapsed wait spent, then what to do once nothing else is left (a bare
 * still-running snapshot reads as an empty result, and agents then start `sleep` jobs to block for longer). A short
 * first window asks for independent work first; the top-level interactive session (endTurn), whose every result and
 * message starts its next turn, is told to end its turn unless only observe-only jobs run under an external host
 * (watchedOnly); any other caller, to wait again, which blocks up to the top window. */
typedef enum { SPAN_SHORT, SPAN_LONG, SPAN_FIXED } span_kind_t;

static char *elapsed_report(const char *what, int64_t span_ms, int64_t top_ms, span_kind_t kind, bool end_turn, bool watched_only) {
    json_t *c = json_obj();
    json_set_str(c, "what", what);
    json_set(c, "duration", json_str_own(usage_fmt_duration((double)span_ms)));
    json_set_str(c, "blocking", "");
    json_set_bool(c, "short", kind == SPAN_SHORT);
    json_set_bool(c, "endTurn", end_turn);
    json_set_bool(c, "watchedOnly", watched_only);
    json_set(c, "top", json_str_own(usage_fmt_duration((double)top_ms)));
    char *r = prompt_render("coding-agent/prompts/tools/wait-elapsed.md", c);
    json_free(c);
    char *t = str_trim(r);
    free(r);
    return t;
}

/* waitTopMs (omp c0c8f04560): a blocking wait's top window: the cache lifetime of the caller's latest request less a
 * margin, between the default 4m top window and WAIT_AGENT_TOP_MAX_MS; the 4m window without a known entry */
static int64_t agent_wait_top_ms(tool_env_t *env) {
    int64_t ttl = env->prompt_cache_ttl_ms ? env->prompt_cache_ttl_ms(env) : -1;
    if (ttl <= 0) return WAIT_TOP_MS;
    return MIN(MAX(ttl - WAIT_AGENT_CACHE_MARGIN_MS, (int64_t)WAIT_TOP_MS), (int64_t)WAIT_AGENT_TOP_MAX_MS);
}

/* #elapsed: a window ran out with nothing new. Extend the idle streak and append the independent-work reminder to a
 * long wait that followed another one and showed nothing new; a subagent keeps waiting while its assignment is blocked
 * (wait-idle-fork.md). */
static void wait_elapsed(tool_env_t *env, tool_result_t *out, int64_t window_ms, span_kind_t kind, bool streak, int64_t streak_ms) {
    int64_t waited = streak_ms + window_ms;
    env->wait_idle = true;
    env->wait_idle_ended = mono_ms();
    env->wait_idle_waited_ms = waited;
    if (kind != SPAN_LONG || !streak || !out->useless) return;
    char *span = usage_fmt_duration((double)waited);
    json_t *c = json_obj();
    json_set_str(c, "waited", span);
    json_set_bool(c, "endTurn", tools_tui_transcript(env)); /* the next step matches the elapsed report (omp 0d059c330b) */
    char *notice = prompt_render(env->subagent_depth > 0 ? "coding-agent/prompts/tools/wait-idle-fork.md"
                                                         : "coding-agent/prompts/tools/wait-idle.md",
                                 c);
    tool_result_text(out, notice);
    free(notice);
    json_free(c);
    free(span);
}

/* wait.idleTimeout (omp 71a3ccb70f): -1 `ladder` (the default, and anything malformed), 0 `none`, else a positive
 * duration such as `90s`, `30m`, `1h30m` in ms */
static int64_t wait_idle_timeout(void) {
    const char *raw = settings_str("wait.idleTimeout", "ladder");
    char *v = str_trim(raw ? raw : "ladder");
    for (char *p = v; *p; p++) *p = (char)tolower((unsigned char)*p);
    int64_t r = -1;
    if (str_eq(v, "none")) r = 0;
    else if (*v && !str_eq(v, "ladder")) {
        /* ^(?:(\d+)h)?(?:(\d+)m)?(?:(\d+)s)?$ */
        const char *p = v;
        int64_t total = 0;
        bool ok = true;
        static const char units[] = {'h', 'm', 's'};
        static const int64_t secs[] = {3600, 60, 1};
        for (int u = 0; u < 3; u++) {
            const char *q = p;
            while (isdigit((unsigned char)*q)) q++;
            if (q == p || *q != units[u]) continue;
            if (q - p > 9) ok = false;
            else total += strtoll(p, NULL, 10) * secs[u];
            p = q + 1;
        }
        if (ok && !*p && total > 0) r = total * 1000;
    }
    free(v);
    return r;
}

static void wait_emit_progress(tool_ctx_t *ctx, jobs_t *jobs) {
    if (!ctx || !ctx->update) return;
    tool_result_t p = {0};
    tool_result_text(&p, "");
    p.details = json_obj();
    json_set_str(p.details, "op", "wait");
    json_set(p.details, "jobs", wait_job_rows(jobs, NULL));
    ctx->update(ctx, &p);
    tool_result_free(&p);
}

typedef enum { WAKE_TIMEOUT, WAKE_JOB, WAKE_MESSAGE, WAKE_ABORT, WAKE_STEER, WAKE_UNANSWERABLE, WAKE_SERVICE } wait_wake_t;

static int wait_run(agent_tool_t *self, tool_ctx_t *ctx, tool_env_t *env, tool_result_t *out, bool idle,
                    int64_t idle_ended, int64_t idle_waited, const wait_entry_t *entry);

static int wait_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    /* the earlier `task`/`bash`/`eval` calls of the batch register the jobs this call waits on */
    if (!tools_wait_every(ctx)) return 0;
    tool_env_t *env = self->ud;
    UNUSED(args);
    out->details = json_obj();
    json_set_str(out->details, "op", "wait");
    /* any wait ends the idle streak unless its window elapses too */
    bool idle = env->wait_idle;
    int64_t idle_ended = env->wait_idle_ended, idle_waited = env->wait_idle_waited_ms;
    env->wait_idle = false;
    /* stamped once at entry, before any wait: a job already settled here was not handed over by this call, unless its
     * wave held it */
    wait_entry_t entry = {.started = now_ms(), .settled = jobs_settled_ids(env->jobs), .held = jobs_held_ids(env->jobs)};
    int rc = wait_run(self, ctx, env, out, idle, idle_ended, idle_waited, &entry);
    strvec_free(&entry.settled);
    strvec_free(&entry.held);
    return rc;
}

static int wait_run(agent_tool_t *self, tool_ctx_t *ctx, tool_env_t *env, tool_result_t *out, bool idle,
                    int64_t idle_ended, int64_t idle_waited, const wait_entry_t *entry) {
    UNUSED(self);
    if (agents_wait_hand_off(env)) {
        wait_interrupted_result(out);
        return 0;
    }
    jobs_t *jobs = env->jobs;
    /* an accepted completion whose delivery has not reached the transcript yet is exactly what this wait is for */
    if (jobs && jobs_undelivered(jobs)) {
        json_t *done = jobs_take_finished(jobs);
        char *txt = job_result_text(jobs, done, entry, false, NULL);
        tool_result_text(out, txt);
        free(txt);
        json_set(out->details, "jobs", wait_job_rows(jobs, done));
        json_free(done);
        return 0;
    }
    size_t running = jobs ? jobs_running_watchable(jobs) : 0;
    bool service_running = jobs && jobs_running_all(jobs) > jobs_running(jobs);
    agents_replies_t replies;
    agents_pending_replies(env, &replies);
    if (!running && !service_running && !replies.from.n) {
        char *why = no_reply_text(&replies);
        tool_result_textf(out, "Nothing to wait for: %s", why);
        free(why);
        /* an idle poll, not a failure, unless an interrupt landed meanwhile or the text names an agent that can no longer
         * answer: `useless` lets compaction elide it, `noop` makes the loop guard count it despite the wait exemption
         * (omp d38d590b40) */
        out->useless = out->noop = !(ctx && ctx->cancel && *ctx->cancel) && !steer_queued(ctx) && !replies.blocked.n &&
                                   !replies.on_user.n && !replies.stopped.n;
        json_set(out->details, "jobs", json_arr());
        agents_replies_free(&replies);
        return 0;
    }
    bool streak = idle && mono_ms() - idle_ended < WAIT_LADDER_RESET_MS;
    int64_t streak_ms = streak ? idle_waited : 0;
    bool reply_wait = !running && !service_running;
    /* #idleSpan: a job or service wait follows wait.idleTimeout (one fixed window, or none: only news ends it); a reply
     * wait always takes the ladder. On the ladder a first wait gets the short window and returns early while work warms
     * up; the long one serves a back-to-back wait, the interactive session's job waits and a job that spent its
     * foreground window, stretched to the prompt-cache lifetime (omp c0c8f04560, c1bd7059c0). Watched jobs' quick
     * successes are delivered after all. */
    bool credit = running && jobs_watch_running(jobs);
    int64_t idle_to = reply_wait ? -1 : wait_idle_timeout();
    bool no_window = idle_to == 0;
    bool top = streak || (tools_tui_transcript(env) && running > 0) || credit;
    span_kind_t kind = idle_to > 0 ? SPAN_FIXED : top ? SPAN_LONG : SPAN_SHORT;
    int64_t top_ms = idle_to > 0 ? idle_to : agent_wait_top_ms(env);
    int64_t span_ms = idle_to > 0 ? idle_to : top ? top_ms : WAIT_SHORT_MS;
    /* a wait only these subagents' results can end blocks the caller on them; a bash job or service is another way out */
    strvec_t watched = {0};
    if (running && !service_running) {
        json_t *snap = jobs_snapshot(jobs);
        const json_t *x;
        size_t agents = 0;
        json_arr_foreach(snap, i, x) {
            if (!str_eq(json_get_str(x, "status"), "running") || json_get_bool(x, "quiet", false)) continue;
            if (json_get_str(x, "agentId")) {
                strvec_push(&watched, json_get_str(x, "agentId"));
                agents++;
            }
        }
        json_free(snap);
        if (agents != running) strvec_free(&watched);
    }
    agents_wait_enter(env, reply_wait ? &replies.from : NULL, watched.n ? &watched : NULL);
    strvec_free(&watched);
    agents_replies_free(&replies);
    agents_replies_t no_reply = {0};
    int64_t t0 = mono_ms(), deadline = no_window ? INT64_MAX : t0 + span_ms, next_progress = t0;
    wait_wake_t wake;
    volatile sig_atomic_t *cancel = ctx ? ctx->cancel : NULL;
    bool handed = false;
    for (;;) {
        if ((handed = agents_wait_hand_off(env))) {
            wake = WAKE_MESSAGE;
            break;
        }
        if (cancel && *cancel) {
            wake = WAKE_ABORT;
            break;
        }
        if (steer_queued(ctx)) {
            wake = WAKE_STEER;
            break;
        }
        if (jobs && jobs_undelivered(jobs)) {
            wake = WAKE_JOB;
            break;
        }
        if (jobs && jobs_has_notices(jobs)) { /* hasBackgroundCompletions: a queued notice injects right after */
            wake = WAKE_STEER;
            break;
        }
        if (service_running && !running && jobs_running_all(jobs) == jobs_running(jobs)) {
            wake = WAKE_SERVICE;
            break;
        }
        if (reply_wait) {
            agents_replies_free(&no_reply);
            agents_pending_replies(env, &no_reply);
            if (!no_reply.from.n) {
                wake = WAKE_UNANSWERABLE;
                break;
            }
        }
        int64_t now = mono_ms();
        if (now >= deadline) {
            wake = WAKE_TIMEOUT;
            break;
        }
        if (running && now >= next_progress) {
            wait_emit_progress(ctx, jobs);
            next_progress = now + WAIT_PROGRESS_INTERVAL_MS;
        }
        int64_t nap = no_window ? 100 : MIN(100, deadline - now);
        if (jobs && (running || service_running)) jobs_wait_any_ex(jobs, cancel, nap, true);
        else sleep_ms(nap);
    }
    if (wake == WAKE_JOB && jobs_running_watchable(jobs)) {
        /* keep collecting briefly so near-simultaneous completions share one result; other wakes still end it */
        int64_t settle = mono_ms() + WAIT_SETTLE_WINDOW_MS;
        while (jobs_running_watchable(jobs) && mono_ms() < settle && !(cancel && *cancel) && !steer_queued(ctx)) {
            if ((handed = agents_wait_hand_off(env))) {
                wake = WAKE_MESSAGE;
                break;
            }
            sleep_ms(50);
        }
    }
    agents_wait_leave(env);
    /* a dequeued message wins a photo-finish with a job: the job remains deliverable, a lost message cannot be recovered */
    if (!handed) handed = agents_wait_hand_off(env);
    if (handed || (wake == WAKE_STEER && !(cancel && *cancel))) {
        wait_interrupted_result(out);
    } else if (cancel && *cancel) {
        tool_result_error(out, "Operation aborted");
    } else if (running || (jobs && jobs_undelivered(jobs))) {
        json_t *done = jobs_take_finished(jobs);
        bool has_new = false;
        char *txt = job_result_text(jobs, done, entry, wake == WAKE_TIMEOUT, &has_new);
        /* a wait where everything is still running carries no new information once a later wait exists, unless it
         * showed new output lines */
        out->useless = !json_len(done) && wake != WAKE_SERVICE && !has_new;
        if (wake == WAKE_TIMEOUT && (out->useless || has_new)) { /* the timeout line joins the report's text block */
            bool watched_only = !tools_interactive_lifecycle() && running && !jobs_running_held(jobs);
            char *rep = elapsed_report("No job finished", span_ms, top_ms, kind, tools_tui_transcript(env), watched_only);
            char *joined = xasprintf("%s\n\n%s", *txt ? txt : "No background jobs.", rep);
            free(rep);
            free(txt);
            txt = joined;
        }
        tool_result_text(out, *txt ? txt : "No background jobs.");
        free(txt);
        json_set(out->details, "jobs", wait_job_rows(jobs, done));
        if (has_new) json_set_bool(out->details, "hasNewOutput", true);
        if (wake == WAKE_TIMEOUT) wait_elapsed(env, out, span_ms, kind, streak, streak_ms);
        json_free(done);
    } else if (wake == WAKE_TIMEOUT) {
        char *rep = elapsed_report(reply_wait ? "No reply" : "No service finished", span_ms, top_ms, kind, tools_tui_transcript(env),
                                   !reply_wait && !tools_interactive_lifecycle());
        if (reply_wait) tool_result_text(out, rep);
        else {
            char *names = jobs_owned_service_list(jobs);
            tool_result_textf(out, "%s Read %s for status and logs.", rep, *names ? names : "proc://");
            free(names);
        }
        free(rep);
        out->useless = true; /* a wait that ran out with nothing to report is an idle poll */
        json_set(out->details, "jobs", json_arr());
        json_set_bool(out->details, "expired", true); /* display only: the next wait takes its card's place */
        wait_elapsed(env, out, span_ms, kind, streak, streak_ms);
    } else {
        if (wake == WAKE_UNANSWERABLE) {
            char *why = no_reply_text(&no_reply);
            tool_result_text(out, why);
            free(why);
        } else {
            tool_result_text(out, "A service finished. Read proc:// for its status and output.");
        }
        json_set(out->details, "jobs", json_arr());
    }
    agents_replies_free(&no_reply);
    return 0;
}

agent_tool_t *tool_wait_new(tool_env_t *env) {
    json_t *dctx = json_obj();
    int64_t idle_to = wait_idle_timeout();
    json_set_bool(dctx, "endTurn", tools_tui_transcript(env)); /* the top-level interactive session ends its turn instead */
    json_set_bool(dctx, "subagent", env->subagent_depth > 0);
    json_set_bool(dctx, "externalHost", !tools_interactive_lifecycle());
    /* one wording per wait.idleTimeout mode (omp 71a3ccb70f), rendered when the tool is built */
    json_set_bool(dctx, "ladder", idle_to < 0);
    json_set_bool(dctx, "untilNews", idle_to == 0);
    json_set(dctx, "longest", json_str_own(usage_fmt_duration((double)(idle_to > 0 ? idle_to : WAIT_TOP_MS))));
    char *full = tool_prompt("wait", dctx);
    json_free(dctx);
    /* `pidwait -p PID` is a builtin of omp's embedded shell; the system's pidwait (procps) has no `-p` and macOS none */
    char *desc = str_replace(full, "Need a specific external PID to exit? Run `pidwait -p PID` once with a finite timeout. ", "");
    free(full);
    json_t *s = json_parse_str("{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}");
    agent_tool_t *t = agent_tool_new("wait", "Wait", desc, s, wait_execute);
    t->strict = TOOL_STRICT;
    free(desc);
    t->intent_mode = INTENT_OPTIONAL; /* wait.ts: intent = "optional" */
    t->interruptible = true;          /* wait.ts: interruptible + handlesToolInterrupt (it drains the wake itself) */
    t->handles_tool_interrupt = true;
    t->effect = TOOL_EFFECT_WRITE;    /* later calls of its batch (reading proc:// or agent:// output) wait for it */
    t->ud = env;
    return t;
}
