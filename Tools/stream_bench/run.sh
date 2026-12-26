#!/usr/bin/env bash
# run.sh: starts the bench, see README.md. "./run.sh list" shows what it can run.
export LC_ALL=C.UTF-8 PYTHONDONTWRITEBYTECODE=1
exec python3 "$(dirname "$(readlink -f "$0")")/bench.py" "$@"
