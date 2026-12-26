#!/bin/sh
# an instruction file and a skill: parts of the system prompt with categories of their own
printf '# House rules\n\nKeep it short.\n\nNever push.\n' > "$2/AGENTS.md"
mkdir -p "$1/skills/greet" && printf -- '---\nname: greet\ndescription: Says hello in the right tone\n---\nHello.\n' > "$1/skills/greet/SKILL.md"
