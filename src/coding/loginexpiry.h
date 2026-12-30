/* loginexpiry.h - the daily warning before an OAuth login with a fixed lifetime ends (omp session/login-expiry.ts): catalog
 * `grantTtlMs`, today Claude's 30-day grants. */
#ifndef OMC_LOGINEXPIRY_H
#define OMC_LOGINEXPIRY_H

#include "core/core.h"
#include "core/json.h"

/* loginDeadline: epoch ms from which the stored login `cred` of a provider with this grant lifetime stops working, 0 when no
 * date is known */
int64_t login_deadline(const json_t *cred, int64_t grant_ttl_ms);
/* claimLoginExpiryNotices: one warning per login in each of its last three days, claimed in the agent directory so parallel
 * sessions and restarts do not repeat it. Owned strings. */
strvec_t login_expiry_notices(int64_t now);

#endif
