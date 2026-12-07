/* atimports.h - `@path` import expansion (port of omp discovery/at-imports.ts): context files (AGENTS.md, CLAUDE.md,
 * ...), SYSTEM.md, APPEND_SYSTEM.md and an --append-system-prompt file inline the files their `@path/to/file` tokens
 * name, as Claude Code's memory files do.
 *   - `@` starts a line or follows a space or tab (`git@github.com` is not an import); the token's first character is
 *     one of `./~A-Za-z0-9_-`; `\ ` is a literal space, other whitespace ends it; trailing `.,;:!?)]}"'` is grammar
 *   - relative paths resolve against the importing file's directory, `~/` against the home directory
 *   - fenced code blocks (``` / ~~~) and inline code spans are left as written
 *   - imports nest up to 5 hops; only an import back into the current chain is a cycle (left as written); at most 256
 *     files are expanded per document; an unreadable file leaves its `@token` as written */
#ifndef OMC_ATIMPORTS_H
#define OMC_ATIMPORTS_H

/* expandAtImports(content, filePath): the expanded text (owned); `file_path` is resolved against the process cwd */
char *at_imports_expand(const char *content, const char *file_path);

#endif
