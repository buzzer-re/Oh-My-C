#!/bin/sh
# models.setup.sh <agent dir> <work dir>: a small catalog of its own for the scripts of the model screens (<script>.setup.sh runs
# it), beside the mock provider
cat >> "$1/models.yml" <<'YML'
  alpha-lab:
    baseUrl: http://127.0.0.1:9/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: alpha-large-2
        name: Alpha Large 2
        reasoning: true
        input: [text, image]
        contextWindow: 200000
        maxTokens: 32000
        cost: {input: 3, output: 15, cacheRead: 0.3, cacheWrite: 3.75}
      - id: alpha-small-2
        name: Alpha Small 2
        contextWindow: 128000
        maxTokens: 8192
        cost: {input: 0.25, output: 1.25, cacheRead: 0, cacheWrite: 0}
  beta:
    baseUrl: http://127.0.0.1:9/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: beta-chat
        name: Beta Chat
        contextWindow: 32000
        maxTokens: 4096
        cost: {input: 120, output: 12.5, cacheRead: 0, cacheWrite: 0}
YML
