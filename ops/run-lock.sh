#!/usr/bin/env bash
# Makes sure only one scheduled run works on this repository at a time.
#
#   ops/run-lock.sh take      exit 0: you hold the lock; exit 1: another run holds it
#   ops/run-lock.sh refresh   renews your lock; run it after every push.
#                             exit 1: another run has taken it over, so stop at once
#   ops/run-lock.sh release   marks the lock free (only if you still hold it)
#   ops/run-lock.sh status    shows whether it is held and when it was last renewed
#
# The lock is the branch claude/run-lock: a chain of empty commits whose newest
# commit says "held ..." or "free ...". Taking, renewing and releasing push a new
# commit on top. A push only succeeds if nobody else pushed first, so two runs can
# never both win. Nothing is force-pushed or deleted. Runs have no time limit; a
# lock not renewed for MAX_AGE seconds (default 2 hours) belongs to a run that
# stopped, and the next run takes it over.
# Copy this script to /tmp before using it, so it works from any branch.
#
# RUN_LOCK_NAME=<name> selects a separate lock, on the branch claude/run-lock-<name>
# (the explorer uses RUN_LOCK_NAME=explore). Without it: claude/run-lock, the main lock.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
name=${RUN_LOCK_NAME:-}
[[ $name =~ ^[a-z0-9-]*$ ]] || { echo "RUN_LOCK_NAME may only hold a-z, 0-9 and -"; exit 2; }
branch=claude/run-lock${name:+-$name}
ref=refs/heads/$branch
mine=.git/run-lock-mine${name:+-$name}
max_age=${MAX_AGE:-7200}
empty_tree=4b825dc642cb6eb9a060e54bf8d69288fbee4904

commit() {  # commit <message> [parent]
  local parent=()
  [[ -n ${2:-} ]] && parent=(-p "$2")
  git -c user.name=run-lock -c user.email=run-lock@users.noreply.github.com \
    commit-tree "$empty_tree" "${parent[@]}" \
    -m "$1 $(date -u +%FT%TZ) $(head -c 8 /dev/urandom | od -An -tx1 | tr -d ' \n')"
}

fetch_tip() {  # prints the newest lock commit, or nothing if the lock was never used
  local tip
  tip=$(git ls-remote origin "$ref" | cut -f1)
  [[ -z $tip ]] && return 0
  git fetch -q origin "$ref"
  git rev-parse FETCH_HEAD
}

case "${1:-}" in
  take)
    tip=$(fetch_tip)
    if [[ -n $tip ]]; then
      state=$(git log -1 --format=%s "$tip" | cut -d' ' -f1)
      age=$(( $(date +%s) - $(git log -1 --format=%ct "$tip") ))
      if [[ $state == held ]] && (( age <= max_age )); then
        echo "Another run holds the lock (last renewed $((age / 60)) minutes ago). End now without changes."
        exit 1
      fi
    fi
    new=$(commit held "$tip")
    if git push -q origin "$new:$ref" 2>/dev/null; then
      echo "$new" > "$mine"
      [[ ${state:-} == held ]] && echo "Lock taken over from a run that stopped $((age / 60)) minutes ago." \
                               || echo "Lock taken."
      exit 0
    fi
    echo "Another run took the lock just now. End now without changes."
    exit 1 ;;
  refresh)
    taken_over="Another run has taken over the lock. Stop this run now and push nothing more."
    [[ -f $mine ]] || { echo "You do not hold the lock. Stop this run now."; exit 1; }
    held=$(cat "$mine")
    tip=$(fetch_tip)
    [[ $tip == "$held" ]] || { rm -f "$mine"; echo "$taken_over"; exit 1; }
    new=$(commit held "$held")
    if git push -q origin "$new:$ref" 2>/dev/null; then
      echo "$new" > "$mine"; echo "Lock renewed."; exit 0
    fi
    tip=$(fetch_tip)
    [[ $tip == "$held" ]] || { rm -f "$mine"; echo "$taken_over"; exit 1; }
    echo "Could not renew the lock (push failed). Carry on and renew after the next push."
    exit 0 ;;
  release)
    [[ -f $mine ]] || { echo "You do not hold the lock."; exit 0; }
    held=$(cat "$mine")
    rm -f "$mine"
    tip=$(fetch_tip)
    if [[ $tip != "$held" ]]; then
      echo "Lock was taken over by another run; left it alone."; exit 0
    fi
    git push -q origin "$(commit free "$held"):$ref" 2>/dev/null \
      && echo "Lock released." || echo "Lock changed meanwhile; left it alone." ;;
  status)
    tip=$(fetch_tip)
    [[ -z $tip ]] && { echo "Lock never used."; exit 0; }
    age=$(( $(date +%s) - $(git log -1 --format=%ct "$tip") ))
    state=$(git log -1 --format=%s "$tip" | cut -d' ' -f1)
    [[ $state == held ]] && echo "held, last renewed $((age / 60)) minutes ago" \
                         || echo "free since $((age / 60)) minutes" ;;
  *) echo "Usage: $0 take|refresh|release|status"; exit 2 ;;
esac
