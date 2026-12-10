/* wtcell.c - see wtcell.h */
#include "tui/wtcell.h"

#include "core/core.h"
#include "core/fs.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <strings.h>

#define DEFAULT_FONT_SIZE_PT 12.0 /* WT's default font size in points */
#define ADVANCE_EM 0.6            /* estimated advance width of a monospace font, in em */
#define LINE_HEIGHT_EM 1.2        /* estimated line height of a font, in em */
#define DIP_PER_PT (4.0 / 3.0)

static double json_num_val(const json_t *j) { return j->is_int ? (double)j->u.num.i : j->u.num.d; }

static const char *const PACKAGE_DIRS[] = {"Microsoft.WindowsTerminal_8wekyb3d8bbwe", "Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe",
                                           "Microsoft.WindowsTerminalCanary_8wekyb3d8bbwe"};

static const json_t *profile_list(const json_t *settings) {
    const json_t *p = json_get(settings, "profiles");
    if (json_is_arr(p)) return p;
    const json_t *list = json_get(json_get_obj(settings, "profiles"), "list");
    return json_is_arr(list) ? list : NULL;
}

static bool same_guid(const json_t *a, const char *b) { return json_is_str(a) && str_ieq(json_sv(a), b); }

static const json_t *find_profile(const json_t *settings, const char *profile_id) {
    const json_t *list = profile_list(settings), *p;
    if (profile_id) {
        json_arr_foreach((json_t *)list, i, p) if (json_is_obj(p) && same_guid(json_get(p, "guid"), profile_id)) return p;
        return NULL;
    }
    const char *fallback = json_get_str(settings, "defaultProfile");
    if (!fallback) return NULL;
    json_arr_foreach((json_t *)list, i, p) if (json_is_obj(p) && same_guid(json_get(p, "guid"), fallback)) return p;
    json_arr_foreach((json_t *)list, i, p) if (json_is_obj(p) && str_eq(json_get_str(p, "name"), fallback)) return p;
    return NULL;
}

/* FontConfig::LayerJson: a layer with a `font` object reads only `font.<key>`; only a layer without one reads the
 * legacy key */
static const json_t *font_property(const json_t *const *layers, size_t n, const char *key, const char *legacy) {
    for (size_t i = 0; i < n; i++) {
        if (!layers[i]) continue;
        const json_t *font = json_get_obj(layers[i], "font");
        const json_t *v = font ? json_get(font, key) : legacy ? json_get(layers[i], legacy) : NULL;
        if (v) return v;
    }
    return NULL;
}

/* CSSLengthPercentage::FromString: DIP, or 0 when unset or invalid */
static double resolve_length(const json_t *value, double em) {
    double dip;
    if (json_is_num(value)) dip = json_num_val(value) * em;
    else if (json_is_str(value)) {
        /* `wcstof` skips leading whitespace only; any trailing text makes the suffix invalid */
        const char *s = json_sv(value);
        while (*s && isspace((unsigned char)*s)) s++;
        /* ^([+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)(.*)$ */
        const char *p = s;
        if (*p == '+' || *p == '-') p++;
        bool digits = isdigit((unsigned char)*p);
        if (digits) {
            while (isdigit((unsigned char)*p)) p++;
            if (*p == '.') p++;
            while (isdigit((unsigned char)*p)) p++;
        } else if (*p == '.' && isdigit((unsigned char)p[1])) {
            p++;
            while (isdigit((unsigned char)*p)) p++;
        } else return 0;
        if ((*p == 'e' || *p == 'E') && (isdigit((unsigned char)p[1]) || ((p[1] == '+' || p[1] == '-') && isdigit((unsigned char)p[2])))) {
            p += 2;
            while (isdigit((unsigned char)*p)) p++;
        }
        char *num = xstrndup(s, (size_t)(p - s));
        double n = strtod(num, NULL);
        free(num);
        if (!*p) dip = n * em;
        else if (!strcmp(p, "%")) dip = n / 100 * em;
        else if (!strcmp(p, "px")) dip = n;
        else if (!strcmp(p, "pt")) dip = n * DIP_PER_PT;
        else if (!strcmp(p, "ch")) dip = n * ADVANCE_EM * em;
        else return 0;
    } else return 0;
    return isfinite(dip) && dip > 0 ? dip : 0;
}

