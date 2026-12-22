#!/usr/bin/env bash
# Manual verification script that obtains a Let's Encrypt staging certificate
# for a domain you control using Baf's net/acme/autocert and verifies the
# resulting chain and leaf certificate with OpenSSL.
#
# Requirements:
#   - A public DNS domain pointing at this host (for http-01 / tls-alpn-01)
#     OR an authoritative RFC 2136 DNS server (for dns-01).
#   - For http-01: inbound TCP port 80 reachable from the Internet.
#   - For tls-alpn-01: inbound TCP port 443 reachable from the Internet.
#   - For dns-01: ACME_TSIG_SECRET exported (base64) in the environment so the
#     secret is never passed on the command line.
#
# Usage:
#   tools/acme_staging_check.sh --domain example.com --email ops@example.com \
#       --challenge http-01|tls-alpn-01|dns-01 \
#       [--http-addr :80] [--https-addr :443] \
#       [--dns-server host:port] [--tsig-key key.] [--tsig-alg hmac-sha256.] \
#       [--out-dir ./staging-out]
set -euo pipefail

DOMAIN=""
EMAIL=""
CHALLENGE=""
HTTP_ADDR=":80"
HTTPS_ADDR=":443"
DNS_SERVER=""
TSIG_KEY=""
TSIG_ALG="hmac-sha256."
OUT_DIR=""
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
BAF_BIN="${BAF_BIN:-$REPO_DIR/build/compiler/baf}"

usage() {
    sed -n '2,19p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --domain) DOMAIN="$2"; shift 2 ;;
        --email) EMAIL="$2"; shift 2 ;;
        --challenge) CHALLENGE="$2"; shift 2 ;;
        --http-addr) HTTP_ADDR="$2"; shift 2 ;;
        --https-addr) HTTPS_ADDR="$2"; shift 2 ;;
        --dns-server) DNS_SERVER="$2"; shift 2 ;;
        --tsig-key) TSIG_KEY="$2"; shift 2 ;;
        --tsig-alg) TSIG_ALG="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$DOMAIN" || -z "$EMAIL" || -z "$CHALLENGE" ]]; then
    echo "error: --domain, --email, and --challenge are required" >&2
    usage >&2
    exit 2
fi
if [[ "$CHALLENGE" != "http-01" && "$CHALLENGE" != "tls-alpn-01" && "$CHALLENGE" != "dns-01" ]]; then
    echo "error: --challenge must be http-01, tls-alpn-01, or dns-01" >&2
    exit 2
fi
if [[ "$CHALLENGE" == "dns-01" ]]; then
    if [[ -z "$DNS_SERVER" || -z "$TSIG_KEY" || -z "${ACME_TSIG_SECRET:-}" ]]; then
        echo "error: dns-01 requires --dns-server, --tsig-key, and ACME_TSIG_SECRET env var" >&2
        exit 2
    fi
fi
if [[ ! -x "$BAF_BIN" ]]; then
    BAF_BIN="$(command -v baf)"
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
if [[ -z "$OUT_DIR" ]]; then
    OUT_DIR="$work/out"
fi
mkdir -p "$OUT_DIR"
chmod 700 "$OUT_DIR"

cat > "$work/staging.baf" <<'EOF'
import (
	"net"
	"net/acme"
	"net/acme/autocert"
	"net/http"
	"net/tls"
	"os"
	"path/filepath"
	"task"
)

fn main() error {
	domain := os.getenv("STAGING_DOMAIN")
	email := os.getenv("STAGING_EMAIL")
	ch := os.getenv("STAGING_CHALLENGE")
	http_addr := os.getenv("STAGING_HTTP_ADDR")
	https_addr := os.getenv("STAGING_HTTPS_ADDR")
	out_dir := os.getenv("STAGING_OUT_DIR")

	cache := try autocert.new_dir_cache(filepath.join(out_dir, "cache"))
	var dns_cfg *autocert.DNS01Config
	if ch == acme.challenge_dns01 {
		prov := try autocert.new_rfc2136_provider(autocert.RFC2136Config{
			server: os.getenv("STAGING_DNS_SERVER"),
			tsig_key: os.getenv("STAGING_TSIG_KEY"),
			tsig_secret: os.getenv("ACME_TSIG_SECRET"),
			tsig_alg: os.getenv("STAGING_TSIG_ALG"),
		})
		dns_cfg = &autocert.DNS01Config{provider: prov}
	}
	mgr := try autocert.new_manager(autocert.ManagerConfig{
		directory_url: acme.letsencrypt_staging_directory,
		accept_tos: true,
		email: email,
		host_policy: autocert.host_whitelist(domain),
		cache: cache,
		enabled_challenges: []str{ch},
		dns: dns_cfg,
	})
	return task.scope((scope task.Scope) error => {
		var http_srv *http.Server
		var tls_srv *http.Server
		if ch == acme.challenge_http01 {
			ln := try net.listen("tcp", http_addr)
			http_srv = &http.Server{handler: mgr.http_handler(nil)}
			scope.spawn(() error => {
				_ = http_srv.serve(ln)
				return nil
			})
			defer http_srv.shutdown()
		}
		if ch == acme.challenge_tls_alpn01 {
			ln := try tls.listen("tcp", https_addr, mgr.tls_config())
			tls_srv = &http.Server{handler: http.handler_func((w http.ResponseWriter, r *http.ServerRequest) void => {
				w.write_header(http.status_ok)
			})}
			scope.spawn(() error => {
				_ = tls_srv.serve(ln)
				return nil
			})
			defer tls_srv.shutdown()
		}
		_ = try mgr.get_certificate(&tls.ClientHelloInfo{server_name: domain})
		cert_pem, key_pem := try mgr.export_pem(domain)
		try os.write_file(filepath.join(out_dir, "fullchain.pem"), cert_pem, u32(0x180))
		try os.write_file(filepath.join(out_dir, "privkey.pem"), key_pem, u32(0x180))
		mgr.shutdown()
		return nil
	})
}
EOF

BAF_STD_DIR="$REPO_DIR/std" "$BAF_BIN" build "$work/staging.baf" -o "$work/staging" --debug

STAGING_DOMAIN="$DOMAIN" \
STAGING_EMAIL="$EMAIL" \
STAGING_CHALLENGE="$CHALLENGE" \
STAGING_HTTP_ADDR="$HTTP_ADDR" \
STAGING_HTTPS_ADDR="$HTTPS_ADDR" \
STAGING_DNS_SERVER="$DNS_SERVER" \
STAGING_TSIG_KEY="$TSIG_KEY" \
STAGING_TSIG_ALG="$TSIG_ALG" \
STAGING_OUT_DIR="$OUT_DIR" \
"$work/staging"

openssl x509 -in "$OUT_DIR/fullchain.pem" -noout -subject -issuer -dates -ext subjectAltName
openssl x509 -in "$OUT_DIR/fullchain.pem" -noout -text | grep -q "(STAGING)"
echo "staging check ok for $DOMAIN ($CHALLENGE)"
