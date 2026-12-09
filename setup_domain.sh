#!/usr/bin/env bash
# One-shot: point a DuckDNS subdomain at this host, issue a Let's Encrypt
# certificate over HTTP-01, then start the game behind TLS on :443.
#   ./setup_domain.sh <subdomain> <duckdns-token>
# Requires inbound TCP 80 and 443 forwarded to this host (provider NAT).
set -u
export LANG=C.UTF-8
export PATH="$HOME/.nvm/versions/node/v22.23.5/bin:$PATH"

SUB="${1:-}"
TOKEN="${2:-}"
[ -z "$SUB" ] && { echo "usage: $0 <subdomain> <token>"; exit 2; }
DOMAIN="$SUB.duckdns.org"
BASE="$HOME/florrio-tls"
mkdir -p "$BASE/certs"
printf 'SUB=%s\nTOKEN=%s\nDOMAIN=%s\n' "$SUB" "$TOKEN" "$DOMAIN" >"$BASE/duckdns.env"
chmod 600 "$BASE/duckdns.env"

echo "== 1. update DuckDNS A record =="
curl -sS --max-time 20 "https://www.duckdns.org/update?domains=$SUB&token=$TOKEN&ip=202.189.6.4"
echo

echo "== 2. wait for DNS =="
for i in $(seq 1 30); do
  IP=$(getent hosts "$DOMAIN" | awk '{print $1}' | head -n1)
  echo "  $DOMAIN -> ${IP:-none}"
  [ "$IP" = "202.189.6.4" ] && break
  sleep 5
done

echo "== 3. get certificate (HTTP-01 on :8480 via Windows portproxy) =="
cd "$BASE" || exit 1
CHALLENGE_PORT="${CHALLENGE_PORT:-8480}" node cert.mjs "$DOMAIN" --force || { echo "certificate failed"; exit 1; }
ls -la "$BASE/certs"

echo "== 4. start game behind TLS =="
cd "$HOME/florrio-world" || exit 1
cp "$BASE/tlsfront.mjs" "$HOME/florrio-tls/tlsfront.mjs" 2>/dev/null || true
WORLD_DOMAIN="$DOMAIN" TLS_PORT="${TLS_PORT:-8443}" APP_DIR="$HOME/florrio-world" ./run-public.sh domain

echo "== done: https://$DOMAIN =="
