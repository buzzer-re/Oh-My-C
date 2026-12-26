#!/bin/sh
# two agents of the user's, beside the small model catalog
mkdir -p "$1/agents"
cat > "$1/agents/doc-writer.md" <<'MD'
---
name: doc-writer
description: Writes reference pages
model: alpha-lab/alpha-large-2:high
prewalk: true
advisor: beta/beta-chat
---

You write **reference pages**.

- Keep them short.
MD
cat > "$1/agents/triage.md" <<'MD'
---
name: triage
description: Sorts new reports
---

Sort each report.
MD
exec sh "$(dirname "$0")/models.setup.sh" "$@"
