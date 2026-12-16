/* tool_input_loop.h - line-cycle detector for streamed tool-call input (port of omp utils/tool-input-loop.ts).
 *
 * Constrained decoding can trap a model in a grammar state where every way to finish is masked but plain rows stay
 * legal; it then cycles through the same few rows until its output budget runs out. The deltas count as stream
 * progress, so idle watchdogs never fire; the Codex stream feeds each delta here and cuts the call off once a block of
 * at most 8 lines repeats back to back at least 16 times over 1024 lines or 64 KiB. */
#ifndef OMC_AI_TOOL_INPUT_LOOP_H
#define OMC_AI_TOOL_INPUT_LOOP_H

#include "core/core.h"

#define TOOL_LOOP_MAX_PERIOD 8

typedef struct {
    char sep[3];    /* "\n" for raw custom-tool input, the JSON escape "\\n" for function-call argument JSON */
    size_t sep_len;
    sb_t pending;   /* the unfinished last line */
    char *recent[TOOL_LOOP_MAX_PERIOD]; /* the last complete lines, newest last */
    size_t nrecent;
    int64_t run_lines[TOOL_LOOP_MAX_PERIOD], run_chars[TOOL_LOOP_MAX_PERIOD];
} tool_loop_t;

typedef struct {
    int period, repeats, lines;
} tool_loop_hit_t;

void tool_loop_init(tool_loop_t *d, const char *sep);
void tool_loop_free(tool_loop_t *d);
/* feed a delta; true (with *hit) the first time the input's tail repeats past the limit */
bool tool_loop_push(tool_loop_t *d, const char *delta, size_t n, tool_loop_hit_t *hit);

#endif
