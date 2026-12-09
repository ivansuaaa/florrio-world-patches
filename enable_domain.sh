#!/usr/bin/env bash
# Turn on the permanent HTTPS address: certificate via DuckDNS DNS-01, then the
# game behind the TLS front on :8443 (exposed as :443 by the Windows portproxy).
#   ./enable_domain.sh <subdomain> <token>
set -u
export LANG=C.UTF-8
export PATH="$HOME/.nvm/versions/node/v22.23.5/bin:$PATH"

SUB="${1:-}"
TOKEN="${2:-}"
[ -z "$SUB" ] && { echo "usage: $0 <subdomain> <token>"; exit 2; }
BASE="$HOME/florrio-tls"
DOMAIN="$SUB.duckdns.org"
mkdir -p "$BASE/certs"
printf 'SUB=%s\nTOKEN=%s\nDOMAIN=%s\n' "$SUB" "$TOKEN" "$DOMAIN" >"$BASE/duckdns.env"
chmod 600 "$BASE/duckdns.env"

echo "== 1. DuckDNS A record =="
curl -sS --max-time 20 "https://www.duckdns.org/update?domains=$SUB&token=$TOKEN&ip=202.189.6.4" || true
echo

echo "== 2. certificate (DNS-01) =="
cd "$BASE" || exit 1
node cert.mjs "$DOMAIN" --dns --force || { echo "certificate failed"; exit 1; }
ls -la "$BASE/certs"

echo "== 3. start game + TLS front =="
cd "$HOME/florrio-world" || exit 1
WORLD_DOMAIN="$DOMAIN" TLS_PORT=8443 APP_DIR="$HOME/florrio-world" ./run-public.sh domain
