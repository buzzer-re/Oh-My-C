/* cardtext.h - model-written and tool text on one line of a card or receipt (port of the card part of omp utils/render-utils.ts and
 * stripInlineMarkdown of plan-mode/plan-toc.ts). Everything returned is owned. */
#ifndef OMC_UI_CARDTEXT_H
#define OMC_UI_CARDTEXT_H

#include "core/json.h"

/* TRUNCATE_LENGTHS */
enum { CARD_SHORT = 40, CARD_TITLE = 60, CARD_CONTENT = 80, CARD_LINE = 110 };

char *card_flat(const char *s, int width);  /* previewLine: whitespace runs as one space, cut to `width` cells */
char *card_line(const char *s, int width);  /* cardLine: sanitised, home paths shortened, then card_flat() */
/* The first line that says something, as plain text: fences and rules are skipped, quote, heading and list markers dropped, inline
 * markup stripped. "" when no line has text. */
char *card_plain_line(const char *text);        /* plainLine(text.split("\n")) */
char *card_plain_lines(const json_t *lines);    /* plainLine of an array of strings */
char *card_report_line(const char *text);       /* reportLine: the same, a heading only when nothing else speaks */
/* shortenToolArgumentPaths: home paths in the arguments that hold paths or commands; `key` names the argument (NULL: any) */
char *card_tool_args(const char *text, const char *key);
/* stripInlineMarkdown; `keep_intraword`: underscores inside a word are no emphasis */
char *card_strip_markdown(const char *text, bool keep_intraword);

#endif
