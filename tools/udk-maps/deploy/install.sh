#!/usr/bin/env bash
# Starts the map worker of an unpacked release, builds a small test map with it and
# goes back to the previous release if that fails. Run on the server by deploy.yml:
#   ~/map-builder/releases/<name>/udk-maps/deploy/install.sh
# Expects ~/map-builder/{config.json,originals,jobs}; see docs/custom-maps.md.
# Old releases are kept; they are small and can be removed by hand.
set -euo pipefail

TOOLS=$(readlink -f "$(dirname "$0")/..")
NEW=$(dirname "$TOOLS")
BASE=$(dirname "$(dirname "$NEW")")
OLD=$(readlink -f "$BASE/current" 2>/dev/null || true)
NAME=ga-map-worker

start() {
  # A job that is running starts again by itself under the new worker.
  docker stop -t 30 "$NAME" >/dev/null 2>&1 || true
  docker rm "$NAME" >/dev/null 2>&1 || true
  rm -f "$BASE/jobs/outbox/worker.json"
  # Core 0 is the website's; matches run on the others. The folder has the same path
  # inside, because the worker hands its paths on to the containers it starts.
  docker run -d --name "$NAME" --restart unless-stopped --init --network none --read-only --tmpfs /tmp \
    --cpuset-cpus 0 --memory 1g --log-opt max-size=5m --log-opt max-file=2 \
    --user "$(id -u):$(id -g)" --group-add "$(stat -c %g /var/run/docker.sock)" \
    -e HOME=/tmp -e PYTHONDONTWRITEBYTECODE=1 \
    -v /usr/bin/docker:/usr/bin/docker:ro -v /var/run/docker.sock:/var/run/docker.sock \
    -v "$BASE:$BASE" python:3.11-slim \
    python3 "$1/udk-maps/map_worker.py" run "$BASE/config.json" >/dev/null || return 1
  for _ in $(seq 1 30); do
    [ -f "$BASE/jobs/outbox/worker.json" ] && return 0
    sleep 1
  done
  docker logs --tail 30 "$NAME" >&2 || true
  return 1
}

# Longer than the worker's own max_wait_s, which it may spend waiting for matches to end.
check() {
  timeout 1500 docker exec "$NAME" python3 "$TOOLS/map_worker.py" submit "$BASE/config.json" \
    build push_Ravine_P CM_Deploy_Test "$TOOLS/deploy/selftest.txt"
}

echo "Starting the map worker from $NEW"
if ! start "$NEW" || ! check; then
  echo "::error::The new map builder failed its test build."
  if [ -n "$OLD" ] && [ -d "$OLD/udk-maps" ] && [ "$OLD" != "$NEW" ]; then
    echo "Going back to $OLD"
    start "$OLD"
  else
    docker stop -t 30 "$NAME" >/dev/null 2>&1 || true
    docker rm "$NAME" >/dev/null 2>&1 || true
  fi
  exit 1
fi
ln -sfn "$NEW" "$BASE/current"
echo "Map builder is live: $(basename "$NEW")"
