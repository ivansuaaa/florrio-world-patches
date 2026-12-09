#!/usr/bin/env bash
# Start florrio-world behind an HTTPS tunnel (WSL/Linux).
#   ./run-public.sh tunnel | local | stop
# Public URL lands in public-url.txt
set -uo pipefail

APP_DIR="${APP_DIR:-$HOME/florrio-world}"
PORT="${PORT:-8490}"
URL_FILE="$APP_DIR/public-url.txt"
LOG="$APP_DIR/logs"
mkdir -p "$LOG" "$HOME/bin"
cd "$APP_DIR" || { echo "missing $APP_DIR"; exit 1; }

# --- locate node (nvm installs are not on PATH for non-interactive shells) ---
if ! command -v node >/dev/null 2>&1; then
  if [ -s "$HOME/.nvm/nvm.sh" ]; then
    # shellcheck disable=SC1091
    . "$HOME/.nvm/nvm.sh" >/dev/null 2>&1
  fi
fi
if ! command -v node >/dev/null 2>&1; then
  CAND=$(ls -d "$HOME"/.nvm/versions/node/*/bin 2>/dev/null | sort -V | tail -n1)
  [ -n "${CAND:-}" ] && export PATH="$CAND:$PATH"
fi
command -v node >/dev/null 2>&1 || { echo "node not found"; exit 1; }

# --- locate cloudflared ---
CF=""
for c in "$HOME/bin/cloudflared" "$(command -v cloudflared 2>/dev/null)"; do
  [ -n "$c" ] && [ -x "$c" ] && CF="$c" && break
done

stop_all() {
  pkill -f 'tools/client/serve.mjs' 2>/dev/null
  pkill -f 'cloudflared tunnel' 2>/dev/null
  pkill -f 'localhost.run' 2>/dev/null
  pkill -f 'serveo.net' 2>/dev/null
  pkill -f 'florrio-tls/tlsfront.mjs' 2>/dev/null
  rm -f "$URL_FILE"
  sleep 1
}

wait_health() {
  for _ in $(seq 1 40); do
    if curl -fsS --max-time 3 "http://127.0.0.1:$PORT/world/health" >/dev/null 2>&1; then return 0; fi
    sleep 1
  done
  return 1
}

start_node() {
  local origin="$1"
  WORLD_PREVIEW_HOST="127.0.0.1" \
  WORLD_PREVIEW_PORT="$PORT" \
  WORLD_PUBLIC_ORIGIN="$origin" \
    setsid nohup node tools/client/serve.mjs >>"$LOG/server.log" 2>&1 &
  echo "node pid $! (origin=${origin:-none})"
}

start_cloudflared() {
  : >"$LOG/cloudflared.log"
  setsid nohup "$CF" tunnel --no-autoupdate --url "http://127.0.0.1:$PORT" \
    >>"$LOG/cloudflared.log" 2>&1 &
  for _ in $(seq 1 45); do
    TUNNEL=$(grep -oE 'https://[a-z0-9-]+\.trycloudflare\.com' "$LOG/cloudflared.log" | head -n1)
    [ -n "${TUNNEL:-}" ] && return 0
    if grep -q 'quick tunnel provisioning failed\|429' "$LOG/cloudflared.log" 2>/dev/null; then
      sleep 3
    fi
    sleep 1
  done
  return 1
}

start_lhr() {
  : >"$LOG/lhr.log"
  setsid nohup ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o ServerAliveInterval=30 -o ExitOnForwardFailure=yes -o RequestTTY=no \
    -R "80:127.0.0.1:$PORT" nokey@localhost.run >>"$LOG/lhr.log" 2>&1 &
  for _ in $(seq 1 45); do
    HOSTNAME_LHR=$(grep -oE '[a-z0-9-]+\.(app\.)?lhr\.life' "$LOG/lhr.log" | head -n1)
    if [ -n "${HOSTNAME_LHR:-}" ]; then TUNNEL="https://$HOSTNAME_LHR"; return 0; fi
    sleep 1
  done
  return 1
}

start_serveo() {
  : >"$LOG/serveo.log"
  setsid nohup ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o ServerAliveInterval=30 -R "80:127.0.0.1:$PORT" serveo.net >>"$LOG/serveo.log" 2>&1 &
  for _ in $(seq 1 45); do
    TUNNEL=$(grep -oE 'https://[a-z0-9-]+\.serveo\.net' "$LOG/serveo.log" | head -n1)
    [ -n "${TUNNEL:-}" ] && return 0
    sleep 1
  done
  return 1
}

start_tunnel() {
  local want="${1:-auto}"
  case "$want" in
    cloudflared) start_cloudflared && return 0 ;;
    lhr)         start_lhr && return 0 ;;
    serveo)      start_serveo && return 0 ;;
    auto)
      [ -n "$CF" ] && start_cloudflared && return 0
      echo "cloudflared unavailable (429/missing), trying localhost.run"
      pkill -f 'cloudflared tunnel' 2>/dev/null
      start_lhr && return 0
      echo "localhost.run failed, trying serveo"
      pkill -f 'localhost.run' 2>/dev/null
      start_serveo && return 0
      ;;
  esac
  return 1
}

case "${1:-tunnel}" in
  stop)
    stop_all; echo stopped ;;
  local)
    stop_all
    start_node ""
    if wait_health; then
      echo "ok: $(curl -fsS "http://127.0.0.1:$PORT/world/health")"
    else
      echo "health failed"; tail -n 40 "$LOG/server.log"; exit 1
    fi ;;
  tunnel)
    stop_all
    echo "node: $(command -v node) $(node -v)"
    echo "cloudflared: ${CF:-none}"
    if ! start_tunnel "${2:-auto}"; then
      echo "tunnel failed"
      tail -n 25 "$LOG/cloudflared.log" "$LOG/lhr.log" "$LOG/serveo.log" 2>/dev/null
      exit 1
    fi
    echo "$TUNNEL" >"$URL_FILE"
    echo "tunnel: $TUNNEL"
    start_node "$TUNNEL"
    if wait_health; then
      echo "local health: $(curl -fsS "http://127.0.0.1:$PORT/world/health")"
    else
      echo "health failed"; tail -n 40 "$LOG/server.log"; exit 1
    fi
    sleep 3
    echo "public probe:"
    curl -sS -o /dev/null -w '  page   %{http_code}\n' --max-time 25 "$TUNNEL/" || true
    curl -sS -o /dev/null -w '  health %{http_code}\n' --max-time 25 "$TUNNEL/world/health" || true
    curl -sS -o /dev/null -w '  disco  %{http_code}\n' --max-time 25 "$TUNNEL/world/discovery/server/world-map-0" || true
    echo "public url: $(cat "$URL_FILE")" ;;
  domain)
    stop_all
    DOMAIN="${WORLD_DOMAIN:-}"
    TLS_PORT="${TLS_PORT:-8443}"
    if [ -z "$DOMAIN" ]; then echo "WORLD_DOMAIN required"; exit 2; fi
    if [ "$TLS_PORT" = "443" ]; then
      ORIGIN="https://$DOMAIN"
    else
      ORIGIN="https://$DOMAIN:$TLS_PORT"
    fi
    echo "$ORIGIN" >"$URL_FILE"
    start_node "$ORIGIN"
    if ! wait_health; then
      echo "health failed"; tail -n 40 "$LOG/server.log"; exit 1
    fi
    echo "local health: $(curl -fsS "http://127.0.0.1:$PORT/world/health" | head -c 80)..."
    pkill -f 'florrio-tls/tlsfront.mjs' 2>/dev/null
    LISTEN_PORT="$TLS_PORT" setsid nohup node "$HOME/florrio-tls/tlsfront.mjs" >>"$LOG/tlsfront.log" 2>&1 &
    sleep 2
    echo "tls listener: $( (echo >/dev/tcp/127.0.0.1/$TLS_PORT) >/dev/null 2>&1 && echo open || echo closed) (:$TLS_PORT)"
    echo "https page:   $(curl -sSk -o /dev/null -w '%{http_code}' --max-time 20 --resolve "$DOMAIN:$TLS_PORT:127.0.0.1" "https://$DOMAIN:$TLS_PORT/")"
    echo "https health: $(curl -sSk -o /dev/null -w '%{http_code}' --max-time 20 --resolve "$DOMAIN:$TLS_PORT:127.0.0.1" "https://$DOMAIN:$TLS_PORT/world/health")"
    echo "public url: $ORIGIN" ;;
  *)
    echo "usage: $0 {tunnel [cloudflared|lhr|serveo]|domain|local|stop}"; exit 2 ;;
esac
