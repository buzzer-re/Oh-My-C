/* qaredact.h - redaction of auto-QA report text before it is recorded (omp report-tool-issue.ts normalizeGrievance) */
#ifndef OMC_QAREDACT_H
#define OMC_QAREDACT_H

#include "core/core.h"

/* redactIdentifiers then redactUserIdentity: `local://` names, credential shapes, URL credentials, emails, UUIDs,
 * non-loopback IP and MAC addresses and long opaque IDs, then the home directory and login name (owned) */
char *autoqa_redact(const char *text);

#endif
