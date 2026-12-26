#!/bin/sh
# a second model behind a second role: the review then offers which one executes the plan
sed -n '/- id: mock-1/,$p' "$1/models.yml" | sed 's/mock-1/mock-2/; s/Mock One/Mock Two/' >"$1/two" && cat "$1/two" >>"$1/models.yml" && rm "$1/two"
sed -i 's|^  default: mock/mock-1|&\n  smol: mock/mock-2|' "$1/config.yml"
