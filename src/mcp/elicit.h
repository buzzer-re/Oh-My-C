/* elicit.h - MCP form-mode elicitation (omp mcp/protocol.ts MCPElicitRequest, client.ts elicitRequestOf,
 * mcp/elicitation.ts): the decoded request, the HTML form it is shown as, and the submitted data typed back to its
 * schema and checked against it. */
#ifndef OMC_MCP_ELICIT_H
#define OMC_MCP_ELICIT_H

#include "core/core.h"
#include "core/json.h"

/* elicitRequestOf: the params of an `elicitation/create` ask decoded to form mode, every key form mode does not
 * define dropped (owned). NULL with *err (owned) when the ask is URL mode, lacks a message, has a field form mode does
 * not allow, requires a field it does not define, or repeats a `oneOf` choice. */
json_t *mcp_elicit_decode(const char *server, const char *method, const json_t *params, char **err);
/* elicitationFormHtml: who asks, the message drawn as Markdown, `problem` (NULL: none) and one control per property,
 * showing `draft` (the last submitted data; NULL: the schema's defaults) (owned) */
char *mcp_elicit_form_html(const char *server, const json_t *req, const json_t *draft, const char *problem);
/* elicitationContent: the submitted form data typed as each property declares; empty fields left out, except a
 * required list's empty selection (owned) */
json_t *mcp_elicit_content(const json_t *req, const json_t *data);
/* the schema check of `content`: "<title>: <problem>" of the first property that breaks it (owned), NULL when none */
char *mcp_elicit_problem(const json_t *req, const json_t *content);
/* inlineMarkdown: a server message's inline Markdown as the form dialect's markup (owned) */
char *mcp_elicit_markdown(const char *md);

#endif
