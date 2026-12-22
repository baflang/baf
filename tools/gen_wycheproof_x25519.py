#!/usr/bin/env python3
"""Writes std/crypto/ecdh/wycheproof.test.baf from Wycheproof's X25519 vectors.

Download testvectors_v1/x25519_test.json from https://github.com/C2SP/wycheproof, then:

    python3 tools/gen_wycheproof_x25519.py x25519_test.json > std/crypto/ecdh/wycheproof.test.baf
    build/compiler/baf fmt std/crypto/ecdh/wycheproof.test.baf
"""
import json, sys
d = json.load(open(sys.argv[1]))
tests = d["testGroups"][0]["tests"]
out = []
out.append("// Generated from Wycheproof's x25519_test.json (C2SP/wycheproof,")
out.append("// testvectors_v1). Each case is \"tcId private public shared\" in hex; a")
out.append("// shared secret of zeros marks a small-order public key that ecdh rejects.")
out.append("")
out.append("import (")
out.append('\t"bytes"')
out.append('\t"strconv"')
out.append('\t"strings"')
out.append('\t"testing"')
out.append(")")
out.append("")
out.append("const wycheproof_x25519 str = " )
lines = []
for t in tests:
    assert t["result"] in ("valid", "acceptable")
    assert len(t["private"]) == 64 and len(t["public"]) == 64 and len(t["shared"]) == 64
    assert ("ZeroSharedSecret" in t["flags"]) == (t["shared"] == "0"*64)
    lines.append(f'{t["tcId"]} {t["private"]} {t["public"]} {t["shared"]}')
for i, l in enumerate(lines):
    sep = " +" if i < len(lines) - 1 else ""
    out.append(f'\t"{l}\\n"{sep}')
out.append("")
out.append("""fn test_wycheproof(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_x25519, "\\n") {
		if line == "" {
			continue
		}
		fields := strings.split(line, " ")
		id := fields[0]
		key, err := new_private_key(.x25519, from_hex(fields[1]))
		t.assert(err == nil, "private key, case " + id)
		peer, err := new_public_key(.x25519, from_hex(fields[2]))
		t.assert(err == nil, "public key, case " + id)
		if key == nil || peer == nil {
			continue
		}
		want := from_hex(fields[3])
		secret, err := key.ecdh(peer)
		if bytes.equal(want, make([]u8, x25519_size)) {
			t.assert(secret == nil && err != nil, "small-order key rejected, case " + id)
		} else {
			t.assert(err == nil && bytes.equal(secret, want), "shared secret, case " + id)
		}
		count++
	}
	t.assert(count == """ + str(len(lines)) + """, "every case ran: " + strconv.itoa(count))
}""")
print("\n".join(out))
