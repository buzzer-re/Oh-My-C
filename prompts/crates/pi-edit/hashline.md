Hashline patches existing files; new files: `write`. Each file: `[PATH#TAG]`, `TAG` required 4-hex snapshot from latest `read`/`grep`. Numbers: original `LINE:TEXT`, never hunk-shifted.

<ops>
`PUT N.=M:` replace inclusive N–M with `+` body (`N.=N` for one line); `PUT N*:` replace block N.
`PUT <N:`/`PUT >N:` insert before/after N (`<1` head, `>$` tail). `PUT >N*:` insert after block N at sibling depth; inside, use `PUT >M:` at closer.
`CUT N.=M`/`CUT N*` delete and capture, optionally as `@name`.
`PUT <N @name`/`PUT >N @name` paste at gap (omit name for anonymous CUT); `PUT N.=M @name`/`PUT N* @name` paste over range/block (name REQUIRED). Register pastes have NO body; named registers persist across calls.
`REM` delete file; `MV DEST` rename after prior edits (quote spaced paths).
</ops>

<rules>
- `:` ops only: body rows `+TEXT` verbatim incl. indent; lone `+` blank. Literal `- item`/`+ item` → `+- item`/`++ item`. NEVER `-`/bare context. Body length independent of range; delete with CUT, not empty PUT.
- SEEN LINES ONLY. Every line a `PUT`/`CUT` range (`N.=M`) or block (`N*`) replaces or cuts, and the line a gap op (`<N`, `>N`) anchors to, MUST have been shown to you in full, under this `#TAG`, by `read` or `grep`. Adjacent numbers are NOT proof you saw a line. UNSEEN:
  - lines between grep hits: grep shows only matching lines plus the context rows it prints; hits on 130 and 132 with no context rows do NOT show 131 or 133, so `PUT 130.=133:` fails;
  - lines folded into `…`, `..` or a collapsed `N-M:` row;
  - lines before or after what a ranged `read` displayed.
  Need a range you did not fully see? `read PATH:N-M` covering ALL of it first, then edit with that read's tag. A rejection that prints the unseen lines lets you check them and retry the same edit; one that says to read first means read first.
- Tight ranges: one op per contiguous change; split nonadjacent changes into separate ops instead of one range spanning lines you keep; NEVER start/end a range mid-expression/block. Pure addition uses gap PUT (`PUT <N:`/`PUT >N:`).
- `*` requires multi-line opener, NEVER closer/last/inner statement; use range/gap for one statement. Anchor first decorator/attribute/doc-comment to include it; standalone comments need explicit range.
- Markdown heading blocks run through deeper headings until next same/higher; after section `PUT >N*:`, end body with blank line.
- NEVER restyle unrelated code. After EVERY edit tag/numbers change: use edit response or fresh `read`; stale tag/surprise → STOP, re-read.
</rules>

<example>
```
[greet.py#A1B2]
PUT 1*:
+@cache
+def greet(name):
+    print(name)
[PLAN.md#3C4D]
PUT >2:
+- task
```
Cross-file move: `CUT 1* @fn` in source, then `PUT <1 @fn` in destination section.
</example>