double tui_wt_cell_aspect_from_settings(const json_t *settings, const char *profile_id) {
    if (!json_is_obj(settings)) return 0;
    const json_t *defaults = json_is_arr(json_get(settings, "profiles")) ? NULL : json_get_obj(json_get_obj(settings, "profiles"), "defaults");
    const json_t *layers[] = {find_profile(settings, profile_id), defaults};
    const json_t *size = font_property(layers, 2, "size", "fontSize");
    double pt = json_is_num(size) && isfinite(json_num_val(size)) && json_num_val(size) > 0 ? json_num_val(size) : DEFAULT_FONT_SIZE_PT;
    double em = pt * DIP_PER_PT;
    double w = resolve_length(font_property(layers, 2, "cellWidth", NULL), em);
    double h = resolve_length(font_property(layers, 2, "cellHeight", NULL), em);
    if (w <= 0 && h <= 0) return 0;
    return (w > 0 ? w : ADVANCE_EM * em) / (h > 0 ? h : LINE_HEIGHT_EM * em);
}

/* the settings files under one LocalAppData directory (path.win32.join on Windows, path.posix.join under WSL) */
static void candidate_files(const char *local, strvec_t *files, strvec_t *locals) {
#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif
    for (size_t i = 0; i < ARRAY_LEN(PACKAGE_DIRS); i++) {
        strvec_push_own(files, xasprintf("%s" SEP "Packages" SEP "%s" SEP "LocalState" SEP "settings.json", local, PACKAGE_DIRS[i]));
        strvec_push(locals, local);
    }
    strvec_push_own(files, xasprintf("%s" SEP "Microsoft" SEP "Windows Terminal" SEP "settings.json", local));
    strvec_push(locals, local);
#undef SEP
}

/* whitespace and comments from s[i] (JSON5) */
static size_t skip_blank(const char *s, size_t i) {
    for (;;) {
        while (s[i] && isspace((unsigned char)s[i])) i++;
        if (s[i] == '/' && s[i + 1] == '/') {
            while (s[i] && s[i] != '\n') i++;
        } else if (s[i] == '/' && s[i + 1] == '*') {
            const char *e = strstr(s + i + 2, "*/");
            i = e ? (size_t)(e - s) + 2 : strlen(s);
        } else return i;
    }
}

static bool ident_start(char c) { return isalpha((unsigned char)c) || c == '_' || c == '$'; }

/* Bun.JSON5.parse for what WT's settings.json holds: comments, trailing commas, unquoted keys and single-quoted
 * strings become JSON (owned tree, NULL when malformed) */
