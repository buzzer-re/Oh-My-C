# Terminal UI

The interactive mode must look and behave **exactly** like omp: same glyphs, colors, layout and
keys, verified cell by cell. The UI has two layers:

- `src/tui/`: a small framework that ports `packages/tui`'s core (`tui.ts`, `terminal.ts`,
  `keys.ts`, editor, components, theme, symbols, markdown). It knows nothing about agents.
- `src/ui/`: the coding-agent screens that port omp's `chat/`, `chrome/`, `status-line/`,
  `prompt/`, `setup/`, `overlays/` and `tools/` renderers. They are driven by
  `src/modes/interactive.c` (omp's `InteractiveMode`).

What already matches omp and what remains is tracked in [status.md](status.md) (Modes & UI).

## Framework (`src/tui/`)

### Component model (`render.h`)

A component is a struct that embeds `tui_component_t` first, plus a vtable:

```c
render(c, width, strvec_t *out)   // append owned lines (no '\n') for `width` columns
handle_key(c, key)                // optional; true if consumed
invalidate(c)                     // optional; drop caches (theme change, resize)
destroy(c)                        // optional; default free(c)
```

`tui_container_t` is a vertical stack that owns its children. Overlays (`tui_overlay_show`) are
composited over the viewport, anchored bottom, center or top, take focus, and restore the previous
focus when hidden. Basic components are in `components.c` (Text, TruncatedText, Box, Spacer,
Loader, SelectList). The multi-line editor is in `editor.c`.

### UI tree and painters (`node.h`, `paint.h`, `term/`)

The UI is a tree of nodes, each a Tern Surface Protocol kind (`col`, `text`, `md`, `tool`, `picker`, ...) or `canvas`, with
JSON props and children, in three regions: `main` (the transcript), `dock` (what stays under it) and `layer` (overlays). It
is a port of omp's `packages/tui/src/node.ts` and `term/`.

- `node.c`: omp's nodes are reactive; here a component describes itself again and `tui_node_patch()` folds that into the
  retained tree, so nodes keep their identity and only what differs gets a new revision.
- **`canvas` is the bridge.** A component of the interactive UI that does not describe itself (below) is mounted as a canvas
  node that calls its render function (`render.c`, "the surface"): the root's children before the transcript and the transcript's own children in
  `main`, the rest in `dock`, each overlay in `layer`. The renderer draws the frame from those nodes. A component with a
  `version` callback is not rendered again while its number stays the same. A transcript block is settled once final.
- `paint.c`: a painter turns a node into a block of rows with cursor, mouse targets and stable leading rows. Blocks are cached
  per node and size, and painted again when the subtree or an input the painter read (clock, focus, pointer, motion)
  changed. A painter is registered for a kind or for a role of it (`tui_painter_define_role`), like a CSS class.
- `term/`: the painters and the input ("widgets") of the built-in kinds, one file per omp file. A widget changes nothing itself:
  it sends the events a Tern terminal would send. A picker with a look of its own names it in `term.look` and registers
  a painter for the kind `picker:<look>`. Components move from canvas to these kinds one by one.
  `math`, `media`, `attachment`, `effort`, `shell` and `el` have no terminal painter, in omp neither; painting one aborts.

A component may describe itself as a node instead of drawing rows (`tui_component_t.describe`). Both renderers use the same
description: a Tern terminal gets the node as it is, any other terminal draws it with the painter of its role or kind
(`paint.h`). `version` then numbers the description. A component that returns no node keeps its `render` rows, so blocks are
converted one by one; a converted component has no second implementation in `render`. Painters that read the clock are drawn
again on the next tick by the renderer; such components need no timer. Tool cards split into presenters and looks
(`ui/tools/tc_view.h`), like omp's `ui/tools` and `ui/styles/tools`.

In cells a transcript block that is final keeps only its drawn rows: `tui_paint_strip()` lets go of its node's props and children, and
the component is asked for its description again when the width, the theme or its version changes. In a Tern terminal the nodes stay.

A text that only grew goes to a Tern terminal as an append, an edited field or a streaming Markdown answer as a splice. A
command's output past its limit (a head that stays, a line that counts what is left out, a sliding tail) goes out as a splice
and an append too, where omp sends all of it with every update.

**Messages** (`ui/messages/`, omp's `ui/transcript/messages` and `ui/styles/messages`): `msg_*()` in `messages.h` describes one
transcript message as omp's nodes (kinds, roles, props, keys), and the look of its role in the same file draws that node in any
other terminal. What a look needs beyond omp's props is in the node's `term` prop, which is never sent; parts only Tern shows
(hover tools, menus, thumbnails) are described only while `tui_native_rendering()`. Text in nodes is plain: `msg_str()` drops
escapes, and `msg_ansi_spans()` keeps a styled text's attributes but not its colors. A look reports the rows that can no longer
change (`tui_component_stable()`), which is how a streaming reply reaches the scrollback early. An event a node names is handled
by the node's `on_event`; a turn's Edit, Retry, Rewind and Fork go to `ui_transcript_action()`. The welcome (`welcome.c`), the
release notes and `/debug` output describe themselves the same way. The text of `/mcp` and `/ssh`
output stays a canvas, as omp sends it; only its rules, spinner and sign-in links are nodes. A `/btw` topic is a note in the transcript
(below); a note stays live, and `ui_btw_place_notes()` puts it back after a rebuild.

**Sheets, pickers and pages.** A screen shown with `tui_overlay_show()` keeps its component: state, keys and, in cells, its rows. In a Tern
terminal its `describe` returns omp's nodes, and they stand in the `layer` region as they are: a `picker`, or an `overlay` with its own
role, size, anchor and, for a page, `page`. `ui/overlays/common.h` has what they share (omp's `panels/common.tsx`, `select-sheet.tsx`,
`sheet.tsx`): `ov_handle()` sends raw keys to the component before any widget and clicks and edits to its `on_event`. `ui/pause.c` is
the shortest complete example, with its test (`native_tui.py pause`) and its comparison with omp (`tsp_diff.sh layer layer-pause`).

**Selectors and pickers** (`ui/overlays/`, omp's `ui/overlays/pickers`). `select_sheet.h` builds the small sheets (`sheet_select()`, items,
columns, provider marks, hit ranges) and applies what a sheet sent to the select list cells draw. `hook_selector.h` is the card over the
composer for a question with options or yes and no. `model_browser.h` holds what the model screens share: rows, order, hits, a model's
preview and the browser as a column of its own; `model_frontier.h` the price and intelligence chart. `modelhub.h` and `agentshub.h` are the
state of the two hubs, whose keys and cells stay in `modelhub.c` and `agentshub.c` while `overlays/model_hub.c` and `overlays/agents_hub.c`
describe them. The agents hub is a `picker` for its list and chips and a page with a card for its pattern field, model browser and create flow.
In the same way `sessions.h`, `tree.h`, `copysel.h`, `rewind.h` and `agenthub.h` are the state of `/resume`, `/tree`, `/copy`, the rewind
selector and the Agent Hub, with their nodes in `overlays/session_selector.c`, `tree_selector.c`, `copy_selector.c`, `rewind_selector.c`,
`agent_hub.c` and `agent_transcript_viewer.c`. `overlays/session_graph.c` (over `ui/session_families.c`) and `conversation_graph.c` draw the
forks of a session family and the branches of a conversation as `el` nodes with a stylesheet. The rewind page and the transcript viewer
describe the session's own message and tool views from a replay of their own (`ui_chat_replay_into()`, `ui_chat_replay_file()`); what such a
replica cannot do for the session on screen it leaves out (`msgview_t.copy_only`).
A component in the composer's place whose description is a sheet (`tui_native_floats()`) stands over the pane: the composer does not fold, and
a click on it closes the sheet. Rows, order and hits of a large catalog are built once and shared with the node and with what was sent of it
(`json_ref()`), so a key costs what it changes. What only a Tern terminal does (a caret in the query, omp's ranking) is behind
`tui_native_rendering()`: cells keep their bytes.

**Asks, approvals and other dialogs.** They too keep one state for both renderers. A selector in the composer's place that describes
itself is a card over the folded composer (`omp.dock.dialog`); a click on the composer gives it the keys, one on the card takes them back
(`ui_focus_editor_area()`). `approval.c` describes the approval itself. The ask rises over the composer too (`ui_ask_slot_new()`), in a
box of its own (`tui_component_t.box`), its answer count beside Cancel and Submit: `ui/formdlg.c` holds a form's state, keys and cells, `ui/forms/html_form.c` its nodes and what Tern sends back (clicks,
edits of a field), `ui/forms/media.c` its pictures as blobs. `ui/forms/swipe_deck.c` is a `<booldeck>` of yes/no cards, their
state, keys and nodes. In cells `swipe_look.c` draws it (omp's `ui/styles/forms/swipe-deck.ts`): `swipe_faces.c` lays out what a card shows,
`card_raster.c` rasterizes the posed cards into characters, and `deck_paint()` takes the clock, so a test can stop any motion where it likes.
Motion follows `tui.motion`: frames at 20 Hz while a card flies, at the spinner's pace while the deck sways, none without effects. The ask
slot is the one dock component with a `fit` hook (`tui_component_t`): a deck shrinks to what the rest of the dock leaves of a short
terminal. `tests/tui/deck.sh` compares decks with omp and records its goldens. The plan review's nodes are
in `ui/overlays/plan_review.c`: there the plan is a `doc` that Tern edits and comments, so comments are quotes beside the line and section
notes of the cells. Its save dialog is `ui/overlays/plan_save.c`, the one-line and the multi-line text prompt `ui/overlays/hook_dialogs.c`.

**Panels** (omp's `ui/overlays/panels`, `pickers/jobs-panel.tsx`, `overlays/settings`, `ui/setup`). State, keys and the terminal's rows stay
where they were; what a Tern terminal shows is in a file of its own:

| Screen | State, keys, rows | Native description |
|---|---|---|
| `/settings` | `settings.c` | `overlays/settings.c`, `provider_limits.c`: a `prefs` window beside the session (`tui_overlay_aside()`), which stays usable |
| `/usage` | `usage.c` | `overlays/usage_dashboard.c` |
| `/context` | `context.c` | `overlays/context_viewer.c`; instruction files and skills are categories here only |
| `/session` | `panels.c` | `overlays/session_info.c` |
| `/tools`, `/hotkeys`, `/jobs full` and other reports | `report.c` | the same file, `overlays/hotkeys_sheet.c` |
| `/jobs`, a click on a job line or the pill | `panels.c` (a report) | `overlays/jobs_panel.c` over `jobs_inspect()`; `job_tree.c` orders the jobs for both |
| sign-in | `login.c` | the same file (`ui_login_describe()`), also in setup |
| `/mcp add` | `mcpwizard.c` | the same file |
| `/btw` | `btw.c` | `overlays/btw_note.c` (a note per topic, no inline panel), `overlays/btw_history_panel.c` |
| `/omfg` | `omfg.c` (its rows are in the file beside) | `overlays/omfg_panel.c`: in the dock over the composer, its questions are dialogs below it |
| setup | `setup.c` | `ui/setup/pages.c`, `model_scene.c`; glyphs, composer shape and theme are not asked |

Where an answer can be followed up, a click on its note hands it the composer (`ui_btw_focused()`): plain drafts are its follow-ups until
Escape, a click elsewhere or the chip in the composer leads back to the chat.

**Status line** (`ui/status/`, omp's `ui/status`): `status_facts()` gathers what the status line shows as plain data, `status_segment()`
turns it into a segment's view (spans, icon, tone, title, motion for a Tern terminal; pieces for any other), and `status_look()` draws
the pieces. `statusline.c` lays them out as the terminal's bar. In a Tern terminal there is no bar: `composer_facts()` hands the
composer the context meter, the model and effort chips, the token rate, the items of `composer.bar` and the cost as nodes, and
`composer_bar_action()` carries out their clicks. A segment is changed in `segments.c`, for both. Facts are read only for segments the
status line lists (`statusLine.*`), as in omp, so an item of `composer.bar` such as `cache` or `git` shows only while the status line has
it too. `tests/fixtures/chrome/status.txt` pins the bar's bytes (`test_status record` writes it), `tests/parity/tsp_diff.sh facts` compares
the nodes with omp's.

### Differential renderer

`tui_run()` owns the loop. Each frame:

1. paints the nodes of the `main` and `dock` regions at the terminal width and composites the overlays;
2. appends `\x1b[0m\x1b]8;;\x07` to every line so styles and hyperlinks never bleed;
3. truncates over-wide lines;
4. compares against the previous frame and rewrites only the changed lines, wrapped in synchronized
   output (`CSI ?2026 h/l`) when the terminal supports it, then flushes in one `write`.

Rendering is **inline**, without the alternate screen: the transcript scrolls into the terminal's
native scrollback, as in omp. The interactive session's first frame erases the screen and the scrollback in the same
write (`tui_set_clear_on_start`: `\e[H\e[2J\e[3J`, omp's `clearInitialTerminalHistory`), resumed sessions included;
a fullscreen session leaves the normal screen alone. Rows above the screen are **committed history** (omp's retired history
batches): they are never repainted, so a change up there (a block re-wrapping, a card updating, a read
group's count) never clears the terminal. The renderer re-aligns the rows still on screen
(`align_viewport`: the shift that lines the old visible rows up with the new frame) and rewrites only
the screen rows that differ. A block that can still change calls `tui_hold_history(tui, row)` while it
renders (the streaming reply from its last Markdown block on, a running tool card, the open read
group, the welcome banner while its intro plays): held rows never scroll into scrollback; when the
frame outgrows the screen they are clipped and the screen shows the frame's tail (omp: an unfinalized
block never retires; the viewport shows its tail), and they are written to scrollback once they settle.
The streaming reply's settled prefix is the rows of its Markdown above its last blank row; the connection line under
a stalled reply is not part of it. The main transcript also marks where each of its blocks starts
(`tui_mark_block`, the block's separator row first), and the commit point is kept by block like omp's history
ledger: when rows already in scrollback change (a settled block above shrinking or growing: a retry note, a card
settling), scrollback keeps its rows and the commit point moves with the block it lies in, never by the shift of the
rows on screen (which a streaming table re-laying out in the same frame breaks: rows of the reply were counted as
written and never reached the terminal); when that block's own rows in scrollback changed after all, or a block was
inserted or removed above them, the frame replays history (screen and scrollback rewritten, omp `#checkEmitted` /
`#checkFrontier`). The dock's pinned padding counts live rows from the same commit point.
Once the viewport reached the screen bottom it keeps its height there when its content shrinks (an
autocomplete list, picker or tall block going away): blank rows between the transcript and the dock hold the composer on
the last row (omp's pinned viewport), so no row already in scrollback is shown or written again. Frames without a marked
dock (pages, tests) still pull the rows above back down.
The app holds the dock only while a working row shows (`tui_set_dock_hold`, omp `holdDock`): idle, a shrinking
dock (a removed attachment, a cleared todo HUD, a finished job) rises under the transcript, the viewport keeping its top
and the rows below going blank; growing back takes those rows first, and once held again the dock keeps the rows it
spans then.
After a compaction the transcript is replayed with `tui_request_replay_keep_dock`: when a frame of this display had
reached the screen bottom, the dock (the rows after the main transcript, `tui_mark_dock`) stays on the last row and blank
rows fill the gap while the frame is shorter than the screen, until the content fills it again; a settled resize rebuild
keeps such a dock at the bottom too, and a plain full render (display reset) starts a fresh viewport (omp's pinned
dock, `replayHistory({preserveDock})`).
Closing a dock panel the user is done with (the inline /btw panel, a docked command report) calls `tui_release_dock`
(omp `Shell.dismissDock`, `replayHistory({ifHeld})`): when the next inline frame would hold the panel's rows blank over a
dock at the bottom, that frame replays the transcript instead and the dock moves up against it (a replay already owed
that frame lets the dock go too); inside a multiplexer, whose history survives the clear, the rows stay held.
Frames are framed like omp's paints (cursor hidden, `CSI ?2026` synchronized output, autowrap off,
each row written then erased to its end). Clearing screen and scrollback is reserved for explicit
full requests (`tui_request_full_render`: session replaced, transcript rebuilt, thinking visibility
toggled) and settled resizes in `rebuild` mode (below); the clear is ED2 then ED3 (tmux scrolls an ED2'd
screen into pane history, which ED3 then wipes). `tui_full_redraw_count` exposes the clears to tests, and
`OMC_TUI_DEBUG=<file>` logs one line per frame (kind: first/diff/above/above:committed/none/full:request/full:replay/
full:resize/resize:width/resize:height/resize:append/resize:alt, first changed row, viewport top, commit point, hold,
bytes written, old/new excerpt of the changed row).

**Resize** is a transaction, ported from omp's tui.ts (`tui_handle_resize`, called on SIGWINCH). Every
step of a burst is folded into burst flags (width changed, resized, shrank, grew, total grow), so a drag
that ends where it started still counts; the burst settles once the size has been quiet for 120 ms.
Meanwhile: inside tmux in `rebuild` mode with synchronized output, on Warp (`TERM_PROGRAM`), inside Herdr, and in a
Herdr desktop pane (`HC_TERMINAL_ID`, outside a multiplexer and native Windows ConPTY), nothing
paints until the settle (the old screen stays up); everywhere else the burst borrows the alternate screen
and paints the frame's tail there, after blanking the live rows on the normal screen first (direct
terminals only; the erase rides in the first resize frame's synchronized update), so the terminal's
reflow can only push committed rows into scrollback. `PI_TUI_RESIZE_IN_PLACE=1|0` forces either path.
At the settle, `tui_set_resize_scrollback` (setting `tui.resizeScrollback`, default `rebuild`; the TUI
alone starts in `PI_TUI_RESIZE_SCROLLBACK` or `preserve`) decides (omp `#prepareResizeReplay`):
`rebuild` erases screen and scrollback and replays every row at the new width when the width moved or a
step shrank the height (the borrow's exit is fused into that write, and in tmux the replay renews DEC 2026
every 16 KiB and, from 7 MiB, is preceded by the bottom-row `↻ Rebuilding…` notice); `append` writes every
row from the viewport's anchor down, a current-width copy below the retained history, on a width change;
`preserve`, Warp, and height-only grows repaint the screen only. Non-destructive settles first recover the
reflowed anchor with a CPR (`CSI 6n`, 200 ms, once more on a multiplexer or after a grow; omp
`#resolveResizeAnchor`'s direct-terminal bound and multiplexer clip model as the fallbacks), so a frame
shorter than the screen stays where it was. Held rows (`tui_hold_history`) keep their rule through all of
this: a rebuild writes the rows above the hold and the screen's tail, and the held block enters
scrollback once it settles. A size change while a fullscreen page is up repaints the page; the normal
screen settles the same way when the page closes. 100 ms after a borrow settles a new size change paints
directly (omp's echo suppression). omp differences left: omp's viewport is its live (unretired) blocks, so
in `preserve` it writes the blocks that no longer fit after the resize into history again at the new
width; omc keeps no width record of its blocks and treats the rows above the repainted screen as history. The CPR is
synchronous and untagged (omp tags each request with a cursor column), and the tmux replay does not
REP-encode its padding.
`tui_set_paint_listener` reports each written frame like omp's `TuiPaint` (rows newly committed to
scrollback, the rows on screen, `reset` for a scrollback clear, `alt` for a fullscreen page); `/record`
feeds its `.ompcast` encoder from it.

**Fullscreen screen mode** (`tui.screen: fullscreen`, `tui_set_fullscreen`; omp's `FramePlan.fullscreen`): the session
keeps the alternate screen; the dock (the rows after the main transcript's `tui_mark_dock`) is pinned to the bottom rows,
also under a short transcript, and the transcript paints at natural height (no card cut, no scrollback) in a window
above it. The window follows the tail, or stays at a row once scrolled (output below never moves it; scrolled back to
the end it follows again). `app.transcript.pageUp`/`pageDown` (a page is the window less one row), `halfPage*`,
`lineUp`/`lineDown` (Ctrl+Up/Down), `top`/`bottom` (Ctrl+Home/End) and `previousPrompt`/`nextPrompt` (Alt+PgUp/PgDn: a user prompt's first row) scroll it while the composer has the keys and no
completion list is open, and the mouse wheel does with `tui.fullscreenMouse` (`tui.wheelLines` rows a report, else
TranscriptWheel's velocity curve). `tui.scrollbar` reserves the right column (the transcript lays out one cell
narrower, `tui_main_width`) for a dim `│` track and a muted `┃` thumb on overflow; without it the last window row reads
`↓ N lines below` while rows hide below. A frame with no changed row and the cursor where it was writes nothing, so an
idle window stays quiet (no false tmux activity alert when switching away). Pages borrow the same alternate screen; on exit the last frame is written to
the normal screen unless `tui.exitTranscript` is off. The pointer (`tui/fsview.c`, omp transcript-pointer.ts; mouse
in drag mode, DEC 1002, unless `tui.mouse` asks for any motion; `tui.fullscreenMouse` off leaves the mouse to the
terminal): a left drag selects cells (inverse), a double click a word (Intl word segments joined by `/-+\~_.`), a
triple click a row; the selection keeps its endpoints while the window scrolls (dragging at the top or bottom edge
scrolls it every 50 ms) and drops when a row's text changes under it; release copies it with `tui.copyOnSelect`
(OSC 52), `app.transcript.copySelection` (Alt+C, Ctrl+Shift+C, Super+C) copies it, the unbound `app.transcript.select*`
motions move its free end. A press on the scrollbar grabs the thumb (accent `█` while held; a press off it jumps
there), a press on the `↓ N lines below` row follows the tail again. `app.transcript.search` (Alt+/) opens the find bar
in the dock's place (`Find: ` field, `n/m` / `No matches`, `enter next · ctrl+enter keep · escape cancel`, `↑ ↓`
buttons): words match case-insensitively with any whitespace run between them, across rows; the current match is
inverse, the others underlined; Enter / Down / Ctrl+G next, Shift+Enter / Up / Ctrl+Shift+G previous, PgUp/PgDn and the
wheel browse, Ctrl+Enter keeps the match's position, Esc / Ctrl+C restore the window. Not ported: keeping the reading
position across a width rewrap.

Fullscreen pages (`/settings`, `/resume`, the Models hub, `/hotkeys`, the setup wizard, the BTW
history, plan review) borrow the alternate screen through `tui_alt_screen(tui, on)`: the normal screen's frame is
parked meanwhile and resumes untouched on exit (the terminal restores that screen, nothing is
repainted); a full render requested while a page is open applies to the normal screen when it closes. An external editor
opened from a page (`$VISUAL`/`$EDITOR`) gets the normal screen back meanwhile; only the page is
repainted after it. A page keeps the keys while a prompt (an ask, an approval, a selector) opens behind it
(`tui_overlay_block_under`, omp blockUnderlyingFocus): the prompt's focus request waits, Esc still closes the page,
and the prompt has the keys once it does.

A focused component may emit `TUI_CURSOR_MARKER` (an APC sequence) where the hardware cursor should
sit (for IMEs). The renderer strips it and parks the cursor there. Renders are coalesced and
throttled like omp's (`MIN_RENDER_INTERVAL_MS`, 30 fps), backing off to twice the last frame's cost
(at most 200 ms) when frames get expensive.

**Threading:** everything runs on the UI thread except `tui_request_render()`, `tui_post()` (run a
function on the UI thread) and `tui_stop()`. The agent worker thread never touches components. It
posts events, which `interactive.c` applies on the UI thread (`uiev_t`, coalesced partial-message
updates). Timers (`tui_add_timer`) drive spinners, smooth streaming reveal and live tool cards.

### Terminal (`term.c`) and input (`keys.c`)

- Raw mode, size, buffered output, and protocol toggles: bracketed paste (`?2004`), focus events
  (`?1004`), and the kitty keyboard protocol (queried at start with a DA1 sentinel; when there is no
  kitty reply, xterm `modifyOtherKeys` mode 2 is used instead). DEC 1007 (alternate scroll) is probed at start; when
  the terminal reports it reset (iTerm2's default) it is set only while the alternate screen is up (pages, the
  fullscreen transcript, a resize borrow), re-asserted when mouse reporting turns off there, and reset on exit, so the
  wheel scrolls full-screen reports as arrow keys without turning the normal screen's wheel into history recall.
- Signals (SIGWINCH, SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP, SIGCONT) arrive through a self-pipe.
  When a terminating signal arrives outside the loop, the handler restores the terminal itself
  (async-signal-safe) and re-raises. An `atexit` hook restores it too. ISIG is off, so Ctrl+Z
  arrives as a key: `app.suspend` calls `tui_suspend`, which restores the terminal, stops the
  foreground process group with SIGSTOP (omp `handleCtrlZ`) and starts a fresh frame on SIGCONT.
- The key decoder handles UTF-8, C0 controls, CSI/SS3 with xterm modifiers, kitty CSI-u (with text
  and event types; the keypad's navigation codepoints, NumLock off, as their keys, `KP_BEGIN` as `clear`, and a keypad
  digit as its navigation key once a modifier is held, like omp's keys.rs `map_keypad_nav`), modifyOtherKeys, Alt via
  an ESC prefix, bracketed paste, focus, and terminal replies. A lone ESC is held for `TUI_ESC_TIMEOUT_MS`. Key ids (`ctrl+c`, `alt+enter`,
  `shift+tab`) are matched against the keybinding table.

### Tern Surface Protocol (`native/`)

A Tern terminal can draw omc's UI itself: the program sends a tree of nodes and hears events back, both as
`ESC _ tsp;<verb>;<body> ESC \` strings on the pty (on Windows the terminal's side comes as `ESC ] 877;tsp;...`). The wire
is a port of omp's `packages/tui/src/native`, and `host.c` below decides whether it is used.

- `native/apc.c`: messages. A body over the limit goes out in chunks that split no code point and never start like a
  parameter; bytes strict JSON has no place for (invalid UTF-8, lone surrogates, raw control characters) are repaired
  first, since the terminal drops a whole message over one. Every inbound event and reply is checked against its shape;
  a joined message is bounded at 24 MiB and 1M values.
- `native/connection.c`: one program's connection. In a Tern pane it starts on an assumed hello and is usable at once; the
  reply replaces what was assumed. It becomes unsupported when DA1 comes before the reply, the reply names another version,
  or nothing comes for 1 s (100 ms more when the loop had stalled); elsewhere the reply has 300 ms. It keeps the terminal's
  width, appearance, motion, visibility, features and credits, and delivers blobs (`native/blobs.c`): the first ones are
  asked about, later ones sent ahead of their frame, dropped ones sent again. Chunks are at most 15,360 bytes, so one
  always fits a single ConPTY write.
- `keys.c` receives messages of up to 16 MiB over any number of reads, searching each byte once, also in the middle of a
  paste. A stalled message is held 5 s, a key pressed meanwhile is still a key, and a late tail within 10 s completes it.
- `term.c` sends the hello query with the startup probes, right before DA1, only for a host set with `tui_term_set_tsp` and
  only where it can arrive (`tui_term_tsp_blocker`): not with `PI_TUI_NATIVE=0` or `TERN_TSP=0`, not in tmux unless the
  hosting terminal set the session option `@tern-tsp` (tmux's `allow-set-title` is then off for the pane until omc stops),
  not in another multiplexer or devenv's reloading shell. A pane that leaves the hello unanswered only inherited
  `TERM_PROGRAM=tern` and is identified again without it. On exit, replies in flight are consumed behind a DA1.

### Keybindings (`keys.c`, `config/keybindings.c`)

- The table holds omp's whole registry in upstream order: the 32 `tui.editor.*` / `tui.input.*` /
  `tui.select.*` actions of `keybindings.ts` and the 45 `app.*` actions of `app-keybindings.ts`, with
  the same default chords (`app.session.new/tree/fork/resume`, `app.tree.*` and `app.stt.toggle` are
  unbound). User overrides replace an action's chords; ids are lowercased like omp's
  `normalizeKeyId`. When the user binds Ctrl+Q or Shift+Up to another action, it drops out of the
  `app.message.followUp` / `app.message.dequeue` defaults (omp `getFallbackKey`).
- `app.interrupt` (Esc) on a running turn (`modes/iqueue.c stop_turn`, after `input.confirmInterrupt`'s dialog):
  queued input returns to the editor and the turn aborts; a turn the model has not answered yet (no text, reasoning,
  tool call or image, streaming or recorded since its prompt) is withdrawn instead (`tc_withdraw_turn`): the run stops,
  the leaf moves past the prompt as Edit does, and the prompt comes back to the editor ahead of what was typed or
  restored since Enter, with no status.
- `kbcfg_init_global` (interactive start) loads `keybindings.yml` from the agent dir, else
  `keybindings.yaml`, else the legacy `keybindings.json` (JSONC). Legacy names (`interrupt`,
  `cursorUp`, `selectModel`, ...) are renamed; a renamed config or one read from the .json is written
  back as `keybindings.yml` in registry order, byte-identical to omp's. `kbcfg_load_merged` layers a
  profile over the default profile's bindings (read only); omc has no profiles yet, so nothing passes
  an inherited dir.
- `key_hook` (`modes/interactive.c`) dispatches every app action through `tui_kb()`: first the global
  listeners (`app.thinking.toggle`, `app.history.search`, `app.editor.external`, `app.local.open` (the `/local`
  picker), `app.display.reset`, `app.tools.expand`), then, while the composer has focus, `CustomEditor.handleInput`'s order (paste image,
  raw paste, suspend, model select / role cycle, thinking cycle, interrupt, clear, exit, dequeue, copy
  prompt, plan, session actions, follow-up, copy line, retry). `/hotkeys` (`ui_hotkeys_markdown`) is built
  from the live table like omp's `buildHotkeysMarkdown`: unbound actions read `Disabled`, and exit keys
  split into a forward-delete row and an exit row.
- Not handled yet although bound (as in omp they still appear in `/hotkeys`): `app.model.selectTemporary`,
  `app.tools.toggleVisibility`, `app.agents.hub`,
  `app.session.observe`, `app.tree.*`, `app.links.hint` and the speech actions; see
  [gaps.md](gaps.md) §2b. `app.approval.approve` is handled by the approval dialog (`ui/approval.c`).
- Non-tty file descriptors are supported (tests): probes are skipped and the size defaults to 80×24.
- `notify.c`: terminal identity (omp `detectTerminalId`, including the tmux client query) and desktop
  notifications in omp's order: Herdr / cmux CLIs, tmux DCS passthrough + BEL, Zellij, else the terminal's
  protocol (OSC 9, OSC 99 single line, BEL), plus the `notify-send` / `gdbus` toast for BEL terminals in a
  Linux desktop session. Writes are flushed at once (omp `writeTerminalSequence`).
- A hang-up (SIGHUP, or EOF / EIO / POLLNVAL on the input fd) stops the loop; a tool thread still waiting on
  the ask dialog or form is answered as cancelled so the exit never blocks on it.

### Editor and composer (`editor.c`, `composer.c`)

The editor ports omp's `editor-component.ts`: word motion, an emacs kill ring (`kill-ring.ts`:
consecutive kills accumulate, Ctrl+Y yanks, Alt+Y cycles older entries right after a yank),
character jump (Ctrl+] / Ctrl+Alt+] then a character), undo (200 steps; omp's `#insertCharacter`
coalescing: a run of word characters is one step, a whitespace chunk and the word after it start new ones),
history, large-paste markers (`[Paste #N, +L lines]`, kept for editors without a host hook such as the ask
prompt), slash-command, `@file` and `#` autocomplete with omp's ranking (each refresh is a fresh list: the
selection restarts at the top), and Enter-runs-command semantics. Slash completion also matches aliases (the alias is the
row), completes arguments (`tui_ac_default_t.args`: subcommands, the live `/effort` levels) and paints
dim ghost text after an end-of-line cursor (`tui_editor_ghost`: the selected item's remainder +
usage, else the command's inline hint); Enter on an argument completion applies it and submits only
when the argument is already fully typed (`#selectedSlashArgumentIsAlreadyTyped`). The metadata comes
from the shared registry (`src/coding/slashcmd.c`) through `src/ui/slash.c` (live descriptions such as
`Fast: on`, `Ultrafast: off`, `Extended context: off` replace the static text like omp's (`/slow` has none)
`getTuiAutocompleteDescription`), followed by MCP prompt
commands (`… (bundled)`), `skill:<name>` commands, file commands (✎, `<hint> - <description>` and the hint as
ghost text while no argument is typed) and prompt templates. `skill:` commands collapse into one
`/skill:` namespace row (`N skills`) until the query commits to the namespace or a bare name / hyphen
segment out-ranks every other command (`collapseSkillNamespace`); accepting the row reopens the popup on
the skills. A `/token` after prompt text (`fix it /co`) completes skills and replaces just the token
(`buildMidPromptSkillCompletions`); once a name prefix is typed it also offers the inline commands (`inline: true` rows
of `slash-commands.json`: `/advisor`, `/fast`, `/ultrafast`, `/slow`, `/effort`, `/settings`, `/model`, `/switch`,
`/session`, `/jobs`, `/usage`, `/todo`, `/debug`, `/dirs`, `/hotkeys`, `/tools`, `/context`, `/changelog`, …; `/fast` and
`/ultrafast` describe themselves `Fast: on|off`, or `Fast: unavailable for <model id>` on a model without the tier, and a
rejected speed warns `<Tier> is unavailable for <model id>.` (Ultrafast on a Fast-only model adds `Use /fast on.` or `Fast is
already on.`; an accepted Ultrafast that runs as Fast says `fell back to Fast`), RPC/ACP getting it as a failed command), ranked by
exact (1000) or prefix (900) name/alias hits. Enter runs the highlighted command with only the `/invocation` removed
(an undoable edit; the rest of the draft and its attachments stay); Tab spells its name, and a command with reviewed
choices (`inlineArguments` on/off toggles, the live effort levels, subcommands marked `inline`) opens them at
`/name `. Typing `/advisor sta` directly lists those choices; Enter, Tab or a click runs `/advisor status`. Free-form
arguments and destructive subcommands are never offered, nor anything inside a draft whose first line invokes a
command that takes arguments; a focused subagent view lists only the choices it runs (`ix_subagent_command`) and
answers the rest with the main-session notice. The editor's token hook (`tui_editor_set_token_hook`) turns a completed
`/skill:<name>` token of a registered skill into an atomic `✦ name` chip (skillChipStyle) that expands back on
submit. A submitted skill renders as `SkillMessageComponent` (`MV_SKILL` in `src/ui/chat.c`): a callout with
the skill rail, chip and line count when the token led the draft, else a user bubble with the chip; Ctrl+O
adds the rendered skill prompt. A `side: true` file command opens the /btw panel titled `/<name> args`.
Its frame is drawn by a composer style, one of omp's 8
shapes: `box`, `band` (default), `claude`, `pi`, `borderless`, `rule`, `field`, `rail`
(`composer.shape`).

**In a Tern terminal** the same editor describes itself as omp's composer (`ui/composer/`, `composer_attach()`): the session's
facts (`composer_facts()`), the header of a viewed subagent, a card per attachment, the mode chip of a shell or side-question
draft, the `editor` field, the bar with Send, Stop or Skip & send, and the open completion as a list or a `picker`. A click on
a card opens a popover with the whole attachment, where a pasted text can be edited. Its pen opens the text in a file block of Tern (`$TERN_EXE open --wait`,
`coding/external_editor.c`), and every save lands in the draft while the block is open. Tern edits the field itself and sends
`edit`, `undo` and `send` events; keys it leaves to the program go through the field's widget (`tui/term/w_editor.c`) and
become the same events, so both end in `tui_editor_field_event()`. Selections, whole characters (an emoji, a letter with its
marks) and the hidden sigil exist only there. An edit names the length of the text it was made on; one made on another text is
dropped. Offsets are UTF-16 on the wire and bytes in the editor.

### Which renderer (`host.c`)

`tui_set_host()` gives a `tui_t` a host (omp `host.ts`): a Tern terminal then draws the UI, any other one gets the cell
renderer. `tui_start()` sends the hello with its probes and waits for the answer, for 250 ms in a Tern pane and 300 ms
elsewhere; a terminal that answers DA1 ends the wait at once. A Tern pane opens its surface even without an answer; it must
come within a second (100 ms more when the loop had stalled), else the surface closes and the cells start at the cursor. Keys
typed meanwhile are kept for whichever renderer comes. `PI_TUI_NATIVE=0` and `TERN_TSP=0` keep the cells. The application is
told by `on_change` and asks `tui_native_rendering()`: natively it draws with the `nerd` symbols, plays no welcome intro, does
not pace streamed text, names the tab after the session and skips the setup scenes about how rows look (omp `frame.tsx`,
`event-controller.ts`, `title-generator.ts`, `modes/setup.ts`).

While the UI is native no cell is written. Every loop round the mounted components bring their nodes up to date
(`native_sync` in `render.c`) and `tui_host_tick()` sends what changed. The root's children up to the transcript are nodes in
`main`, one per transcript block, settled once it is final; compact blocks in a row (`display.toolActivity: concise`,
`tui_set_transcript_compact()`) stand in one `omp.compact` column, which settles with the last of them; the chrome is in `dock`; an overlay is an `overlay` node in `layer`,
a page (`tui_alt_screen()`) one with a `page` prop, which gets a screen surface. What belongs to cells is off: `tui.screen:
fullscreen`, scrollback and its replays, the dock hold, mouse positions, `/record`'s paint listener. `native/rows.c` turns drawn
rows into what a `rows` node may hold: cut to its width, styles closed per row, blank canvases hidden, images split off as
`image` nodes with a blob (`TUI_IMG_NATIVE`), and the caret drawn as a cell in reverse video, because Tern shows its own caret
only in a focused `editor` or `input`. Tern's chat column and sheets are narrower than the pane and cut wider rows, so
`tui_host_cols()` gives each place its width. After a width change live canvases follow at once and settled ones when the size
has been quiet for 120 ms.

A status line is delivered by what it says (`ui_status_delivery()`, the levels of `add_notice()`): a receipt ("Copied to
clipboard") or a hint is a toast, a state that shows elsewhere ("Goal paused.") is not sent, anything else is a row. In cells
all are rows.

`tui_handoff()` / `tui_take_back()` close the surface around an external editor and Ctrl+Z and open it again. When a signal or
`exit()` ends the program without that, the terminal is given back with the surfaces' closing messages first
(`tui_term_set_closing`). A pane Tern wakes from hibernation (`TERN_HIBERNATE_RESUME=1`, taken out of the environment at
startup) gets its first frame once the resumed transcript is in it, after 10 s at the latest.

**The dock** (`ui/dock/`, omp's `ui/dock` and `ui/shell/dock.ts`). `ui_dock_mount()` adds every slot to the root in the text
terminal's order and gives a Tern terminal another one with `tui_set_native_slots()`: pills, `/btw`, a docked report, `/omfg`, the pinned
error, the role track, queued messages, progress, the status row, job lines, the agent tray, and
the composer last, in a column whose contents glide; a `!` run stands at the end of `main` instead. A slot that
shows nothing (`tui_describe_nothing()`) has no node. A selector that takes the composer's place in cells is a dialog over it
(`omp.dock.dialog`; an ask and an approval each have their own box, above it), and the composer keeps its node. What the slots show is `ui_t.dock`.

**After a compaction** the transcript is replayed (`ui_chat_rebuild_in_place()`), and in Tern each row that shows the same message or call
as before takes the old row's node (`tui_component_take_place()`), so the terminal is only told what changed. A collapsed transcript fits Tern's
retention budget again: the rows it had evicted are described anew (`tui_restore_evicted()`), as are those evicted while another view covered the
transcript.

A Tern terminal animates the dock itself: its working row is a `spinner`, an `elapsed` and a `shimmer` node that go out once,
with the age the row had then. Only a retry's countdown is looked at every 500 ms and the jobs' newest output every 100 ms, and a
frame goes out only when what they show changed. In cells the slots share one spinner clock (`dock_clock()`).

**The agent tray.** A Tern with the `tray` feature shows the session's subagents beside the conversation, as omp does. `modes/tray.c` is
the model (which cards, in which order, what each says, the closer look), `modes/trayfeed.c` feeds it from the agent registry and carries
out what is clicked, `ui/dock/tray.c` draws it, `ui/dock/tape.c` draws the Tape, the log of every agent's calls that `/hub` opens there.
`modes/fleetthreads.c` and `ui/messages/fleet.c` are the conversation's side: a receipt for each agent that ended, the messages sent to
agents, and an agent's or a job's thread unfolded in its card. A message can be addressed to agents from the composer
(`ui/composer/address.c`); its pictures go with it, and what an agent did not take comes back into the draft. Nothing of it is followed before a tray has asked for it, and a card that did not change is not sent again.
A click only ever offers what omc does: there is no `tray.allow`, because a subagent's call that needs approval is refused, as in omp.

**What the terminal is told beside the UI** (`ui/title.c`, `coding/program_resume.c`, called from `ui/signals.c`):

| Sequence | Sent to | When |
|---|---|---|
| OSC 7577, the command that brings the session back (`<omc> --restore FILE …`), signed with `OSC7577_TOKEN` | any terminal that set the token | at the start, when the session gets its file, changes, moves or was stopped with Ctrl+Z; cleared by a quit only, so a killed omc can come back |
| OSC 1337 `omp_session_file` | Tern | with the same changes, and only while an OSC 7577 record stands: Tern would otherwise start `omp --resume` on omc's session |
| OSC 7, the directory | Tern | at the start and after `/move` |
| OSC 9;4, busy | Tern, elsewhere with `terminal.showProgress` | while a run or an automatic compaction goes on; cleared on every exit, a crash too |

A launcher that wraps omc names itself with `--resume-prefix '["wrapper","--"]'`; its words lead the command of the OSC 7577 record.

**`/fork` in Tern** (`coding/ternfork.c`) opens the fork in a block beside this one, `/fork window|tab` in a tab, and this session goes on.
`tern` runs on a thread of its own, so the UI goes on meanwhile. When Tern refuses, a bare `/fork` forks in place; when it does not answer
in 10 s nothing else is forked, because the block may still open. omp asks for it with the `fork` request of Tern's daemon socket. omc must not: Tern answers that request by typing
`omp --fork FILE` into a shell, whatever program asked, so omc's session would open in omp. omc runs `tern split` or `tern new tab` with
its own command (this binary by its path, its setup's directories, overlays, model and thinking level: `fork_command()`, the same as in a
multiplexer). Do not replace it with the socket request in an upstream port.

### Native drawing (`native/reconcile.c`, `backend.c`, `screens.c`)

In a Tern terminal the UI tree (`node.h`) is not painted: it is described to the terminal, which lays it out, scrolls and
animates it. `native/backend.h` is the interface: a program opens it on a connection, changes its nodes, and calls
`tui_native_flush()` once per round of its loop (`host.c` does).

- `reconcile.c` turns what changed into the fewest frame ops. It keeps a record per described node (wire id, the props last
  sent, the node's revisions) and compares revisions on the way down, so an unchanged subtree costs one comparison: a frame
  for one changed block among 5,000 takes about 20 µs. Wire ids are omp's keypaths. Overlays and pickers declared in main or
  dock are hoisted into layer. A settled main block keeps only a fingerprint; when it changes after all it is described
  again under its id. A `canvas` goes out as `rows` painted at the terminal's width, or at its `cols` prop's when that is less.
  A resize repaints live canvases only: call `tui_node_touch()` on a settled one that should follow.
- `backend.c` is one surface: frames of at most 512 KiB, the terminal's credits (one while a large change is split), a reset
  after 5 s without an acknowledgement, and frames that echo input ahead of a slow terminal's acknowledgements (two past the
  credits; frames older than 250 ms stop counting). When the terminal loses a message the surface is described again in
  place, at most once a second; when it loses the surface it is opened again, once. The terminal's events go to the node
  they name and up its ancestors. Keys go up from the focused node, then to its widget, then to the program.
- `screens.c` holds the inline surface of the session and at most one screen surface over it: for a page (a full-size
  `overlay` with a `page` prop) or in place of a parked transcript.
- `icons.c` splits Nerd Font glyphs off as icon spans, `measure.c` estimates rows (a tall sheet fills a pane narrower than
  100 columns), `stylesheets.c` holds the CSS sheets sent once per surface, and `mdstream.c` closes what is still open at the
  end of streaming Markdown.

### Theme, color and symbols

- `theme.c`: named color slots (`TUI_THEME_SLOTS`) with omp's theme keys. omp's JSON theme format is
  used unchanged (`{name, vars, colors, symbols}`). The 102 bundled themes are embedded
  (`assets/tui/themes`), and user themes load from `<agent dir>/themes/<name>.json`. The defaults are
  `titanium` (dark) and `light`, chosen by terminal background. Truecolor is used when `COLORTERM`
  (and similar) allows it; otherwise colors map to the nearest xterm-256 color. `colorBlindMode` shifts
  diff-added colors toward blue (`ui/appearance.c`). A theme's `symbols.overrides` (keys of the preset table) are drawn
  as written, key hints included; a blank `key.*` override draws its chord as nothing and keeps no joiner or slash
  (`tui_sym_set_overrides`, applied by `tui_theme_set`). Local Windows consoles draw truecolor; under a `screen*`
  terminfo (GNU screen, byobu) SGR 3 italics are off (`tui_italics`).
- `color.c`: OKLCH/HSV math and the per-session accent color derived from the title (omp
  `utils/color.ts`, `theme/session-color.ts`).
- `agentcolor.c`: agent identity colours (omp `overlays/agent-identity.ts`): Main is the accent; subagents take
  up to six colours in arrival order (creation time), from the optional `subagent1..6` theme tokens (a declared
  `subagentN` keeps slot N), then the theme's `terminal.ansi` hues, then accent-derived hues, then a fixed palette,
  each 3:1 on the terminal background and the Task card tints and 0.10 apart in OKLab. Task progress/result rows and
  the agent hub list colour agent names with it.
- `symbols.c`: glyph presets `unicode` (default), `nerd`, `ascii` and spinner frames, read from
  `assets/tui/symbols.json` (generated from omp's `symbols.ts`). Code uses `tui_sym("status.success")`
  with omp's key names, never literal glyphs.

### Markdown and highlighting

- `markdown.c` renders a marked-style block lexer with omp 19.4's block spacing (one blank row between blocks, none
  before a list that interrupts a paragraph; blank source lines add none of their own): headings, lists with
  hanging wraps, task lists, `▏` quotes, sharp tables with row rules, code fences, OSC 8 links,
  entities and glyph-preset rules. Bare URLs follow marked's url step: `(?:https?://|ftp://|www\.)[^\s<]+` in any case,
  cut by trimBareUrl, a scheme glued to a word stays text (omp's `omp-autolink-boundary`), an address with an `@`
  and no `://` (and a bare `git@host.tld` e-mail run) links as `mailto:` without a URL suffix. Unclosed fences render to the end, so streaming is safe. Nesting
  depth is capped. While a reply streams, a trailing lone `-` line that would underline a paragraph
  (a setext heading) is held back as a bullet being typed. The copy overlay's code/quote blocks
  (`tui_md_extract_blocks`) come from this same lexer.
- HTML follows omp 19.4's `text/markdown` renderer (`renderInline`, `renderHtmlBlock`) over its marked fork's tokens.
  Inline, any well-formed tag (`<name …>` up to the first `>` outside quotes) or `<!--…-->` comment is one raw token.
  Only FORMATTING_TAGS draw structure: `<br>`/`<hr>` break the line, a closed `<p>` or list puts what follows on its
  own line, `<ol start=N>`/`<ul>`/`<li>` become numbered or `•` lines (accent markers) indented by list depth,
  `<span>`/`<text>`/`<blockquote>` vanish, `<code>…</code>` runs become code spans of their source, entities decoded;
  any other tag shows as written. Formatting whitespace between structural tags draws nothing. Entities decode as
  omp's `decodeEntities` (the six named ones and code points 1..0x10FFFF; others stay as written; a surrogate draws
  as omp's terminal writer draws the lone UTF-16 unit). A block (`isHtmlStart`'s element list or a comment) runs to
  the line holding its closing tag (or `-->`); a blank line inside it hands the rest back to Markdown. A block with
  any non-formatting tag shows as written, a comment-only block draws nothing, a lone `<hr>` is a rule, a
  `<blockquote>…</blockquote>` a quote, and the rest renders inline.
- `latex.c` ports omp 19.4's LaTeX math (pi-tui `text/latex*.ts`, pi-utils `math-delimiters.ts`): a parser into
  omp's math tree, the one-line unicode rendering (scripts where every glyph has a unicode form, `^(…)` otherwise,
  `a/b` fractions, vulgar fractions, math alphabets, accents, `\color`/`\textcolor`/`\colorbox` as 24-bit SGR with
  xcolor mixes and CSS names) and the 2-D display layout (stacked fractions, radicals with a roof, limits, matrices
  and cases in stretched delimiters, braces, aligned rows). Markdown takes `$…$`, `$$…$$`, `\(…\)` and `\[…\]`
  spans (Pandoc's anti-currency rules for `$`; a `$` or `$$` body of two side-by-side words and no backslash stays prose), own-line `$$` / `\[` blocks and bare math environments (with an
  `lhs =` line). Glyph tables: `latex_symbols.h`, generated by `build-tools/extract_latex_symbols.py`. Not ported:
  the 256-color fallback (omp's renderer always draws truecolor), mermaid fences (a Rust native in omp), and the
  speculative closing of a math span still streaming.
- `highlight.c` uses hand-written lexers per language family that assign the color category omp's
  syntect-based highlighter (`crates/pi-natives` highlight.rs) would give each token: comment,
  keyword, function, string, number, type, operator, punctuation, inserted/deleted.
  Unsupported languages render plain. The Regular Expression lexer (`re`, and the grep card's
  header pattern) follows syntect's RegExp grammar, checked cell by cell against omp
  (tests/tui/golden/regex.ansi); it restarts at each line, where syntect carries an open set across.
  Python builtin types/exceptions and the JS/TS grammar (identifiers variable color, call and control parens and
  index brackets unscoped, declared names, `new`/`extends` targets, object keys, annotation and conditional colons)
  were probed against omp 18.22.0 (tests/tui/golden/hlpyts.ansi, hlts.ansi).
- `ansi.c` holds the ANSI-aware width, slice, truncate and wrap helpers (escape sequences are zero
  width, tabs are 3 columns). `fuzzy.c` is omp's word-local fuzzy matcher (`fuzzy.ts`) used by
  pickers.

## Coding-agent screens (`src/ui/`)

| Module | Shows | omp source |
|---|---|---|
| `welcome.c` | gradient π logo with a 3 s intro sweep, half-block wordmark, version, weighted tip from `tips.txt` (without those about commands omc lacks) | `prompt/welcome.ts` |
| `statusline.c` | status band / bottom bar in every preset and layout (`box`, `band`, `plain-*`), the `cache_hit` rate over the branch's own assistant turns since its latest compaction or reset (subagent and auxiliary calls stay out, rescanned only when the leaf moves), context gauge with the compaction threshold, the `👥 N` running-subagent and `⚙ N` background-job badges leading the right group, model/thinking/cost/VCS segments (git branch and status read off-thread when a run starts, a turn ends and after a `!`/`$` command, at most every 5 s with an owed read paid on a timer when the run ends; never polled), the draft's mode in the brand's place (a `!` bash or `$ ` python draft's language icon in its mode color, faint for `!!` / `$$`, `btw` for `?`; it leads the bar when the brand is not configured, and the draft's sigil takes the mode color in the composer), the `mode` segment (plan, goal, `/loop`: `↻ Loop: next prompt repeats` / `Loop running` / `⏸ Loop paused` with the budget left and `until: <cmd>`) (the model segment carries the fast-mode `icon.fast` badge when a fast tier is realized and the warning-coloured Anthropic usage-limit label), brand spinner and turn timer, the opt-in `tree` segment (in no preset: the session's place in its tree off the tip of a single line, `🌳 2/3 · 3 ahead /tree`: the branch at the deepest fork with a user turn on each counted side, the user turns past a rewound leaf; hidden while a subagent is focused; `session_tree_position`, memoized per entry count and leaf), composer hints | `status-line/*`, `prompt/composer-hints.ts` |
| `chat.c` | transcript container (blank-row separated blocks), user bubbles, assistant prose and thinking, notices, custom/summary/TTSR messages, what a retry does to the transcript (an auto-retry names its reason, `Retrying (1/3) in 2s · <error> (Esc to cancel)`; an account usage limit reads `<Provider> account usage limit reached; resets in <left>`, the reset counted down live, and keeps the failed attempt's error unpinned and out of the transcript until the saga ends: recovered leaves the dim note, an unaccounted end shows it again), replay from the session tree on resume and branch (a returned `task` card replays with the job's newest frame) | `chat/*`, `chrome/*` |
| `toolcards.c` + `tools/tc_*.c` | tool execution cards: bash, read (grouped), write, edit diffs, grep/glob trees, todo, ask, goal, find, ast, debug, task (live async progress), eval cells, wait, MCP, lsp, web_search, generic fallback. Ctrl+O expands. An `ask` call draws its form as the html streams (cut before an unfinished tag or entity, the last 20 rows unless expanded; a picture shows its loading placeholder) and keeps the draft until the ask panel opens. Generic and MCP JSON args and results use omp's JSON painter (inline previews, packed arrays, ■/□ strips, index ranges). The repaint ticker, previews, background-job frames, run/prior cards, the call-id map (`u->tools`), synthetic cards and the current/pinned assistant view borrow views; `mv_destroy` calls `toolcard_forget`, so a view removed any way (transcript rebuild after a compaction or a focus switch, a superseded retry, an evicted card) leaves none of them dangling | `chat/tool-execution.ts`, `read-tool-group.ts`, `tui/src/tools/*`, `render/*` |
| `setup.c` | first-run wizard: splash, sign in, default model, glyph preset, composer shape, theme, outro. Writes `setupVersion: 2`. `/setup [providers]` (`ui_setup_run_providers`) runs the sign-in scene alone without touching `setupVersion` or replaying the welcome intro | `setup/*` (`lazy.ts` runProviderSetupWizard) |
| `login.c`, `overlays/oauth_selector.c` | "Login to …" dialog running `config/auth*` flows on a worker thread; its provider list, in a Tern terminal with the logins of one vendor behind one row | `overlays/oauth-selector.ts`, `login-dialog.ts` |
| `modelhub.c`, `modelbrowser.c`, `modelrank.c` | Models hub (`/model`, Alt+M): roles, providers, model browser, persistence to `modelRoles.*`; the price column reads a catalog-declared pricing state (`pricing-status`: `included`, `varies`, `unknown`; Cursor's rate-less rows are `unknown`) over a zero rate card, and only rows that are free by rates or declared `free` show and search as `free`; a repeated Enter on the row a role was just assigned on leaves that role alone (its chip now reads as assigned) until the cursor or the strip selection moves, the view changes or a chip is clicked (`#committed`) | `overlays/model-hub.ts`, `hub-frame.ts`, `model-browser.ts`; `ModelItemRanker` in `modes/view-model/overlays/model-browser.ts` |
| `modelpicker.c` | session-only model picker (Alt+P, `/switch`): rows show model names with their provider after them, dim (dropped when the name would get under 16 cells), search by id or name, the detail line leads with the highlighted model's exact `provider/id`; bottom-anchored box over the transcript (`tui_overlay_fill_screen`), the shared browser over the session scope (`ui_session_model_browser`), over-context rows (picking one compacts first through `iq_compact_then`), `@` quick-role rows colored by the Ctrl+P segment palette (`ui_segment_palette`), Alt+P again toggles task mode (red chrome via `ui_box_tone`), Tab / Shift+Tab step all models → each provider (`cycle_scope`), ←/→ a thinking slider for the highlighted model (session mode; status `· thinking <Step>` / `· no thinking`, the pick applies its level); opened once the last online discovery is two hours old it re-runs discovery in the background (`catalog_rediscover`: local servers and the Kiro roster, cooldowns kept), else it refetches the discovered lists over five minutes old or that failed, each at most once a minute (`catalog_view_due`); the open picker and the Models hub (which runs the same check when it opens) re-read the catalog as each part lands, a models.yml saved meanwhile included; `ui_switch_session_model` also serves `/switch <model>` | `overlays/model-picker.ts`, `controllers/selector-controller.ts` (`#showModelPicker`, `switchSessionModel`) |
| `sessions.c` | `/resume` selector (styles/pickers/sessions.ts): compact rows (title, badges current / what made a fork (`rewind`, `/btw`, `fork`, ...) / non-done status, age and size trailing), a detail line under a row (the session's folder in the all-projects scope, then the matching passage while searching, hits highlighted, else a fork's last prompt → reply); automatic forks (rewind, edit, retry, and unrecorded ones keeping their parent's name) fold into one row per family (`N branches · latest …`), Alt+E (`app.session.family`) unfolds a family under its heading into its conversation tree read from the members' files (split rows hollow, each leaf the newest session ending there, a lane graph from `convtree.c`) and folds it back; while searching every session lists on its own; one flat list across projects, search tiers exact title / title / other text by recency then fuzzy, pinned first; Home/End jump to the first/last session; search, all projects, pins, rename, delete; two passes (rows from title slots at once, a background full scan swaps in prompts, status and untitled sessions, keeping query, selection, deletes and renames) | `overlays/session-selector.ts` |
| `usage.c` | `/usage` fullscreen dashboard on the alternate screen: provider cards (worst window first, stacked or inline bars, `% left`, reset countdowns, saved resets, Daybreak, `untouched:` line; the Details view lists each Google AI Ultra account on its own rows: bar and `N% used (M% remaining)`, red in the last 5%, the reset, then `Share of usage by model:` with each model's share, and a missing report reads `Usage temporarily unavailable`), activity heatmap (53 weeks from the session files, theme-accent ramp), `r` refresh, Enter/Tab/`d` Details (the classic per-account report, scroll / wheel), `q`/Esc back / close; `/usage reset` account picker in the composer's place (two-press confirm; the selected account's resets one per line under the hint, id, title, what each clears; an account whose Claude grants clear different limits gets a row per reset, only the one offered next confirmable; `/usage reset <provider>/<id>[:<credit id>]` spends exactly a named reset and refuses a bare target on such an account); the usage lines (`display.usage.enabled`, on, and `display.usage.items`, default `turn.time`/`turn.tokens`/`turn.cost`; the old `display.showTokenUsage` / `display.showTurnTime` migrate to items when settings load): `chat.c`'s turn tally (prompt timestamp to the reply's `completedAt`; user prompts, user-invoked `/skill:` prompts and synthetic developer messages start the clock; a run with no prompt of its own drops a clock older than the last run's end) draws `⏱ 4.0s · 3K tok · $0.02 this turn` (accent clock, dim text) right under the answer that ends a run, live and on replay, and each billed request gets a dim strip of its selected `request.*` items (stamp, `Δ` prompt→request, `took` duration, `⤵` input with cache writes, `⤴` output, `💾` cache reads, ttft, cost, rate; provider orchestration tokens counted) after its tool results, none when the selected items have nothing to show. Usage Items is hidden in `/settings` while Usage Lines is off. Step captions (`display.stepSummaries`, off; shown in `/settings` only while a `request.*` item is selected): a step that called tools (not one of reads only, which omp folds into its read group) gets `› caption` (accent marker, muted italics, one row) above its row from one `tiny`-role request (`coding/stepsummary.c` over `coding/sidereq.c`: the step's text and calls with intents and bounded results, never the user's request or thinking; 512 tokens, temperature 0, 15 s, capped providers skipped); the reply is journaled as a `step-summary` model_usage entry on the step's last result, and a rebuild draws the captions of the selected branch's steps from those entries. Only the main session's steps are captioned live | `overlays/usage-dashboard.ts`, `usage-display.ts`, `usage-row.ts`, `reset-usage-selector.ts`, command-controller `renderUsageReports`, `step-summary/step-summarizer.ts`, `session/side-request.ts` |
| `settings.c` | `/settings` from omp's own registry dump (`assets/tui/settings-ui.json`) | `overlays/settings-selector.ts`, `components/settings-list.ts` |
| `modes/predictctl.c` | composer predictions (`composer.predictions`, on by default; `composer.predictionAlternatives`): after a run settles done, one ephemeral side turn on the session model (`system/composer-prediction-user.md`, 1,024 output tokens where that keeps the request unchanged, 15 s deadline, booked as `composer-prediction` usage) asks for the next message; the reply (quotes and list markers stripped, `NO_PREDICTION` or over 500 chars dropped, up to 4 distinct alternatives) shows as dim ghost text in the empty composer (`tui_editor_set_predictions`): Tab or → inserts it without sending, Tab on an inserted alternative lists them all (` Tab N more`). A turn start, compaction, transcript rebuild, a focused subagent or a new message retires it. Not ported: the prediction metrics; `minimizeEffort` lowers nothing (omc has no mid-conversation effort controls) | `controllers/composer-prediction-controller.ts`, `components/editor.ts` |
| `btw.c` | `/btw` (a draft starting with `?` is the shortcut: `? question` submits as `/btw question`, the composer border takes the `btwMode` theme colour and Esc clears it like `!`/`$` drafts; a bare `?` stays a prompt): inline answer panel below the transcript (the draft's pasted pictures go with the question: the title, the history list and the history's Question show their `📷 #N` labels instead of the image markers, and where the terminal draws images (`terminal.showImages`) each picture draws on its own rows under the box after a blank row, sharing the rows the screen leaves below it less 8 for the composer and status; streams Markdown, Esc cancels then closes, `c` copy, `f` follow up, `b` branch, `btw.inject` (on by default): an actionable request drafts a steer in an `<inject>` block, drawn between two hairline rules over `Send as steer` (the history's latest turn adds the key) / `➤ Sent to main`, `app.btw.inject` (Alt+I, footer `to steer`) steers or starts a main-session turn with it, unexpanded, once per answer, as a `btw-inject` user turn the transcript draws as a `btw → main` head over its text behind the success `btw.rail`, never a user bubble; it starts the turn clock but never titles the session), fullscreen BTW history (topic list + answer pane, follow-up composer, copy, cancel, inject), the controller (session moves dispose it) | `controllers/btw-controller.ts`, `overlays/btw-panel.ts`, `overlays/btw-inject.ts`, `overlays/btw-history-panel.ts` |
| `omfg.c`, `overlays/omfg_panel.c` | `/omfg <complaint>`: the model writes a stream rule that would have caught what the user complains about, in side turns booked as `omfg`. Up to three attempts run on a worker thread; each parses the reply (`coding/omfgrule.c`: JSON to rule file, a condition escaped twice unescaped once), checks the rule against the assistant's earlier outputs with a TTSR engine of its own and hands the next attempt what was wrong. The panel shows the candidate as it streams and stays while the dialogs in the composer's place ask: `Save anyway?` for a rule that matched nothing, this project (the config directory rule discovery reads there, `.omc/rules` or an existing `.omp/rules`) or global, an amendment, overwrite. A saved rule is registered in the running session. Esc cancels or dismisses; another `/omfg`, a session switch or a fork ends it. A dialog waits for one that is open and comes back after an approval that took its place | `controllers/omfg-controller.ts`, `controllers/omfg-rule.ts`, `overlays/panels/omfg-panel.tsx` |
| `forms/swipe_deck.c`, `swipe_look.c`, `swipe_faces.c`, `card_raster.c` | a `<booldeck>` ask: 3D cards in characters, thrown by keys, with notes, pips and a tally (see "Asks, approvals and other dialogs") | `ui/forms/html-form/swipe-*`, `ui/styles/forms/{swipe-deck,swipe-faces,card-raster}.ts` |
| `formdlg.c` | the `ask` tool's HTML form in its own slot above the working row, the composer staying under it (`ui_ask_slot_new`; the working row brings the blank row under it): every question stacked in one fixed-height `Ask` panel (`Ask · 2 of 5 answered`, at most 70% of the terminal less `ASK_RESERVED_ROWS` 8), the focused question open (its context, section title, option rows with an `Other:` input, one-row `‹ value ›` dropdowns that open a box, text inputs and textareas) and the rest folded to `✓`/`○`/`!` + question over their answer, placeholder well or up to four option chips (chosen ones `✓` on the success tint, `+N`), Submit folding all; the body scrolls to keep focus (and the question's head when it fits) in view with a scrollbar, ↑ on a question's first row peeks up to a cut-off head, pictures it would cut are scrolled past or drawn as a dim frame; ←/→ (choices) open the previous / next question, PgUp/PgDn page through the open question's hidden rows (the body less a row) before opening its neighbour; the mouse wheel over the card (fullscreen, or inline with `tui.mouse`) scrolls the open question three rows a notch without moving the highlight, and past the question's edge or off the card the transcript takes it (`ui_form_wheel`, `tui_frame_row_at` mapping fullscreen rows too); scrolled off the highlight, ↓ brings it back and any other key acts on it; per-option notes (`app.ask.note`: `n` on option rows, Alt+N on dropdowns; on any option, chosen or not (`✎ note` on the success tint or dim; ⇧⏎ starts a new line; a note on an unchosen option is sent with `unchosen: true` and reads `(not chosen)`), the note editor covers the rows under its option), validation on Submit (`N to fix`, the first bad question opens), `ask.timeout` countdown (`(Ns)` in the title, any key resets it), `app.ask.hide` row, `<img>` pictures loaded in the background (http(s), `data:`, files; rasters through the inline image layer). Keys move between the ask and the composer: the ask takes them when it mounts unless the composer holds a draft; Esc and Tab past Submit give them to the composer, Shift+Tab (`app.thinking.cycle`) and ↑ on the composer's first line give them back. While the ask holds them the composer draws faint with the ask's key hints as its placeholder; with the keys the composer's hint reads `↑ answer the questions above, or type here to skip them`; a plain draft (not `/`, `!`, `$`, `?`) adds `⚠ Sending your message skips these questions · ⇧⇥ answers them` as the panel's last row. The status line's spinner is `cmd.question` while an ask waits; the pending call paints no transcript card. Sending the draft steers the turn: the tool closes the form (its dialog signal is the run's abort or a user steer) and answers `Ask interrupted by message. Answers the user gave before it:` with the fields changed from their defaults and the notes (`ui_form_dialog_given`); Esc in the composer interrupts the turn (`Ask input was cancelled`) | `html-form/dialog.ts`, `chrome/ask-fold.ts`, `html-form/media.ts`, `controllers/extension-ui-controller.ts` (`#mountAsk`), `tools/ask.ts` |
| `ask.c` | the questions dialog (now only `cfg://` change approvals) in the composer's place, still the pre-19 tabbed layout (omp draws `cfg://` approvals as a hook selector; its stacked `AskDialogComponent` serves extension `askDialog` calls, which omc does not have) | `overlays/ask-dialog.ts`, `hook-editor.ts` |
| `approval.c` | the tool-approval prompt in the composer's place: `Allow tool: <t>` panel, details (accent, one clipped row each, 8 rows then a scrollbar; `app.tools.expand` swaps in the full prompt wrapped, PgUp/PgDn scroll), choices (`☐ Remember across sessions` toggle + grants, `Approve` / `Approve Once`, `Approve <t> for this session`, `Deny`), key-hint footer; `app.approval.approve` (Ctrl+Enter / Ctrl+Q) approves, Esc denies, Enter and the approve key arm 500 ms after mount; the composer stays beneath it and takes typing: a draft turns Deny into `Deny and send message`, and the message sent with Enter is queued as steering (delivered first) and denies the call; the bridge blocks the tool thread (one dialog at a time; an abort or UI exit denies); the call reads as blocked (`kind=permission`) in the title / OSC 7501 and Warp gets `permission_request` / `permission_replied` | `overlays/approval-dialog.ts`, `controllers/extension-ui-controller.ts` (`showCollabAwareApproval`) |
| `histsearch.c` | Ctrl+R prompt history search over `prompt-history.jsonl` | `overlays/history-search.ts`, `session/history-storage.ts` |
| `hooksel.c`, `attach.c` | hook selector with option descriptions and optional option icons (symbols.icon names in a two-cell slot before the label; the large-paste menu's code / file / tag / pen); attachment chips and band, image / large / raw paste | `overlays/hook-selector.ts`, `prompt/attachment-chips.ts`, `controllers/input-controller.ts` |
| `overlays.c` | selector host, thinking selector, `/hotkeys` markdown | `overlays/thinking-selector.ts`, `hotkeys-markdown.ts` |
| `modes/extractl.c` | `/changelog [full\|last [N]]` report panels (Recent Changes / Last Release / Last N Releases / Full Changelog over the embedded omp CHANGELOG, `coding/changelog.c`, with the dim `Use /changelog full …` hint), `/force` and `/skillful` status lines and their live autocomplete descriptions (`Force: N active tools`, `Skill listing: on`), `/setup`, `/pause` (`ui/pause.c`: pause-screen.ts over the agent pause gate), `/debug` (`modes/debugctl.c`), `/record` (toggles a `coding/record.c` writer on the renderer's paint observer; `● REC` in the status line's `stream` segment), the startup "What's New" block under the welcome banner (DynamicBorder, bold accent title, summary or markdown, DynamicBorder; `startup.changelogMode`) | `controllers/command-controller.ts` (`handleChangelogCommand`), `slash-commands/builtin-{session,control,modes}.ts` |
| `pause.c` | `/pause` screen: engages the agent pause gate (`agent_pause_gate_*` in `agent/agent.c`), owns the alternate screen with the bar glyph, title, body, settling status (unsettled turns / unfinished jobs, refreshed every second) and `paused for m:ss` clock, the compact card below 64x23 and its 1–3-row forms; the interrupt key / Enter / Space / Ctrl+C resume. A run parked at the gate gives up its sleep-prevention hold (`hooks.pause_change`) and takes it again before work resumes | `overlays/pause-screen.ts` |
| `modes/updatectl.c` | the startup update check (detached thread, 5 s, silent on failure) and its "Update Available" notice (warning DynamicBorder, bold warning title, muted `New version X is available. Run: ` + accent `omc update`, warning DynamicBorder) after the startup transcript; `update.auto`: follows the detached worker's status file and shows `→ v<new>` (progress bar + percent, `updating…`, `✔ next launch`, `⚠ update failed`) after the welcome banner's version label (`welcome.c` `ui_welcome_set_update`) | `main.ts` `checkForNewVersion`, `utils/ui-helpers.ts` `showNewVersionNotification`, `cli/auto-update.ts`, `prompt/welcome.ts` `VersionUpdate` |
| `modes/debugctl.c` | `/debug` and Shift+Ctrl+D: the "Debug Tools" select sheet in the composer's place (7 rows, each led by its tool's glyph padded to two cells, none under the ascii preset; no search; `⏎ select · ⎋ close` under the rows) and its tools (artifact folder, report bundles via `coding/debugtools.c`, system info and terminal state between DynamicBorder rows, transcript export, cache-clear confirm) | `debug/index.ts`, `apps/debug/terminal-info.ts` |
| `report.c` | command reports: docked in the report slot (between the `/btw` panel and the banner) when the box fits the rows above the chrome below it (measured from the last frame, omp's `commandReportRows`), else a focused full-screen page on the alternate screen; Esc dismisses the docked one; transcript resets drop both. Also the full-screen sheet host for `/context` | `overlays/report-panel.ts`, `controllers/command-controller.ts` (`showCommandReport`) |
| `context.c` | `/context` viewer: Overview (summary, occupancy map, legend) → category previews → entry page | `overlays/context-viewer*.ts`, `chrome/context-*.ts`, `session/context-view.ts` |
| `move.c` | `/move` overlay: `Path:` input over a live directory list (children of the cwd sorted with an approximation of localeCompare, or a case-insensitive filter of the typed prefix's directory in readdir order, 15 shown), Tab fills the highlighted path, Enter confirms it (else the typed path), Esc cancels; shown bottom-anchored over the full screen | `overlays/move-overlay.ts`, `modes/move-directory-source.ts` |
| `agenthub.c` | subagent visibility (WP-22): the "Subagents · N running" HUD above the working row (`display.pinnedAgents`, `display.subagentLivePreview`); the Agent Hub on the alternate screen (`/hub` opens the Activity tab; Alt+A, Ctrl+S and ←← on an empty composer the Agents tab): a split frame (`SplitPane` 0.58 / min 48 / right min 34 / split at 96) with the roster (frozen ranks, Flat / By parent tree rails, usage summary, `/` fuzzy filter over id and display name, else the row's task summary, `… N more` windowing) and the inspector (PgUp/PgDn scroll; Tab on narrow terminals), the Activity log (live progress rows merged with transcript rows, follow / filter / scope / search), `r` revive, `x` kill (its background jobs and the agents it spawned end with it), Home/End the first/last agent or activity row, ←← closes; the transcript viewer over it (Enter on an activity row: replay through `ui_chat_replay_into`, 250 ms refresh, message box that revives and prompts the agent, stats line, j/k/g/G/PgUp/PgDn); session focus (`ui_focus_agent`: `u->view` pins the subagent's `app_t`, the transcript listener moves to it, the chat rebuilds from its messages, the status line shows `👻 <id>` dimmed and the outline goes faint; the composer prompts the agent, Esc / ←← return to main, a killed or released agent drops the view). Registry changes reach the UI through one coalesced `tui_post` | `overlays/agent-hub*.ts`, `agent-activity.ts`, `agent-transcript-viewer.ts`, `running-subagent-badge.ts`, `modes/controllers/session-focus-controller.ts`, `modes/interactive-mode.ts` (`renderSubagentHudLines`) |
| `agentshub.c` | the `/agents` hub (WP-22b, port of overlays/agents-hub.ts on hub-frame.ts, text mode): alternate screen, "Agents" split frame (sidebar 16-24 cols: ⬢ All agents, ● Project / User / Bundled, + New agent), body with a status row, type-to-filter search, the agent list (dot, name, source tag, right-aligned override / `pre:` / `adv:` badges, `+ New agent…`) and a pinned detail block (description, `model:` patterns → resolved, prewalk, advisor, file). Enter opens the agent strip (enable/disable, model, prewalk, advisor chips), a property opens its value strip (agent default / on / off / pick model… / pattern… / clear override), "pick model…" swaps the body for the model browser, "pattern…" an inline input; Space toggles, Ctrl+R reloads. The New agent flow streams the agent-creation architect on the session model, reviews the spec (Tab scope, r regenerate) and writes `<agents dir>/<id>.md`. Settings: task.disabledAgents / agentModelOverrides / agentPrewalk / agentAdvisor (global config.yml) | `overlays/agents-hub.ts`, `modes/agents-hub-deps.ts` |
| `coding/schedule.c` (+ `modes/interactive.c`) | `/schedule <2h30m\|14:05\|9pm\|reset> <prompt>`, `/schedule [list]`, `/schedule cancel <id>\|all` (session/scheduled-prompts.ts): prompts kept as `scheduled_prompts` custom entries (newest snapshot wins, the session is written so a quit keeps them), sent as user turns once due (follow-ups behind a running turn, retried every 2 s during a compaction), reloaded on resume, `/new` and fork. `reset`/`limit` uses only the usage-limit block omc knows of (no usage-report refresh); the status-line countdown row is not drawn | `session/scheduled-prompts.ts`, `slash-commands/builtin-session.ts` |
| `panels.c`, `todocmd.c` | `/session` info overlay (bottom-anchored over the full screen) + `delete`/`pin`, `/tools`, `/jobs [full\|kill]` (the job tree of the session and its subagents, `buildJobTree`), `/todo` verbs | `overlays/session-info-overlay.ts`, `job-tree.ts`, `prompt/tools-markdown.ts`, `controllers/todo-command-controller.ts` |
| `dock/*.c` | the live rows between the transcript and the composer, a file per slot, each a node with its look (see "The dock"): the working row, a retry's countdown, a compaction, the `F5 to retry` hint (`status.c`, `working.c`; "Waiting for background job <id>" while a finished run only waits on jobs, Esc stops waiting), the background compaction beside a turn (`progress.c`), the job lines, the queued messages, the pinned error, the Ctrl+P role track, `!` runs of a running turn, Tern's HUD pills | `ui/dock/*.tsx`, `ui/styles/dock/*.ts`, `ui/shell/dock.ts`, `ui/overlays/panels/error-banner.tsx` |
| `dock/todo.c` | the todo HUD above the composer: the active stage's tasks on a progress spine, following stage titles, `/todo expand`; folded into the status row (`TODO 2/5 · ☐ next`) under 18 rows; a finished plan dismissed after `tasks.todoClearDelay` and persisted as a `todo_hud_state` entry | `ui/dock/todo.tsx`, `ui/styles/dock/todo.ts`, `tools/todo.ts` (HUD state) |
| `tree.c` | `/tree` session tree selector: at each fork the side branches come first, nested one level, and close (`└─`) before the line that went on (the branch holding the current leaf, else the largest, newest of equals) continues at the fork's depth, so depth grows only with side branches nested in side branches (omp 8cca4056af); `│` guides, shared gutter offset, filters, fuzzy search, labels, branch jumps; filtering is lazy like TreeView (applied on the next render/navigation). The Branches tab (the default; Alt+B swaps it with the entry list) draws the conversation's lane graph from `convtree.c`, one row per split and branch end; a graph wider than the content budget shows the lanes around the selected row with the rest behind `…` | `overlays/tree-selector.ts`, `components/tree-view.ts` |
| `convtree.c` | Conversation tree of a session's branches (splits at the turn that diverged, bookkeeping entries skipped; at a split the first path's branch first, elsewhere the largest), its rows (leaf named by why it split, detail its last exchange), the fork-tree layout (later branches drawn and closed before the first goes on at the fork's lane, as `git log --graph`) and lane-graph gutters with lane windows (`ct_term_lane_window`; also `/resume` families, whose forks lead with the one toward the current session, else the largest) | `session/conversation-tree.ts`, `view-model/overlays/conversation-rows.ts`, `view-model/overlays/session-families.ts`, `styles/pickers/fork-graph.ts` |
| `rewind.c` | fullscreen rewind page (alternate screen): the branch replayed through `ui_chat_replay_into` into its own container, rows exactly as each view draws them (tool cards keep the Box padding the live transcript strips, a user `!cmd` / `$ code` run has none), dotted outline, sibling-branch strip with a 160 ms eased camera slide, word filter. A pick moves in place like a `/tree` pick (`treectl.c` over `app_navigate_tree`): the path it leaves stays in the session file as a branch, a user request rewinds past itself and its text replaces the draft, any other entry is kept (through its tool-call batch's recorded results); a pick while a turn runs aborts it and moves once it settled, and `branchSummary.enabled` offers the summary prompt first. Also the shared transcript-selector engine (`ui_tx_*`: replay with per-target entries, row rendering, outline in any colour with a top-rule caption, browser frame, scroll keys, SGR mouse) | `overlays/rewind-selector.ts`, `chat/transcript-outline.ts`, `chat/transcript-browser.ts` |
| `copysel.c` | `/copy` picker (alternate screen, `ui_tx_*` engine): green outline on the turn Enter copies with a `N blocks ⇥` caption, Left/Right jump between user turns, `f` filters the turns by words (shared with `/rewind`: `turn_filter_*`), Tab replaces the turn with its captioned block previews (fenced code highlighted, `>`-quotes, bash/eval commands, tool output, http(s) links; 12 rows then `… +N more lines`), Enter copies the block, `o` / clickable `↗ open` open a link, `⧉ copy` clicks copy, `a` earlier turns, Ctrl+O expand; also the copy-targets helpers (`ui_md_extract_blocks`, `ui_md_extract_links` from the renderer's own OSC 8 spans, last code / command / link) behind `/copy code\|cmd\|link` and `/open` (`modes/copyctl.c`); `/copy local` creates and copies the session's local:// directory, which `/session` lists as `Local:` | `overlays/copy-selector.ts`, `overlays/copy-targets.ts`, `controllers/selector-controller.ts` (`showCopySelector`) |
| `planreview.c` | fullscreen Plan Review (sections, Contents sidebar, delete/undo, annotations, options, model-tier slider) and the composer-slot hook selector (`ui_hook_select` / `ui_hook_confirm`); `overlays/plan_save.c` the "Save plan" path prompt, `overlays/hook_dialogs.c` the hook editor (`ui_hook_editor`: box frame, Enter newline, Ctrl+Q / Ctrl+Enter submit) | `overlays/{plan-review-overlay,plan-toc,plan-save-overlay}.ts`, `chrome/overlay-box.ts` split frame |
| `signals.c`, `recap.c` | terminal title with run state and spinner (CSI 22/23;2t title stack, `tui.titlePrefix` marker in front), OSC 7501 program status, completion / error / ask notifications, Warp OSC 777 events, the idle recap row | `utils/title-generator.ts`, `utils/run-status.ts`, `controllers/event-controller.ts`, `modes/warp-events.ts`, `session/idle-maintenance.ts`, `chat/recap-notice.ts` |
| `mcpcmd.c`, `mcpwizard.c`, `sshcmd.c` | `/mcp` (help/list/resources/prompts/notifications reports; add, remove, test, reauth, unauth, enable, disable, reconnect, reload as bordered command messages; the animated `Connecting to "x"...` row; the `━━━ OAuth Authorization Required ━━━` block with the wrapped copy-URL rows; Esc stops an OAuth wait or a running `/mcp test`, `/login <value>` pastes the code), the startup `Connected to MCP server: x.` status, live MCP tool / prompt refresh and the `mcp.notifications` injection; the Add MCP Server wizard in the composer's place (name, transport, command/args or URL, connection test with auth detection, OAuth sign-in + health check or API key, scope, review); `/ssh add\|list\|remove\|help`; server-name argument completion for `/mcp` | `controllers/mcp-command-controller.ts`, `overlays/mcp-add-wizard.ts`, `controllers/ssh-command-controller.ts`, `slash-commands/builtin-completions.ts` |
| `appearance.c`, `widgets.c`, `slash.c` | theme/glyph/color-blind state, box chrome and key hints, slash-command metadata | `theme/theme.ts`, `chrome/overlay-box.ts`, `slash-commands/builtin-*.ts` |

**Tool cards** (`src/ui/tools/`, contract in `tc_view.h`) are pure functions of a `tc_call_t` snapshot (args, result
content and details, lifecycle flags), so they are unit-tested without a running UI. Their input is omp's `details` shape: a
session written by omp renders the same in omc. A converted tool has two halves. Its presenter turns the call into omp's
`tool` node (head facts and a body of nodes; no rows, widths or colours); its look draws that node in any other terminal and
reads nothing but the node. What only the look needs is in the node's `term` prop, which is never sent. A tool without a
presenter of its own gets the generic card's (`tc_default.c`). Whatever a presenter passes on, no prop but the text of an
`ansi` node reaches a Tern terminal with an escape sequence (`make_plain`).

In a Tern terminal a click on a card's head folds or unfolds that card; with concise tool activity it opens a call's line into
its card, in a run of reads each read on its own. Ctrl+O and a change of the tool activity end such folds. A search card lists
the first two files while folded and all of them unfolded, so folding describes the call again.

**URL write cards** (`tc_write.c`, omp `ui/tools/write.tsx` + the `write-card` look in `styles/tools/write.ts`): a
`write` to `agent://` is a peer message (`✉ IRC ➤ <recipient>` with the receipt outcome or `broadcast · N delivered ·
N failed`, the message quoted behind a dim rail, three lines collapsed with `… +N more lines ⟦Ctrl+O: Expand⟧`, whole
and wrapped expanded, receipts on tree branches when several or any failed); `proc://` is `Proc stdin|mode|kill <id>`
with the service's facts, the input quoted and cancelled jobs on branches; `cfg://` is `Config: <setting> ⟦persist⟧`
(or `⟦session⟧`, `⟦declined⟧`, `⟦unchanged⟧`) over `previous → value`. While the path streams in and could still
become one of these URLs the call draws nothing. The write results carry `details.message` (`op`, `from`, `to`,
`receipts`), `details.proc` and `details.cfg` as omp's do.

**Tool commands in bash cards** (`tc_toolcmd.c`, omp `styles/tools/tool-command.ts`): the cards of the tool commands a
`bash` run invoked lead its `Output` section, a blank row before what the run printed. A command without a look of its
own draws the generic card bare (no tint or pad) on one row while collapsed: its tool's icon in muted (the error glyph
when it failed), the label and the args summary; it carries output only when it stands for the whole run.

**Wait runs** (`toolcards.c`, omp `modes/utils/displaceable.ts`): a settled `wait` card stays open for what lands next
when it is a waiting poll (every watched job still runs), a wait cut short by a message, or one that ran out with nothing
to show (`expired`). The next `wait` call takes its place: the earlier card leaves the transcript and the new one counts
the run's waits in its head (`· 3 waits`) and carries the output its jobs reported. An `async-notify` notice landing
below an open, unexpired card joins it (`ⓘ Background job output <id> (N lines)` over its latest lines, all of them with
Ctrl+O); otherwise it draws its own block. Visible replies, thinking and other messages close the card in place (a bare
waiting poll stays open), and a user prompt, a usage row, the run's end, another tool call or a rebuild seal it. A card
whose rows reached the terminal's scrollback is never retracted. The live path and the transcript replay fold the same
way.

**Cards of the agent tools.** `tc_common.c` holds what their presenters and looks share (omp `agent-common.tsx`): notes, errors,
file rows, and `tc_facts()`, what a look starts from. A card holds a long output once: `tc_term_text()` keeps the terminal's
text apart only where it differs from the node's. `tc_irc.c` draws a message between agents (`omp.irc.incoming`), also outside
a tool card. In a Tern terminal a `task` card has one `agent` node per subagent, which Tern animates and counts, and a `wait`
card one tile per job. `toolcards.c` takes the clicks: `job.output=<job>` shows or hides a settled job's output in its card, and
`fleet.open=<agent>` views that agent's session. A running command's tile takes no click, since its output is not known there.

### Loop mode (`modes/loopctl.c`, `coding/loop.c`)

`/loop [count|duration] [--while|--until '<cmd>'] [prompt]` toggles omp's loop mode (InteractiveMode
`handleLoopCommand` / `#enableLoopMode` / `disableLoopMode`). The arguments parse like `parseLoopArgs`
(`10`, `10m`, `1h30m`, `10 minutes`, one shell-quoted condition flag, the rest is the prompt; limit- or
flag-shaped typos are errors). The prompt the user submits while idle (or the inline prompt, which runs
through the normal submit flow) becomes the loop prompt; `worker_done` calls `lp_run_end` and, 800 ms
after the run ends, the iteration checks the budget (`Loop limit reached.` / `Loop time limit reached.`),
runs the `--while` / `--until` command in the session cwd off the UI thread (`proc_shell`,
`loop.conditionTimeoutMs`; exit 0/1 decide, anything else stops with the first output line), consumes one
iteration, applies `loop.mode` (`compact` through `iq_compact_then`, `reset` as `/new`) and re-submits.
Esc (`iq_escape`, after a running compaction) aborts the live turn and pauses the loop; the next prompt
resumes it. The status line `mode` segment shows the state; like omp nothing repaints an idle screen for the
duration countdown. Loop mode wins over goal continuations.

## How parity is verified

1. **Side-by-side harness** `tests/tui/compare.sh`: the installed `omp` and `build/omc` run in two
   tmux sessions of identical size, both talking to the scripted mock model through throwaway agent
   dirs and HOME. `keys` sends the same input to both, `shot` captures plain text and ANSI, and
   `diff` compares them. `replay <spec>` resumes the same scripted transcript
   (`tests/tui/specs/*.json` → `mksession.py`) in both apps, so cards render from arbitrary
   args/details without running tools. `celldiff.py` diffs captures cell by cell (glyph, fg, bg,
   attributes).
2. **Golden captures** cut from omp screens with `mkgolden.py`:
   - `tests/tui/golden/*.ansi` (markdown fixtures, thinking, user bubble) are checked by
     `tests/test_tui.c`;
   - `tests/fixtures/chrome/` (welcome, status band) are checked by `tests/test_chrome.c`;
   - `tests/fixtures/toolcards/` are checked by `tests/test_toolcards.c`.
   These run in `make test`, without omp installed.
3. **Byte comparison** `tests/tui/bytediff.sh <other omc>`, for changes that must not show: both binaries play the same
   sessions and every byte they write has to be the same (see [testing.md](testing.md)).

Treat any visible difference from omp as a bug. When omp is updated, re-run the harness against
the new version and refresh the captures. See [testing.md](testing.md).

## Image attachments (`ui/attach.c`)

Ports of omp's input-controller image paste flow and `prompt/{composer-attachments,attachment-chips}.ts`:

- A bracketed paste (or drag and drop) whose text is one or more image paths (`.png .jpg .jpeg .gif .webp`;
  absolute, `~/`, `./`, `file://`, quoted or shell-escaped; a whole-text path with spaces such as macOS
  screenshot names) attaches each image instead of inserting the text. An empty bracketed paste and `ctrl+v`
  (`app.clipboard.pasteImage`) read an image from the clipboard (`wl-paste` / `xclip` / `osascript`), falling
  back to the clipboard text; clipboard images are saved as `local://pasted-image-<hash>.<ext>`.
- Each attachment is normalized for the model (unless `images.noAutoResize`) and the buffer gets an atomic chip
  `📷 #N` (bold, identity color from omp's six-color palette) that expands to `[Image #N, WxH]` on submit.
  Referenced attachments draw as 14x6 rounded cards (`📷 #N` title, centered icon, `WxH` caption) after a blank row,
  above the status row (so the working row stays put as cards come and go).
- On submit, unreferenced attachments are dropped and markers renumbered (`compactImageMarkers`); each image
  with a file behind it sends the hidden `image-attachment` notice (`prompts/system/image-attachment.md`) as a
  developer turn before the user message. User bubbles show `[Image #N, ...]` markers as chips, and the
  attached images under the bubble where the terminal draws images (Kitty, iTerm2, SIXEL; `terminal.showImages`
  hides them).
- Errors follow omp: `Image not found at <path>` (with the SSH hint), `Pasted path is not a supported image`,
  `Image file too large: ...`, `Failed to read pasted image path`, `Clipboard is empty`.

Not ported: Kitty-graphics thumbnails inside the cards (the icon fallback is what omp shows in terminals
without Kitty Unicode placeholders), video contact-sheet attachments, chip hyperlinks.

## Editor I/O (WP-6)

- **External editor (Ctrl+G, `app.editor.external`)**: `ui_external_edit` (`modes/interactive.c`) ports
  `getEditorCommand` (trimmed `$VISUAL`, else `$EDITOR`) and `openInEditor`: the text goes to
  `$TMPDIR/omc-editor-XXXXXXXXXX<ext>`, `sh -c '<editor> "$1"' sh <file>` runs with the pane's stdio while the
  TUI is stopped (a fullscreen page hands the alternate screen back first), a zero exit reads the file back,
  and one trailing newline is trimmed unless the caller keeps it (plan files). The composer sends its expanded
  text (chips expanded) as `.omp.md` and warns `No editor configured. Set $VISUAL or $EDITOR environment
  variable.`; the ask dialog's "Other" / note prompts and the hook editor use `ui_dialog_external_edit`
  (`.md`, silent without an editor, like `editDialogExternally`).
- **History search (Ctrl+R, `ui/histsearch.c`)**: `overlays/history-search.ts` in the composer's place
  (OverlayPanel `History`: the search Input with its inverse cursor cell, up to 10 rows centered on the
  selection with a scrollbar column, query tokens in the accent color, the `pickerAge` flush right, the
  `↑/↓ navigate · ⏎ select · ⎋ cancel` hints). omp's SQLite `HistoryStorage` is replaced by
  `prompt-history.jsonl` folded the same way: one row per `normalizePrompt` form with its latest
  submission's time and cwd, newest first; a query keeps rows matching every whitespace-delimited term, either as one
  phrase of the term's letter/digit runs (adjacent words, the last a prefix: `git-commit` finds `git commit`) or
  literally as a case-insensitive substring (`a/b` needs `a/b`), at most 100. The jsonl is folded once when the sheet
  opens, so typing only filters; the list keeps the tallest height it has had, so a narrowing query never moves the
  screen. Enter puts the prompt in the composer, Esc cancels.
  It does not open while a dialog (hook editor, select, ask dialog) holds the composer's place; over the docked ask
  form it does. The ask and form dialogs pass Ctrl+T, Ctrl+G (outside their own prompt), Alt+L and Ctrl+Shift+O on.
- **Large pastes (`ui/attach.c`)**: a marker-sized paste (> 10 lines or > 1000 chars) in the composer becomes a
  text-attachment chip `📄 #N` (`tui_editor_insert_text_attachment`, numbered per draft, palette offset 2)
  whose card in the attachment band shows the first 4 rows x 12 cells and `+N lines` / `N chars`; it expands
  to the pasted text on submit. From `paste.largeMenuThreshold` lines (default 100, 0 = off) the large-paste
  menu opens first (`ui_hook_select_desc`, `ui/hooksel.c`): `Attach as a wrapped block` (`<attachment>` …
  `</attachment>` behind the chip), `Attach as local file` (`local://paste-N.md` in the session's local
  root, `Saved N pasted lines to local://paste-N.md`) or `Paste inline` / Esc (the chip). Over
  `paste.autoFileThreshold` lines (default 2000, 0 = off) `Attach as local file` leads the menu, so it is selected.
- **Raw paste (Ctrl+Shift+V)**: the clipboard text (`pbpaste` / `wl-paste` / `xclip`) inserted as typed, no
  chip or marker; `No text in clipboard to paste raw`, and the SSH clipboard notice over SSH.
- **`#` prompt actions and GitHub references**: `#query` lists omp's seven actions (copy line / prompt,
  undo, cursor to message or line start / end) ranked by `subsequenceScore` over label, key hint and
  keywords; accepting removes the typed token and runs the action (`tui_editor_t.on_action`; undo uses
  `undoPastTransientText`). A standalone `#123` (or `pr #123` / `issue #123`) offers `PR #123` / `Issue #123`
  and inserts `pr://123 ` / `issue://123 `. A token reaching into a chip (the `#1` of `📷 #1`, a paste marker) is the
  chip's label, so neither the suggestions nor the mention palette open for it.
- **The mention palette (`tui/mention.c`, `ui/mentions.c`)**: ports omp's unified `@` / `^` / `#<N>` palette
  (autocomplete/mentions/*, the `omp.mention-picker` painter, mention-chips.ts). `parse` reads the token before the
  caret (`^model[:effort]`, `#N` / `pr #N` / `issue #N`, `@…` with the `@m:` `@chat:` `@git:` (`@git:branch:` …,
  `@git:#N`) `@int:` (Integrations: MCP resources and the `media` eval prelude) `@ssh:` namespaces, quoted and explicit paths, `:line` suffixes, provider-vs-directory and hex-sha
  locks). Every source answers twice, omp's Tier 0 frame and its settled pass; the engine keeps omp's continuity rule
  (a query extending or trimming the last one narrows the last hits of a loading source) and the Intent Arbiter
  (Files first; strong other categories below it, capped; a clear winner takes the list; `@ch` offers the `@chat:` jump
  row; locks list one category). The highlighted row is the Tier 0 frame's first row, kept through the settled list;
  a settled list still loading leaves the Tier 0 frame drawn. The painter draws the scope bar set into a muted rule (two rule cells, the cells, the rule to the edge; Files, Models, Chat,
  Git, MCP, SSH; the active scope bold in its category color on `selectedBg`, labels dropped then cells cut when
  narrow), category heads with counts when mixed, glyph / label / detail / tags / meta / right columns, a scrollbar
  past `autocompleteMaxVisible` rows and the `Thinking:` footer of a model row with a typed `:level` or a stepped
  override. Keys: Tab and Shift+Tab walk the scopes while nothing is typed (Files pins the bare `@`; typing unpins it,
  as in omp), Backspace right after a scope leaves it, Shift+Left/Right step a model row's effort, Up/Down/PgUp/PgDn,
  Enter / Tab / Right at the end accept (directories and namespace rows reopen the palette), Esc closes; caret moves
  close it. Sources: files (`@` dir listing with a 2 s cache, dirty files from the Git snapshot first, the rolling
  fuzzy pool, the fuzzyFind walk of `atmention.c`; OS metadata such as `.DS_Store`, `._*` AppleDouble sidecars, `Thumbs.db` and `desktop.ini` is never offered, `tui_os_junk_name`), models (the session scope with ModelItemRanker's affinity and
  order groups, role chips, `:effort` rows), Chat (this project's sessions, card-form titles, refreshed in the
  background with a 30 s TTL), Git (branches, 80 commits, tags, porcelain counts and diff rows from a background `git`
  snapshot with a 15 s TTL; `gh pr|issue list` into an in-memory index with omp's 2 min TTL and the debounced live
  search, synthetic `PR #N` / `Issue #N` rows), MCP resources of connected servers, SSH hosts (ssh.json + OpenSSH
  aliases). Background passes post a refresh of the open palette. Accepted mention URLs become composer chips (bold in
  their kind's color) and pills in the sent prompt. Inside slash-command arguments the legacy `@` file completion
  (`tui/atmention.c`) answers, as omp's base provider does, except for commands whose arguments are not paths
  (`allowFileArgs: false`: `/prewalk`'s model roles), which get neither `@` nor Tab file completion. Dialog editors (ask-form notes, the ask dialog's Other /
  note prompt, hook editors) complete `@` paths the same way (`tui_ac_at_provider`; an open popup takes Enter, Tab,
  Esc and the arrows first).

## Inline images and display options (`tui/termcaps.c`)

Ports of omp's terminal-capabilities.ts image/hyperlink policy, kitty-graphics.ts, sixel.ts and components/image.ts:

- **Protocol:** Kitty for kitty/ghostty/wezterm/warp/otty/rio/rex/tern/monstar (and `screen`/`ghostty` TERMs on a TTY),
  iTerm2 for iTerm2, none for VS Code/Alacritty; `PI_FORCE_IMAGE_PROTOCOL` overrides; Kitty is dropped inside tmux
  without `allow-passthrough`, under Paseo and Herdr. A DA1 reply with attribute 4 or an XTSMGRAPHICS geometry upgrades
  an unknown terminal to SIXEL (not inside tmux). Cell size comes from CSI 16 t, DEC 2048 in-band resize reports or iTerm2
  `ReportCellSize` (default 9x18); a change re-renders every image. In a local Windows Terminal (`WT_SESSION`, no SSH or
  multiplexer: terminal id `windowsTerminal`) the displayed cell shape is read from WT's settings.json (`tui/wtcell.c`:
  the `WT_PROFILE_ID` profile over `profiles.defaults`, `font.cellWidth` / `font.cellHeight`; native `%LOCALAPPDATA%`, or
  under WSL the Windows account's LocalAppData via the drive mount, the interop PATH or the account named like the Linux
  user) at startup and 250 ms after a resize burst: images lay out in that cell while SIXEL rasters stay in the reported
  10x20 one, and `/debug` terminal state shows `(shown as WxH)`.
- **Image rows (`tui_image_render`):** fit (fitImage: columns round down and the image shrinks to them uniformly) into
  `width-2` columns and `tui.maxInlineImageColumns/Rows` (100 / 20, at most 60%
  of the screen). Kitty transmits each image id once (`a=t`, 4096-byte chunks) through a queue the renderer writes before
  the frame; terminals with Unicode placeholders get a text grid of U+10EEEE cells, others `rows-1` reserved rows and a last
  row `ESC 7 CUU a=p ESC 8`. iTerm2 and SIXEL use the same reserved-row shape. Image rows skip width fitting and are
  written after `CSI 2K` (SIXEL / iTerm2 also erase the rows they paint over). A destructive repaint sends Kitty's
  delete-all and transmits the live images again.
- **SIXEL encoder:** decode with `src/img`, resize (premultiplied when translucent), composite partial alpha over the
  terminal background, median-cut palette (256 colors), Floyd-Steinberg dithering, icy_sixel's band layout, whole 6 px bands.
- **Transcript:** grouped `read` images draw in the assistant block that issued the call (omp setToolResultImages), other
  tools' images below their card; without a protocol the text fallbacks are omp's (`[Image: image/png]`,
  `[Image: [image/png] 48x24]` in generic cards).
- **Request status line:** under a pending reply, a spinner and its provider request's phase (waiting for a response,
  a retry counting down, waiting for the first event, no data with the last ping) once the request is
  `display.requestStatusDelaySeconds` old (default 60); a reply already showing content keeps it hidden until the
  request stalls (retrying, restarting, or silent for that delay). A stream reads as silent after 20 s.
- **Display options:** `tui.hyperlinks` (off/auto/always over the detected OSC 8 support), `tui.tight` (Text, Markdown,
  WidthAwareText and Loader drop a padding column; boxed cards and notices keep theirs), `display.toolActivity` /
  Ctrl+Shift+O cycling detailed → concise → hidden (concise: each tool call is the Agent Hub's recent-activity row,
  `21:59:20 ✓ bash Listing`, with its elapsed time, rows packed without blank lines, Ctrl+O opening the full cards;
  hidden: tool activity views render no rows; the legacy `display.hideToolActivity` migrates on load), `tui.showLinkUrl` (off drops a named link's ` (href)` where OSC 8 links the label), `tui.codeFrame` (code blocks
  between `╌╌ lang ╌╌` hairlines, at most 80 cells), `display.collapseCompacted`, `display.cacheMissMarker`
  (`────────── ⊘ cache miss · 51K tokens` after the turn), `composer.tokenRate` (`coding/tokrate.c`, docked before the band
  title on the working row and idle), `tui.mouse` (`CSI ?1000;1003;1006 h`; hover band and click-to-focus on the subagent HUD).

Where the alternate screen (a page, a resize borrow) shows only a frame's last screenful, an image whose top rows were cut
away keeps its rows reserved instead of drawing over the rows above (omp dropCutImages). Not ported: the inline-image
budget (`tui.maxInlineImages` demotion and purges), re-anchoring/cropping of inline image blocks clipped at the screen top, OSC 11 background detection, image fallback hyperlinks, vim mode, charts, reactions, Mermaid, SVG and LaTeX.

## Motion

`src/tui/motion.c` holds the shared animation knobs (omp `spinner-clock.ts`, `frame-rate.ts`, `motion-effects.ts`). Every
spinner reads `tui_shared_spinner_frame` from the wall clock and repaints on `tui_add_clock_timer`, whose ticks land on the
period's boundaries, so N spinners cost one frame. `ui_apply_motion` resolves `tui.motion`'s preset under `tui.spinnerInterval`
(unset follows the preset) and `display.shimmer`, plus the `tui.maxFps` ceiling; it runs at startup and on every settings
change. Frames a keystroke waits on keep 30 fps under any ceiling. Decorative motion (brand fade, shimmer) stops when the
preset turns effects off. `--spinner-interval`, `--max-fps` and `--motion` are runtime overrides, which outrank
`PI_SPINNER_INTERVAL`, `PI_MAX_FPS` and `PI_MOTION`; those outrank every settings file (`env_layer` in `src/config/settings.c`).

## Markdown colors and the keyword glow

With `tui.colorfulMarkdown` on (the default) `src/tui/markdown.c` paints headings by level (magenta, yellow, blue), strong and
emphasis (magenta), inline code (green) and table headers (yellow) from the theme's `terminal.ansi` palette
(`tui_ansi_fg_seq`; a theme without one falls back to the terminal's own palette). A forced run color (thinking blocks, the user
bubble) stays over a role's color; `proseFg` (`assistantMessageText`) yields to it. `src/ui/keywordglow.c` paints standalone
magic keywords with their HSL gradient in sent bubbles and, rotating while the prompt is focused, in the composer.

## Rich markdown blocks

`src/tui/markdown.c` draws omp's rich blocks (omp `text/markdown/directives.ts`, `render.ts`): `:::name Title` …
`:::` directives (closers pair with the innermost opener of as many colons, else of fewer; colon lines inside fenced
code are code; an unclosed block runs to the end of its container; a vocabulary opener ends a paragraph, a quote's lazy
lines or a list), GitHub `> [!KIND] Title` alerts and HTML `<details><summary>…` folds. Callouts (`note`/`info`,
`tip`/`hint`, `important`, `warning`/`warn`, `caution`/`danger`/`error`, `insight`) draw a toned `┃` bar, the kind's
`md.*` icon and the title (or label) in bold; folds (`details`/`fold`) stay open under `▾ Summary`; `tabs` flatten into
chip-labelled panels (`Tab N` untitled); `columns` sit side by side when every column gets 30 cells, else stack;
`cards`/`grid` draw rounded boxes at the group's natural width, two per row when each gets 30 cells; `steps`/`timeline`
number status-marked items (`✓`, `✗`, `○`, task boxes) with a connector; `stats`/`metrics` draw tiles
(`before → after (±N%) label`); `tree` draws `├──`/`└──` nodes, directories bold in the accent color. Consecutive
`tab`/`column`/`card` blocks form an implicit group. Inline: `[INFERENCE]` is a warning pill, a code span holding a
`path:line[:col|-end][,line…]` location (or such a location in prose after a word boundary) is a file chip with the
file's language icon (else `icon.file`) glued by a no-break space, and a code span holding a 7–40 digit lowercase commit
hash with a letter and a digit is a commit chip in the link color; inside a link label both stay plain. `diff`/`patch`
fences draw header, hunk, added, removed and note lines in their tones and name the changed file on the opening fence
(each later file's section gets a hairline of its own with `tui.codeFrame`). H3–H6 headings draw no `#` marks: H3 bold
italic, H4 italic, H5 faint bold, H6 faint italic. Copy targets (`/copy`) walk into rich blocks. Not ported: file chips
are not hyperlinked (omc has no Markdown link-target resolver), and the streaming settled-prefix rules omp added for
blocks (omc re-renders the whole reply).

## Prompt cache

`cachewarm_status` (`src/coding/cachewarm.c`) says what the next request finds in the prompt cache: the confirmed entry of the
last response while the transcript still extends it, else what the branch's newest cached reply left. The `cache` status-line
segment and `/session`'s Prompt Cache rows read it. The armed entry's lifetime counts from when the request is prepared.

The idle recap is journaled in `<agent>/session-recaps.jsonl` (omp uses history.db), and a transcript replay re-shows the newest one
while the conversation has not moved since.

