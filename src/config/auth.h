/* auth.h - credential storage (auth.json) + generic OAuth (PKCE code flow / refresh) from catalog descriptors. */
#ifndef OMC_AUTH_H
#define OMC_AUTH_H

#include "core/core.h"
#include "core/json.h"

/* the row left where a runtime-descriptor login (MCP OAuth) was refused on refresh: {type, refusedAt}. It holds no
 * credential (auth_has_credentials, auth_list skip it) and stays until a new login or a logout replaces it. */
#define AUTH_REFUSED_TYPE "refused"

void auth_init(void);
void auth_reload(void); /* re-read auth.json (another process may have changed it) */
void auth_set_runtime_key(const char *provider, const char *key); /* --api-key override */
/* Resolve a usable key/token for provider (refreshing OAuth if needed). Owned or NULL. */
char *auth_get_api_key(const char *provider);
bool auth_has_credentials(const char *provider);
/* a credential a request could use now (getApiKey resolves): a stored OAuth token that stays expired after its
 * refresh does not count; refreshes it when about to expire, so it may block on the network */
bool auth_has_usable_credential(const char *provider);
/* the stored auth.json entry for provider (owned clone) or NULL; auth_get_credential refreshes an OAuth token
 * that is about to expire first (like auth_get_api_key) */
json_t *auth_get_credential(const char *provider);
json_t *auth_get_credential_raw(const char *provider);
bool auth_has_runtime_key(const char *provider); /* --api-key override set */
int auth_set_api_key(const char *provider, const char *key);
int auth_logout(const char *provider);
json_t *auth_list(void); /* owned: [{provider, type, expires?}] */
/* the provider's entry in an auth_list() (borrowed), NULL when none is stored */
const json_t *auth_list_entry(const json_t *list, const char *provider);
/* who is signed in to provider (its account, or a digest of its API key; owned), NULL without a stored credential: a token
 * refresh keeps it, a sign-in with another account changes it */
char *auth_login_identity(const char *provider);
/* resolveProviderAuthMode: "oauth", "api key", "env api key", "runtime/fallback" or "unknown" (static) */
const char *auth_mode_name(const char *provider, const json_t *stored);
/* KeyCascade.describe: where the provider's credential comes from (owned), NULL when none is configured */
char *auth_source_description(const char *provider, const json_t *stored);

/* interactive OAuth login; io callbacks let the caller print/prompt. Returns 0 on success, sets *err. */
typedef struct {
    void (*print)(void *ud, const char *msg);
    char *(*prompt)(void *ud, const char *question); /* owned answer or NULL */
    void *ud;
} auth_io_t;
int auth_login(const char *provider, const auth_io_t *io, char **err);
/* OAuth code+PKCE login from a runtime descriptor (same shape as catalog auth descriptors); the
 * credential is stored under `key` together with the descriptor so it can refresh itself. */
int auth_login_descriptor(const char *key, const json_t *descriptor, const auth_io_t *io, char **err);

/* A question the flow asks (OAuthPrompt): message, optional placeholder ("e.g., ..."), empty answers allowed,
 * masked entry. */
typedef struct {
    const char *message;
    const char *placeholder;
    bool allow_empty;
    bool secret;
    /* the yes/no acceptance of a provider's login-warning, asked before any auth URL: hosts that refuse pre-auth input
     * (RPC) still surface it (omp 39f9483f66) */
    bool risk_acknowledgement;
} auth_prompt_t;

/* TUI-friendly variant: never reads stdin unless read_stdin; reports the authorize / verification URL through
 * on_auth (launch_url: optional local /launch shortcut; instructions: e.g. "Enter code: ABCD-1234" for device
 * flows), polls poll_code (owned pasted code / redirect URL, or NULL), asks questions through prompt (blocks
 * the worker; owned answer, NULL = cancelled) and stops when *abort != 0.
 * Runs on the calling (worker) thread; callbacks are invoked on it. */
typedef struct {
    void (*on_auth)(void *ud, const char *url, const char *launch_url, const char *instructions);
    void (*on_progress)(void *ud, const char *msg);
    char *(*poll_code)(void *ud);
    void (*bad_code)(void *ud); /* what poll_code gave carries no code: another may come (optional) */
    char *(*prompt)(void *ud, const auth_prompt_t *p);
    volatile int *abort;
    bool read_stdin;
    void *ud;
    const auth_io_t *legacy_io; /* internal: auth_login's console io */
} auth_login_hooks_t;
/* Runs provider's login (oauth-code, device-code, api-key or custom hook) and stores the result under the
 * provider's storeAs id. Returns 0 on success (an empty optional api key stores nothing), -1 and *err. */
int auth_login_hooked(const char *provider, const auth_login_hooks_t *hooks, char **err);
/* auth_login_descriptor through TUI hooks */
int auth_login_descriptor_hooked(const char *key, const json_t *descriptor, const auth_login_hooks_t *hooks, char **err);
json_t *auth_oauth_providers(void); /* borrowed array of catalog auth descriptors (login providers have `login`) */
/* a login choice: the descriptor has a `login` and the auth rules do not pause the provider (builtInOAuthProviders) */
bool auth_login_listed(const json_t *descriptor);
/* the provider's login-list name (getOAuthProviders): one with a `login-warning` rule reads "<name> (at your own
 * risk)". Owned */
char *auth_login_name(const json_t *descriptor);
/* provider id a login stores its credential under (descriptor `storeAs`, e.g. openai-codex-device -> openai-codex) */
const char *auth_store_id(const char *provider);
/* loginFollowUps: the lines a successful login prints under its success line, [{tone: "warning"|"dim", text}] (owned);
 * `login_command` is how the caller's surface signs in again (`omc login <id>`, `/login <id>`) */
json_t *auth_login_follow_ups(const char *provider, const char *login_command);

#endif
