#!/usr/bin/env bash
# Starts a ClickHouse server with the native TLS port (9440) for spec/tls_spec.rb.
# Generates a throwaway CA, a second unrelated CA and a server certificate that is
# valid for the DNS name "localhost" only (so connecting by 127.0.0.1 must fail
# verification), then exports the CLICKHOUSE_TLS_* variables to $GITHUB_ENV.
#
# Usage: start-tls-clickhouse.sh [clickhouse-image-tag] [work-dir]
set -euo pipefail

tag="${1:-25.3}"
dir="${2:-${RUNNER_TEMP:-/tmp}/clickhouse-tls}"
mkdir -p "$dir/conf" "$dir/other"
cd "$dir"

gen_ca() {
  openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj "/CN=$1" \
    -keyout "$2.key" -out "$2.crt" 2>/dev/null
}
gen_ca "clickhouse-native-test-ca" ca
gen_ca "clickhouse-native-other-ca" other/ca

openssl req -newkey rsa:2048 -nodes -subj "/CN=localhost" \
  -keyout server.key -out server.csr 2>/dev/null
printf 'subjectAltName=DNS:localhost\n' > server.ext
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
  -days 2 -extfile server.ext -out server.crt 2>/dev/null

cat > conf/ssl.xml <<'XML'
<clickhouse>
  <tcp_port_secure>9440</tcp_port_secure>
  <openSSL>
    <server>
      <certificateFile>/certs/server.crt</certificateFile>
      <privateKeyFile>/certs/server.key</privateKeyFile>
      <verificationMode>none</verificationMode>
      <loadDefaultCAFile>false</loadDefaultCAFile>
      <caConfig>/certs/ca.crt</caConfig>
    </server>
  </openSSL>
</clickhouse>
XML
# The server runs as an unprivileged user inside the container.
chmod 644 ./*.crt ./*.key other/*.crt conf/ssl.xml

docker rm -f clickhouse-tls >/dev/null 2>&1 || true
docker run -d --name clickhouse-tls -p 9440:9440 \
  -e CLICKHOUSE_SKIP_USER_SETUP=1 \
  -v "$dir:/certs:ro" \
  -v "$dir/conf/ssl.xml:/etc/clickhouse-server/config.d/ssl.xml:ro" \
  "clickhouse/clickhouse-server:$tag" >/dev/null

for _ in $(seq 1 60); do
  if docker exec clickhouse-tls clickhouse-client --secure --port 9440 \
       --accept-invalid-certificate -q "SELECT 1" >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 1
done
if [ -z "${ready:-}" ]; then
  docker logs clickhouse-tls | tail -30
  echo "ClickHouse TLS server did not become ready" >&2
  exit 1
fi

{
  echo "CLICKHOUSE_TLS_HOST=localhost"
  echo "CLICKHOUSE_TLS_PORT=9440"
  echo "CLICKHOUSE_TLS_CA=$dir/ca.crt"
  echo "CLICKHOUSE_TLS_OTHER_CA=$dir/other/ca.crt"
  echo "CLICKHOUSE_TLS_ALT_HOST=127.0.0.1"
} >> "${GITHUB_ENV:-/dev/stdout}"
