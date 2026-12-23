#!/usr/bin/env bash
# Host-side lease on the CI bench controller (.154), shared by every workflow
# job that drives it over USB or OTA, and by anyone working on the bench by
# hand from the runner host.
#
#   bench_lease.sh take [WAIT_S]   wait up to WAIT_S (default 1800) for the
#                                  lease, then hold it in a background process
#                                  until `release` or the job ends (the runner
#                                  kills a job's leftover processes)
#                                  and print `token=<T>` (also to
#                                  $GITHUB_OUTPUT as the step output `token`)
#   bench_lease.sh release TOKEN   drop the lease taken with TOKEN, and only
#                                  that one: a release whose token is not the
#                                  current owner's (the take failed, timed out
#                                  or another job holds the lease) stops this
#                                  acquisition's own waiting process and
#                                  leaves the lock alone
#
# Why not a shared `concurrency` group: GitHub keeps at most one *pending*
# run per group and cancels the older pending one when a newer run joins, so
# putting the PR/merge-queue/push device runs and workflow_dispatch jobs in
# one group would silently cancel queued merge-queue and push runs. The lease
# makes jobs wait instead, and is visible to people on the host. It is a
# flock on this host only: every runner and person driving the bench must be
# on the same host (ghr-mi); it does not lock across hosts.
set -euo pipefail
LOCK=${ARCTIC_BENCH_LOCK:-/var/tmp/arctic-bench.lock}
STATE="${RUNNER_TEMP:-/tmp}"
pidfile() { echo "$STATE/arctic-bench-lease.$1.pid"; }

case "${1:-}" in
  take)
    WAIT=${2:-1800}
    TOKEN="$(date +%s%N)-$$"
    # Publish the token before anything can hold the lock, so a later
    # `release` step can name this acquisition even if the take fails.
    if [ -n "${GITHUB_OUTPUT:-}" ]; then echo "token=$TOKEN" >> "$GITHUB_OUTPUT"; fi
    echo "token=$TOKEN"
    touch "$LOCK" 2>/dev/null || true
    # The holder waits for the lock, names itself in the owner file, then
    # sleeps holding it (exec keeps the locked fd in the sleeping process).
    flock -w "$WAIT" -E 75 "$LOCK" -c \
      "echo \"$TOKEN ${GITHUB_WORKFLOW:-manual} run ${GITHUB_RUN_ID:-none} \$(date -u +%FT%TZ)\" > \"$LOCK.owner\"; exec sleep 21600" \
      </dev/null >/dev/null 2>&1 &
    # (stdio detached so the workflow step does not wait on the holder)
    HOLDER=$!
    echo "$HOLDER" > "$(pidfile "$TOKEN")"
    while :; do
      if grep -q "^$TOKEN " "$LOCK.owner" 2>/dev/null; then
        echo "Bench lease taken: $(cut -d' ' -f2- "$LOCK.owner")"
        exit 0
      fi
      if ! kill -0 "$HOLDER" 2>/dev/null; then
        rc=0; wait "$HOLDER" || rc=$?
        rm -f "$(pidfile "$TOKEN")"
        echo "::error::Could not take the bench lease ($LOCK) within ${WAIT}s (rc $rc). Held by: $(cut -d' ' -f2- "$LOCK.owner" 2>/dev/null || echo unknown)"
        exit 1
      fi
      sleep 1
    done
    ;;
  release)
    TOKEN=${2:-}
    if [ -z "$TOKEN" ]; then
      echo "::warning::bench_lease.sh release without a token: nothing released (usage: release TOKEN)"
      exit 0
    fi
    case "$TOKEN" in *[!0-9-]*) echo "::error::bad lease token" >&2; exit 2 ;; esac
    PF=$(pidfile "$TOKEN")
    OWNED=0
    if grep -q "^$TOKEN " "$LOCK.owner" 2>/dev/null; then OWNED=1; fi
    if [ -f "$PF" ]; then
      HOLDER=$(cat "$PF")
      # Only this acquisition's own holder: it either holds the lock (OWNED)
      # or is still waiting for it, and stopping a waiter frees nothing.
      pkill -P "$HOLDER" 2>/dev/null || true
      kill "$HOLDER" 2>/dev/null || true
      rm -f "$PF"
    fi
    if [ "$OWNED" = 1 ]; then
      echo "Bench lease released"
    else
      echo "Bench lease not held by this acquisition; nothing released. Owner: $(cut -d' ' -f2- "$LOCK.owner" 2>/dev/null || echo none)"
    fi
    ;;
  *)
    echo "usage: $0 take [WAIT_S] | release TOKEN" >&2; exit 2 ;;
esac