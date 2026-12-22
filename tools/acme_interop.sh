#!/usr/bin/env bash
# Cross-checks Baf's net/acme and crypto/x509 outputs (RFC 7638 thumbprint,
# ES256 JWS, RFC 9773 ARI CertID, PKCS #10 CSR, and RFC 8737 tls-alpn-01 cert)
# against Go's standard library and OpenSSL.
#
# Usage: tools/acme_interop.sh [BAF_BIN]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
BAF_BIN="$(realpath "${1:-$REPO_DIR/build/compiler/baf}")"
if [[ ! -x "$BAF_BIN" ]]; then
    BAF_BIN="$(command -v baf)"
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cat > "$work/emit.baf" <<'EOF'
import (
	"crypto/ecdsa"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"net/acme"
	"os"
	"path/filepath"
	"time"
)

fn main() error {
	out := os.args()[1]
	domain := "interop.example.test"
	token := "interop_Token-012345"

	var d [32]u8
	for i := i64(0); i < 32; i++ {
		d[i] = 0x01
	}
	ec := try ecdsa.new_private_key(.p256, d[:])
	acct_key := try x509.new_ecdsa_private_key(ec)
	acct_pub := try acct_key.public_key()

	thumb := try acme.jwk_thumbprint(acct_pub)
	key_auth := try acme.key_authorization(acct_pub, token)
	jws := try acme.sign_jws(acct_key, "", "nonce-interop", "https://acme.example.test/new-account", []u8("{\"termsOfServiceAgreed\":true}"))
	jws_bytes := try json.marshal(jws)
	try os.write_file(filepath.join(out, "jws.json"), jws_bytes, u32(0x180))

	csr_ec := ecdsa.generate_key(.p256)
	csr_key := try x509.new_ecdsa_private_key(csr_ec)
	csr_der := try x509.create_certificate_request(&x509.CertificateRequest{
		dns_names: []str{domain},
	}, csr_key)
	csr_pem := try pem.encode(pem.Block{label: "CERTIFICATE REQUEST", data: csr_der})
	try os.write_file(filepath.join(out, "csr.pem"), csr_pem, u32(0x180))

	alpn_der, _ := try acme.tls_alpn01_cert(acct_pub, token, domain, nil)
	alpn_pem := try pem.encode(pem.Block{label: "CERTIFICATE", data: alpn_der})
	try os.write_file(filepath.join(out, "alpn.pem"), alpn_pem, u32(0x180))

	// Cert with AKI and high-bit-set serial for RFC 9773 CertID verification.
	now := time.now()
	ari_der := try x509.create_certificate(&x509.CertificateTemplate{
		serial_number: []u8{0x87, 0x65, 0x43, 0x21},
		subject: x509.Name{common_name: domain},
		not_before: now.add(time.hours(-1)),
		not_after: now.add(time.hours(24)),
		dns_names: []str{domain},
		key_usage: x509.key_usage_digital_signature,
		ext_key_usage: []str{x509.ext_key_usage_server_auth},
		basic_constraints_valid: true,
		authority_key_id: []u8{
			0x69, 0x88, 0x5b, 0x6b, 0x87, 0x46, 0x40, 0x41, 0xe1, 0xb3,
			0x7b, 0x84, 0x7b, 0xa0, 0xae, 0x2c, 0xde, 0x01, 0xc8, 0xd4,
		},
	}, nil, acct_pub, acct_key)
	ari_cert := try x509.parse_certificate(ari_der)
	cid := try acme.cert_id(ari_cert)
	ari_pem := try pem.encode(pem.Block{label: "CERTIFICATE", data: ari_der})
	try os.write_file(filepath.join(out, "ari.pem"), ari_pem, u32(0x180))

	manifest := "{\"thumbprint\":\"" + thumb +
		"\",\"token\":\"" + token +
		"\",\"key_auth\":\"" + key_auth +
		"\",\"cert_id\":\"" + cid +
		"\",\"domain\":\"" + domain + "\"}"
	try os.write_file(filepath.join(out, "manifest.json"), []u8(manifest), u32(0x180))
	return nil
}
EOF

BAF_STD_DIR="$REPO_DIR/std" "$BAF_BIN" build "$work/emit.baf" -o "$work/emit" --debug
"$work/emit" "$work"

(cd "$work" && GOFLAGS=-mod=mod go run "$SCRIPT_DIR/acme_interop_verify.go" "$work")

openssl req -in "$work/csr.pem" -noout -verify
openssl verify -ignore_critical -check_ss_sig -CAfile "$work/alpn.pem" "$work/alpn.pem"
openssl x509 -in "$work/alpn.pem" -noout -text | grep -q "1.3.6.1.5.5.7.1.31: critical"
openssl x509 -in "$work/alpn.pem" -noout -text | grep -q "DNS:interop.example.test"
echo "openssl: ok"
