#!/usr/bin/env bash
# Foreground supervisor: keeps the game + TLS front alive.
#   ./supervise.sh domain        -> https://<WORLD_DOMAIN> behind the TLS front
#   ./supervise.sh lhr|serveo    -> fallback quick tunnel
# Started by a Windows Scheduled Task so the WSL session (and these processes)
# stay alive after the SSH session closes.
set -u
export LANG=C.UTF-8
export PATH="$HOME/.nvm/versions/node/v22.23.5/bin:$PATH"
cd "$HOME/florrio-world" || exit 1
PROVIDER="${1:-domain}"
export APP_DIR="$HOME/florrio-world"

log() { echo "[supervise $(date -Is)] $*"; }

start_once() {
  if [ "$PROVIDER" = "ip" ]; then
    ./enable_ip.sh
  elif [ "$PROVIDER" = "domain" ]; then
    DOMAIN=$(grep '^DOMAIN=' "$HOME/florrio-tls/duckdns.env" 2>/dev/null | cut -d= -f2)
    if [ -z "${DOMAIN:-}" ]; then log "no DOMAIN in duckdns.env, cannot start"; return 1; fi
    WORLD_DOMAIN="$DOMAIN" TLS_PORT=8443 ./run-public.sh domain
  else
    ./run-public.sh tunnel "$PROVIDER"
  fi
}

healthy() {
  pgrep -f 'tools/client/serve.mjs' >/dev/null 2>&1 || return 1
  pgrep -f 'florrio-tls/tlsfront.mjs' >/dev/null 2>&1 || return 1
  curl -fsS --max-time 4 http://127.0.0.1:8490/world/health >/dev/null 2>&1 || return 1
  return 0
}

renew_cert() {
  DOMAIN=$(grep '^DOMAIN=' "$HOME/florrio-tls/duckdns.env" 2>/dev/null | cut -d= -f2)
  [ -z "${DOMAIN:-}" ] && return 0
  ( cd "$HOME/florrio-tls" && node cert.mjs "$DOMAIN" --dns >>"$HOME/florrio-world/logs/cert.log" 2>&1 ) || true
}

log "start provider=$PROVIDER"
start_once || log "initial start failed"

last_renew=$(date +%s)
while true; do
  sleep 30
  if ! healthy; then
    log "unhealthy, restarting"
    start_once || log "restart failed"
  fi
  now=$(date +%s)
  if [ $((now - last_renew)) -ge 21600 ]; then
    log "certificate check"
    renew_cert
    last_renew=$now
  fi
done