static json_t *json5_parse(const char *s) {
    sb_t b = SB_INIT;
    size_t i = 0;
    while (s[i]) {
        char c = s[i];
        if (c == '"' || c == '\'') {
            sb_putc(&b, '"');
            for (i++; s[i] && s[i] != c; i++) {
                if (s[i] == '\\' && s[i + 1]) {
                    if (s[i + 1] == '\'') sb_putc(&b, '\'');
                    else sb_appendn(&b, s + i, 2);
                    i++;
                } else if (s[i] == '"') sb_append(&b, "\\\"");
                else sb_putc(&b, s[i]);
            }
            if (s[i]) i++;
            sb_putc(&b, '"');
        } else if (c == '/' && (s[i + 1] == '/' || s[i + 1] == '*')) {
            i = skip_blank(s, i);
        } else if (c == ',') {
            size_t j = skip_blank(s, i + 1);
            if (s[j] != '}' && s[j] != ']') sb_putc(&b, ',');
            i = j;
        } else if (ident_start(c)) {
            size_t j = i;
            while (ident_start(s[j]) || isdigit((unsigned char)s[j])) j++;
            bool key = s[skip_blank(s, j)] == ':';
            if (key) sb_putc(&b, '"');
            sb_appendn(&b, s + i, j - i);
            if (key) sb_putc(&b, '"');
            i = j;
        } else {
            sb_putc(&b, c);
            i++;
        }
    }
    json_t *r = json_parse_str(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static char *real_read(const char *path, size_t *n) { return fs_read(path, n); }

static int real_list(const char *dir, strvec_t *names) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return -1;
    for (size_t i = 0; i < dl.n; i++) strvec_push(names, dl.v[i].name);
    dirlist_free(&dl);
    return 0;
}

static int64_t real_mtime(const char *path) { return fs_mtime_ms(path); }

double tui_wt_cell_aspect(void) {
    static const tui_wt_io_t io = {real_read, real_list, real_mtime};
    return tui_wt_cell_aspect_io(&io);
}

#ifndef _WIN32
/* /proc/mounts fields escape space, tab, newline and backslash as \ooo */
static char *decode_mount_field(const char *f) {
    sb_t b = SB_INIT;
    for (const char *p = f; *p; p++) {
        if (*p == '\\' && p[1] >= '0' && p[1] <= '7' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            sb_putc(&b, (char)((p[1] - '0') * 64 + (p[2] - '0') * 8 + (p[3] - '0')));
            p += 3;
        } else sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

/* the mount point of Windows drive `drive` inside WSL (owned) */
static char *drive_mount(char drive, const tui_wt_io_t *io) {
    char up = (char)toupper((unsigned char)drive);
    size_t n = 0;
    char *mounts = io->read("/proc/mounts", &n);
    char *found = NULL;
    if (mounts) {
        strvec_t lines = str_split(mounts, "\n");
        char path_opt[16], src1[8], src2[8];
        snprintf(path_opt, sizeof path_opt, "PATH=%c:\\", up);
        snprintf(src1, sizeof src1, "%c:\\", up);
        snprintf(src2, sizeof src2, "%c:", up);
        for (size_t i = 0; i < lines.n && !found; i++) {
            strvec_t f = str_split(lines.v[i], " ");
            if (f.n >= 3) {
                char *source = decode_mount_field(f.v[0]), *target = decode_mount_field(f.v[1]), *type = decode_mount_field(f.v[2]);
                char *opts = f.n > 3 ? decode_mount_field(f.v[3]) : xstrdup("");
                for (char *c = opts; *c; c++) *c = (char)toupper((unsigned char)*c);
                for (char *c = source; *c; c++) *c = (char)toupper((unsigned char)*c);
                if ((str_eq(type, "9p") || str_eq(type, "drvfs")) &&
                    (strstr(opts, path_opt) || str_eq(source, src1) || str_eq(source, src2))) {
                    found = target;
                    target = NULL;
                }
                free(source), free(target), free(type), free(opts);
            }
            strvec_free(&f);
        }
        strvec_free(&lines);
        free(mounts);
    }
    return found ? found : xasprintf("/mnt/%c", (char)tolower((unsigned char)drive));
}

/* PATH_LOCAL_APPDATA_RE (^(/.+/Users/[^/]+/AppData/Local)(?:/|$), case-insensitive): the %LOCALAPPDATA% WSL's interop
 * appends to PATH (e.g. its `Microsoft\WindowsApps`), owned or NULL */
static char *path_local_appdata(const char *entry) {
    if (entry[0] != '/') return NULL;
    size_t n = strlen(entry);
    for (size_t pos = n; pos-- > 2;) { /* `.+` is greedy: the last `/Users/` that fits */
        if (strncasecmp(entry + pos, "/users/", 7)) continue;
        const char *name = entry + pos + 7, *slash = strchr(name, '/');
        if (!slash || slash == name || strncasecmp(slash, "/appdata/local", 14)) continue;
        char after = slash[14];
        if (after && after != '/') continue;
        return xstrndup(entry, (size_t)(slash + 14 - entry));
    }
    return NULL;
}

static bool non_account(const char *name) {
    static const char *const SKIP[] = {"all users", "default", "default user", "public", "desktop.ini"};
    for (size_t i = 0; i < ARRAY_LEN(SKIP); i++)
        if (str_ieq(name, SKIP[i])) return true;
    return false;
}

/* wslLocalAppDataDirs; *guessed: the dirs are every account on the machine rather than ours */
static void wsl_local_appdata(strvec_t *dirs, bool *guessed, const tui_wt_io_t *io) {
    *guessed = false;
    const char *local = env_get("LOCALAPPDATA");
    if (local && local[0] == '/') {
        strvec_push(dirs, local);
        return;
    }
    if (local && isalpha((unsigned char)local[0]) && local[1] == ':' && (local[2] == '\\' || local[2] == '/')) {
        char *mount = drive_mount(local[0], io);
        sb_t b = SB_INIT;
        sb_append(&b, mount);
        const char *p = local + 3;
        while (*p) { /* path.posix.join over the non-empty segments */
            size_t k = strcspn(p, "\\/");
            if (k) {
                sb_putc(&b, '/');
                sb_appendn(&b, p, k);
            }
            p += k;
            while (*p == '\\' || *p == '/') p++;
        }
        strvec_push_own(dirs, sb_detach(&b));
        free(mount);
        return;
    }
    /* WSL appends the Windows user's PATH, which names their own profile: the reliable account when the Linux and
     * Windows user names differ */
    const char *path = env_get("PATH");
    if (path) {
        strvec_t parts = str_split(path, ":");
        for (size_t i = 0; i < parts.n; i++) {
            char *d = path_local_appdata(parts.v[i]);
            if (d && !strvec_contains(dirs, d)) strvec_push_own(dirs, d);
            else free(d);
        }
        strvec_free(&parts);
        if (dirs->n) return;
    }
    char *mount = drive_mount('C', io);
    char *users = xasprintf("%s/Users", mount);
    free(mount);
    strvec_t dl = {0};
    if (io->list(users, &dl) != 0) {
        free(users);
        return;
    }
    /* built-in profile GUIDs are identical across accounts: use the account named like ours; otherwise every account
     * is a guess, trusted only when exactly one has WT settings */
    const char *own[] = {env_get("USER"), env_get("USERNAME"), env_get("LOGNAME")};
    strvec_t names = {0}, mine = {0};
    for (size_t i = 0; i < dl.n; i++) {
        if (non_account(dl.v[i])) continue;
        strvec_push(&names, dl.v[i]);
        for (size_t k = 0; k < ARRAY_LEN(own); k++)
            if (own[k] && str_ieq(own[k], dl.v[i])) {
                strvec_push(&mine, dl.v[i]);
                break;
            }
    }
    *guessed = mine.n == 0;
    strvec_t *pick = *guessed ? &names : &mine;
    for (size_t i = 0; i < pick->n; i++) strvec_push_own(dirs, xasprintf("%s/%s/AppData/Local", users, pick->v[i]));
    strvec_free(&names);
    strvec_free(&mine);
    strvec_free(&dl);
    free(users);
}
#endif

double tui_wt_cell_aspect_io(const tui_wt_io_t *io) {
    strvec_t files = {0}, locals = {0};
    bool guessed = false;
#ifdef _WIN32
    const char *local = env_get("LOCALAPPDATA");
    if (!local) return 0;
    candidate_files(local, &files, &locals);
#else
    if (!env_get("WSL_DISTRO_NAME") && !env_get("WSL_INTEROP")) return 0;
    strvec_t dirs = {0};
    wsl_local_appdata(&dirs, &guessed, io);
    for (size_t i = 0; i < dirs.n; i++) candidate_files(dirs.v[i], &files, &locals);
    strvec_free(&dirs);
#endif
    json_t *parsed = json_arr();
    strvec_t accounts = {0};
    for (size_t i = 0; i < files.n; i++) {
        size_t n = 0;
        char *raw = io->read(files.v[i], &n);
        if (!raw) continue;
        json_t *s = json5_parse(raw); /* Bun.JSON5.parse: comments, trailing commas, unquoted keys */
        free(raw);
        if (!json_is_obj(s)) {
            if (s) LOGD("pi-tui: reading Windows Terminal settings failed: %s", files.v[i]);
            json_free(s);
            continue;
        }
        json_t *e = json_obj();
        json_set(e, "settings", s);
        json_set_num(e, "mtime", (double)io->mtime(files.v[i]));
        json_push(parsed, e);
        if (!strvec_contains(&accounts, locals.v[i])) strvec_push(&accounts, locals.v[i]);
    }
    double aspect = 0;
    if (json_len(parsed) && !(guessed && accounts.n > 1)) {
        const char *profile_id = env_get("WT_PROFILE_ID");
        /* a file naming the running profile wins; among the pool, the newest */
        const json_t *best = NULL, *e;
        for (int pass = 0; pass < 2 && !best; pass++) {
            json_arr_foreach(parsed, i, e) {
                if (pass == 0) {
                    if (!profile_id) break;
                    bool has = false;
                    const json_t *p;
                    json_arr_foreach((json_t *)profile_list(json_get(e, "settings")), k, p) has |= json_is_obj(p) && same_guid(json_get(p, "guid"), profile_id);
                    if (!has) continue;
                }
                if (!best || json_get_num(e, "mtime", 0) > json_get_num(best, "mtime", 0)) best = e;
            }
        }
        aspect = tui_wt_cell_aspect_from_settings(json_get(best, "settings"), profile_id);
    } else if (json_len(parsed)) {
        LOGD("pi-tui: Windows Terminal settings found under several Windows accounts; ignoring them");
    }
    json_free(parsed);
    strvec_free(&accounts);
    strvec_free(&files);
    strvec_free(&locals);
    return aspect;
}
