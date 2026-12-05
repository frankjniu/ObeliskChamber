#!/usr/bin/env bash
# Runs a hook script in this folder with whichever Python works on this machine (python3, python, or the Windows py
# launcher). The Microsoft Store "python3" stub exits non-zero, so each candidate is tried first. No Python: the hook
# allows the call (exit 0) and says so on stderr, so a missing interpreter never blocks work.
dir="$(cd "$(dirname "$0")" && pwd)"
for py in python3 python "py -3"; do
  if $py -c "" >/dev/null 2>&1; then exec $py "$dir/$1"; fi
done
echo "hook $1: no Python found, check skipped" >&2
exit 0
