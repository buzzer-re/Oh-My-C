#!/bin/sh
# requests that cost something: the sheet then has a cost
sed -i "s/^        contextWindow: 100000$/&\n        cost: {input: 1000, output: 2000, cacheRead: 100, cacheWrite: 1000}/" "$1/models.yml"
