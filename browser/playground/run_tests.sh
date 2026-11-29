#!/usr/bin/env bash
set -euo pipefail

playground_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$playground_dir"

if ! command -v node >/dev/null 2>&1; then
  printf 'node is required to run the playground tests\n' >&2
  exit 1
fi

printf 'Running Kovar playground tests with Node %s\n' "$(node --version)"
node --test tests/*.test.mjs
