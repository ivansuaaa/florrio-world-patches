set -u
export LANG=C.UTF-8
export PATH="$HOME/.nvm/versions/node/v22.23.5/bin:$PATH"
APP="$HOME/florrio-world"
BASE="$HOME/florrio-tls"
IP="${PUBLIC_IP:-202.189.6.4}"
PORT_TLS="${TLS_PORT:-8443}"
ORIGIN="https://$IP:$PORT_TLS"
CERTDIR="$BASE/certs-ip"
mkdir -p "$CERTDIR"

if [ ! -f "$CERTDIR/fullchain.pem" ]; then
  echo "== generating self-signed certificate for IP $IP =="
  openssl req -x509 -newkey rsa:2048 -sha256 -days 3650 -nodes \
    -keyout "$CERTDIR/key.pem" -out "$CERTDIR/fullchain.pem" \
    -subj "/CN=$IP" \
    -addext "subjectAltName=IP:$IP" \
    -addext "basicConstraints=critical,CA:FALSE" \
    -addext "keyUsage=critical,digitalSignature,keyEncipherment" \
    -addext "extendedKeyUsage=serverAuth" >/dev/null 2>&1
  echo "self-signed cert created"
fi
openssl x509 -in "$CERTDIR/fullchain.pem" -noout -subject -enddate

echo "== restart game with IP origin =="
cd "$APP" || exit 1
pkill -f 'tools/client/serve.mjs' 2>/dev/null
pkill -f 'florrio-tls/tlsfront.mjs' 2>/dev/null
sleep 1

WORLD_PREVIEW_HOST=127.0.0.1 WORLD_PREVIEW_PORT=8490 WORLD_PUBLIC_ORIGIN="$ORIGIN" \
  setsid nohup node tools/client/serve.mjs >>"$APP/logs/server.log" 2>&1 &
echo "node pid $!"
echo "$ORIGIN" >"$APP/public-url.txt"
for _ in $(seq 1 30); do
  curl -fsS --max-time 3 http://127.0.0.1:8490/world/health >/dev/null 2>&1 && break
  sleep 1
done

CERT_DIR="$CERTDIR" LISTEN_PORT="$PORT_TLS" setsid nohup node "$BASE/tlsfront.mjs" >>"$APP/logs/tlsfront.log" 2>&1 &
sleep 2

echo "local http : $(curl -sS -o /dev/null -w '%{http_code}' --max-time 5 http://127.0.0.1:8490/world/health)"
echo "local https: $(curl -sSk -o /dev/null -w '%{http_code}' --max-time 10 "https://$IP:$PORT_TLS/world/health")"
echo "origin     : $ORIGIN"
