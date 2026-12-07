#include "core/core.h"
#include "core/json.h"
#include "tui/theme.h"
#include "tui/symbols.h"
#include "ui/tools/tc.h"
#include <stdio.h>
static const char *TOOLS[] = {"read","write","edit","grep","glob","find","ast_grep","ast_edit","todo","web_search","ask","goal","debug","task","eval","wait","lsp","bash","think","resolve","job","irc","checkpoint","rewind","yield","report_finding","inspect_image","generate_image","fetch","browser","github","notebook","propose","exit_plan_mode","calc","render_mermaid","search_tool_bm25","recall","retain","memory_edit","vibe_wait","vibe_list","todo_write","report_issue","learn","exa_search","puppeteer","python","ssh","await","cancel_job","poll_jobs"};
static const char *VALS[] = {"\"str\"","123","true","null","[1,2]","[\"a\",{}]","{\"x\":1}","[]","{}","\"[\\\"a\\\"]\""};
static const char *KEYS[] = {"path","paths","edits","pattern","pat","ops","op","grep_keywords","keywords","query","questions","question","options","todos","ops","tasks","agent","code","cells","command","action","symbol","file","files","url","content","old_text","new_text","replace","lang","timeout","jobs","ids","sessions","new_name","id","name","items","assignment","context","glob","line","range","entries","input"};
int main(void) {
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    const char *results[] = {NULL, "{\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"details\":{}}", "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}],\"details\":{\"matchCount\":\"q\",\"files\":\"z\",\"results\":5}}"};
    for (size_t t = 0; t < ARRAY_LEN(TOOLS); t++)
      for (size_t k = 0; k < ARRAY_LEN(KEYS); k++)
        for (size_t v = 0; v < ARRAY_LEN(VALS); v++)
          for (size_t r = 0; r < ARRAY_LEN(results); r++)
            for (int ex = 0; ex < 2; ex++) {
            char *as = xasprintf("{\"%s\":%s}", KEYS[k], VALS[v]);
            fprintf(stderr, "%s %s r%zu e%d\n", TOOLS[t], as, r, ex);
            json_t *a = json_parse_str(as);
            json_t *res = results[r] ? json_parse_str(results[r]) : NULL;
            tc_call_t c = {.name = TOOLS[t], .args = a, .spinner = -1, .elapsed_ms = -1, .cwd = "/work", .term_rows = 50, .expanded = ex};
            if (res) { c.content = json_get_arr(res, "content"); c.details = json_get_obj(res, "details"); c.has_result = true; }
            strvec_t out = {0};
            tc_render(&c, 80, &out);
            strvec_free(&out);
            json_free(a); json_free(res); free(as);
          }
    puts("done");
    return 0;
}
