#!/usr/bin/env python3
"""Writes the Wycheproof tests of the classical algorithms in std/crypto.

    std/crypto/aes/wycheproof.test.baf               AES-GCM
    std/crypto/chacha20poly1305/wycheproof.test.baf  ChaCha20-Poly1305
    std/crypto/ecdh/wycheproof_nist.test.baf         ECDH on P-256 and P-384
    std/crypto/ecdsa/wycheproof.test.baf             ECDSA on P-256 and P-384
    std/crypto/hkdf/wycheproof.test.baf              HKDF
    std/crypto/hmac/wycheproof.test.baf              HMAC
    std/crypto/rsa/wycheproof.test.baf               PKCS #1 v1.5 and PSS

X25519, Ed25519, ML-KEM and ML-DSA have generators of their own.

Fetch the files of testvectors_v1 at the commit below into an empty
directory:

    mkdir wycheproof
    python3 tools/gen_wycheproof.py --urls | (cd wycheproof && xargs -n 1 curl -fsSO)

then write the tests, without executing anything from that directory:

    python3 -I tools/gen_wycheproof.py wycheproof
    build/baf fmt std/crypto

The files of the symmetric algorithms, of P-256 ECDH and of ECDSA with a
matching curve and hash are kept whole. Of the rest, which take megabytes,
one case of each family is kept, or a few for P-384 ECDH. A family is a result, a set of flags and,
except in the files marked "flags", a comment with its numbers removed. Pass
--all to keep every case, for a one-off run that is not committed.

"Acceptable" cases, which Wycheproof leaves to the implementation, carry
this library's choice: compressed points and a DigestInfo without its NULL
are refused, and RSA keys with e = 3 are allowed.
"""

import hashlib
import json
import math
import os
import re
import sys

COMMIT = "cb2308fa39a7451e03405ef4796d62dc9924d82d"
BASE = "https://raw.githubusercontent.com/C2SP/wycheproof/%s/testvectors_v1/" % COMMIT

# What to keep of each file: "whole", one case per family by "comment" or
# by "flags" alone, or a "few" per family by comment. P-256 has a field, a
# table and formulas of its own, so all of its ECDH edge cases are kept;
# P-384 runs on bigmod with complete formulas, which have no special cases.
ECDH = [("ecdh_secp256r1_ecpoint", "whole"), ("ecdh_secp384r1_ecpoint", "few")]
ECDSA = [
    ("ecdsa_secp256r1_sha256", "whole"),
    ("ecdsa_secp256r1_sha512", "comment"),
    ("ecdsa_secp384r1_sha256", "comment"),
    ("ecdsa_secp384r1_sha384", "whole"),
    ("ecdsa_secp384r1_sha512", "comment"),
]
PKCS1 = [
    ("rsa_signature_%d_sha%d" % (bits, h), "comment" if (bits, h) == (2048, 256) else "flags")
    for bits in (2048, 3072, 4096, 8192)
    for h in (256, 384, 512)
]
PSS = [
    ("rsa_pss_2048_sha256_mgf1_32", "comment"),
    # Valid for an empty salt, which verify_pss does not accept.
    ("rsa_pss_2048_sha256_mgf1_0", "flags"),
    ("rsa_pss_2048_sha384_mgf1_48", "flags"),
    ("rsa_pss_3072_sha256_mgf1_32", "flags"),
    ("rsa_pss_4096_sha256_mgf1_32", "flags"),
    ("rsa_pss_4096_sha384_mgf1_48", "flags"),
    ("rsa_pss_4096_sha512_mgf1_64", "flags"),
]
PKCS1_SIGN = ["rsa_pkcs1_%d_sig_gen" % bits for bits in (2048, 3072, 4096)]
HASHES = ("sha256", "sha384", "sha512")
SOURCES = (
    ["aes_gcm", "chacha20_poly1305"]
    + ["%s_%s" % (kind, h) for kind in ("hmac", "hkdf") for h in HASHES]
    + [name for name, _ in ECDH + ECDSA + PKCS1 + PSS]
    + PKCS1_SIGN
)

arguments = [a for a in sys.argv[1:] if a != "--all"]
keep_all = "--all" in sys.argv[1:]
if arguments == ["--urls"]:
    for source in SOURCES:
        print(BASE + source + "_test.json")
    sys.exit(0)
if len(arguments) != 1:
    sys.exit(__doc__)
directory = arguments[0]
std = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "std", "crypto")


def load(name):
    with open(os.path.join(directory, name + "_test.json")) as f:
        return json.load(f)["testGroups"]


def select(groups, keep):
    """Returns the groups with their kept cases, leaving out empty ones."""
    limit = 4 if keep == "few" else 1
    seen = {}
    out = []
    for group in groups:
        kept = []
        for t in group["tests"]:
            family = (t["result"], tuple(sorted(t["flags"])))
            if keep != "flags":
                family += (re.sub(r"[0-9]+", "N", t["comment"]),)
            if keep_all or keep == "whole" or seen.get(family, 0) < limit:
                kept.append(t)
            seen[family] = seen.get(family, 0) + 1
        if kept:
            out.append((group, kept))
    return out


def field(value):
    """A hex field; - stands for an empty one."""
    assert re.fullmatch(r"([0-9a-f]{2})*", value), value
    return value or "-"


def number(value, size=None):
    """A big-endian hex integer without leading zeros, or of size bytes."""
    n = value if isinstance(value, int) else int(value, 16)
    return n.to_bytes(size or max(1, (n.bit_length() + 7) // 8), "big").hex()


def verdict(ok):
    return "1" if ok else "0"


def baf_const(name, lines):
    body = " +\n".join('\t"%s\\n"' % line for line in lines)
    return "const %s str =\n%s\n" % (name, body)


def write(package, imports, format_comment, parts, test, name="wycheproof"):
    imports = sorted(set(imports) | {"encoding/hex", "strconv", "strings", "testing"})
    helpers = """
// Decodes a field, where - stands for an empty one.
fn wycheproof_field(s str) []u8 {
	if s == "-" {
		return []u8{}
	}
	return hex.decode_string(s) catch {
		panic("invalid Wycheproof fixture")
	}
}
"""
    text = (
        "// Generated by tools/gen_wycheproof.py from the vectors of C2SP/wycheproof.\n"
        "// Do not edit.\n//\n"
        + "".join("// %s\n" % line if line else "//\n" for line in format_comment.strip().split("\n"))
        + "\nimport (\n"
        + "".join('\t"%s"\n' % i for i in imports)
        + ")\n\n"
        + "\n".join(parts)
        + helpers
        + "\n"
        + test.strip()
        + "\n"
    )
    path = os.path.join(std, package, name + ".test.baf")
    with open(path, "w") as f:
        f.write(text)
    print("%8d %s" % (len(text), os.path.relpath(path)), file=sys.stderr)


SUBSET = "" if keep_all else "\nThe bulky files are reduced to a subset: see the generator."

# AEADs. The packages only take 12-byte nonces, so they must refuse the
# other sizes whatever Wycheproof says of them.

AEAD_FORMAT = """
Each case is "tcId verdict key nonce additional-data plaintext sealed" in
hex, with - for an empty field. The verdict is 1 if the ciphertext and tag
must open, 0 if they must not, and n if the nonce has a size that the
package does not support.
"""

AEAD_CHECK = """
fn check_wycheproof(t *testing.T, aead cipher.AEAD, f []str) void {
	id := "tcId " + f[0]
	nonce := wycheproof_field(f[3])
	additional_data := wycheproof_field(f[4])
	plaintext := wycheproof_field(f[5])
	sealed := wycheproof_field(f[6])
	opened, err := aead.open(nil, nonce, sealed, additional_data)
	if f[1] != "1" {
		t.assert(err != nil && opened == nil, id + " is refused")
		return
	}
	t.assert(err == nil && bytes.equal(opened, plaintext), id + " opens")
	t.assert(bytes.equal(aead.seal(nil, nonce, plaintext, additional_data), sealed), id + " seals")
}
"""


def aead_lines(name):
    lines = []
    for group in load(name):
        assert group["tagSize"] == 128
        for t in group["tests"]:
            v = verdict(t["result"] == "valid") if group["ivSize"] == 96 else "n"
            lines.append(" ".join(
                [str(t["tcId"]), v] + [field(t[k]) for k in ("key", "iv", "aad", "msg")] + [field(t["ct"] + t["tag"])]
            ))
    return lines


aes = aead_lines("aes_gcm")
write("aes", ["bytes", "crypto/cipher"], AEAD_FORMAT, [baf_const("wycheproof_aes_gcm", aes)], AEAD_CHECK + """
// Runs every case with the implementation that new_gcm picks for this
// processor and with the portable one.
fn test_wycheproof(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_aes_gcm, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		aead, err := new_gcm(wycheproof_field(f[2]))
		block, block_err := new_portable(wycheproof_field(f[2]))
		t.assert(err == nil && block_err == nil, "tcId " + f[0] + " key")
		if err != nil || block_err != nil {
			continue
		}
		check_wycheproof(t, aead, f)
		portable, err := cipher.new_gcm(block)
		t.assert(err == nil, "tcId " + f[0] + " portable")
		if err != nil {
			continue
		}
		check_wycheproof(t, portable, f)
		count++
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % len(aes))

chacha = aead_lines("chacha20_poly1305")
write("chacha20poly1305", ["bytes", "crypto/cipher"], AEAD_FORMAT,
      [baf_const("wycheproof_chacha20_poly1305", chacha)], AEAD_CHECK + """
fn test_wycheproof(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_chacha20_poly1305, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		aead, err := construct(wycheproof_field(f[2]))
		t.assert(err == nil, "tcId " + f[0] + " key")
		if err != nil {
			continue
		}
		check_wycheproof(t, aead, f)
		count++
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % len(chacha))

HASH_FACTORY = """
fn wycheproof_hash(name str) fn() hash.Hash {
	switch name {
	case "sha256":
		return sha256.new
	case "sha384":
		return sha512.new384
	case "sha512":
		return sha512.new
	}
	panic("invalid Wycheproof hash")
}
"""

# HMAC. Half of the tags are truncated to 128 bits.

lines = []
for h in HASHES:
    for group in load("hmac_" + h):
        for t in group["tests"]:
            assert len(t["tag"]) * 4 == group["tagSize"]
            lines.append(" ".join([h, str(t["tcId"]), verdict(t["result"] == "valid"),
                                   field(t["key"]), field(t["msg"]), field(t["tag"])]))
write("hmac", ["crypto/sha256", "crypto/sha512", "hash"], """
Each case is "hash tcId verdict key message tag" in hex, with - for an
empty field. A tag may be truncated.
""", [baf_const("wycheproof_hmac", lines)], HASH_FACTORY + """
fn test_wycheproof(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_hmac, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		tag := wycheproof_field(f[5])
		mac := sum(wycheproof_hash(f[0]), wycheproof_field(f[3]), wycheproof_field(f[4]))
		t.assert(equal(mac[:len(tag)], tag) == (f[2] == "1"), f[0] + " tcId " + f[1])
		count++
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % len(lines))

# HKDF. Outputs reach 255 blocks, so long ones are stored as hashes.

lines = []
for h in HASHES:
    for group in load("hkdf_" + h):
        for t in group["tests"]:
            okm = bytes.fromhex(t["okm"])
            valid = t["result"] == "valid"
            assert valid == (len(okm) == t["size"])
            digest = hashlib.sha256(okm).hexdigest() if valid else "-"
            lines.append(" ".join([h, str(t["tcId"]), field(t["ikm"]), field(t["salt"]), field(t["info"]),
                                   str(t["size"]), digest]))
write("hkdf", ["bytes", "crypto/sha256", "crypto/sha512", "hash"], """
Each case is "hash tcId secret salt info size digest", in hex except for the
size, with - for an empty field. The digest is the SHA-256 of the output, or
- if the size is too large.
""", [baf_const("wycheproof_hkdf", lines)], HASH_FACTORY + """
fn test_wycheproof(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_hkdf, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		id := f[0] + " tcId " + f[1]
		size, _ := strconv.atoi(f[5])
		out, err := key(wycheproof_hash(f[0]), wycheproof_field(f[2]), wycheproof_field(f[3]), wycheproof_field(f[4]), size)
		if f[6] == "-" {
			t.assert(err != nil && out == nil, id + " is refused")
		} else {
			digest := sha256.sum256(out)
			t.assert(err == nil && len(out) == size && bytes.equal(digest[:], wycheproof_field(f[6])), id)
		}
		count++
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % len(lines))

# ECDH. Private keys come as integers of any length and are padded here;
# a rejected case is always the public key's fault.

lines = []
for name, keep in ECDH:
    curve, size = ("p256", 32) if "256r1" in name else ("p384", 48)
    for _, tests in select(load(name), keep):
        for t in tests:
            shared = t["shared"] if t["result"] == "valid" else ""
            assert t["result"] != "acceptable" or t["flags"] == ["CompressedPublic", "CompressedPoint"]
            lines.append(" ".join([curve, str(t["tcId"]), number(t["private"], size), field(t["public"]), field(shared)]))
write("ecdh", ["bytes"], """
Each case is "curve tcId private public shared" in hex, with - for an empty
field. Without a shared secret, the public key must be refused: it is off the
curve, malformed or compressed.
""" + SUBSET, [baf_const("wycheproof_nist", lines)], """
fn test_wycheproof_nist(t *testing.T) void {
	count := 0
	for _, line := range strings.split(wycheproof_nist, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		id := f[0] + " tcId " + f[1]
		curve := Curve.p256
		if f[0] == "p384" {
			curve = .p384
		}
		count++
		peer, err := new_public_key(curve, wycheproof_field(f[3]))
		if f[4] == "-" {
			t.assert(err != nil && peer == nil, id + " public key is refused")
			continue
		}
		t.assert(err == nil, id + " public key")
		private, private_err := new_private_key(curve, wycheproof_field(f[2]))
		t.assert(private_err == nil, id + " private key")
		if err != nil || private_err != nil {
			continue
		}
		secret, err := private.ecdh(peer)
		t.assert(err == nil && bytes.equal(secret, wycheproof_field(f[4])), id + " shared secret")
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % len(lines), name="wycheproof_nist")

# ECDSA.

lines = []
cases = accepted = 0
for name, keep in ECDSA:
    _, curve, h = name.split("_")
    for group, tests in select(load(name), keep):
        lines.append(" ".join(["key", {"secp256r1": "p256", "secp384r1": "p384"}[curve], h,
                               field(group["publicKey"]["uncompressed"])]))
        for t in tests:
            assert t["result"] in ("valid", "invalid")
            valid = t["result"] == "valid"
            lines.append(" ".join([str(t["tcId"]), verdict(valid), field(t["msg"]), field(t["sig"])]))
            cases += 1
            accepted += valid
write("ecdsa", ["crypto/sha256", "crypto/sha512"], """
A line "key curve hash public" applies to the cases after it, each of which
is "tcId verdict message signature" in hex, with - for an empty field.
""" + SUBSET, [baf_const("wycheproof_ecdsa", lines)], """
fn wycheproof_digest(name str, message []u8) []u8 {
	switch name {
	case "sha256":
		h := sha256.sum256(message)
		return append([]u8{}, ...h[:])
	case "sha384":
		h := sha512.sum384(message)
		return append([]u8{}, ...h[:])
	case "sha512":
		h := sha512.sum512(message)
		return append([]u8{}, ...h[:])
	}
	panic("invalid Wycheproof hash")
}

fn test_wycheproof(t *testing.T) void {
	count := 0
	accepted := 0
	var key *PublicKey
	name := ""
	for _, line := range strings.split(wycheproof_ecdsa, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		if f[0] == "key" {
			curve := Curve.p256
			if f[1] == "p384" {
				curve = .p384
			}
			name = f[2]
			key = new_public_key(curve, wycheproof_field(f[3])) catch {
				panic("invalid Wycheproof key: " + line)
			}
			continue
		}
		got := verify_asn1(key, wycheproof_digest(name, wycheproof_field(f[2])), wycheproof_field(f[3]))
		t.assert(got == (f[1] == "1"), name + " tcId " + f[0])
		if got {
			accepted++
		}
		count++
	}
	t.assert(count == %d && accepted == %d, "every case ran: " + strconv.itoa(count))
}
""" % (cases, accepted))


# RSA.

def factor(n, e, d):
    """The primes of n, larger first, from a pair of inverse exponents."""
    odd = e * d - 1
    twos = (odd & -odd).bit_length() - 1
    odd >>= twos
    for g in range(2, 1000):
        x = pow(g, odd, n)
        for _ in range(twos):
            y = x * x % n
            if y == 1 and x not in (1, n - 1):
                p = math.gcd(x - 1, n)
                return max(p, n // p), min(p, n // p)
            x = y
    raise ValueError("no factor found")


verify_lines = []
cases = accepted = 0
for scheme, files in (("pkcs1", PKCS1), ("pss", PSS)):
    for name, keep in files:
        h = "sha" + name.split("_sha")[1][:3]
        for group, tests in select(load(name), keep):
            assert group["sha"] == "SHA-" + h[3:]
            supported = True
            if scheme == "pss":
                assert group["mgf"] == "MGF1" and group["mgfSha"] == group["sha"]
                supported = group["sLen"] * 8 == int(h[3:])
            key = group["publicKey"]
            verify_lines.append(" ".join(["key", scheme, h, number(key["modulus"]),
                                          str(int(key["publicExponent"], 16)), name]))
            for t in tests:
                assert t["result"] != "acceptable" or t["flags"] == ["MissingNull"]
                valid = t["result"] == "valid"
                if not supported:
                    # Judge the salt that verify_pss requires: the file has
                    # one correct signature with it, invalid only there.
                    valid = t["comment"] == "s_len changed to %d" % (int(h[3:]) // 8)
                verify_lines.append(" ".join([str(t["tcId"]), verdict(valid), field(t["msg"]), field(t["sig"])]))
                cases += 1
                accepted += valid

sign_lines = []
signed = 0
for name in PKCS1_SIGN:
    for group in load(name):
        h = group["sha"].lower().replace("-", "")
        if h not in HASHES:
            continue
        n, e, d = (int(group["privateKey"][k], 16) for k in ("modulus", "publicExponent", "privateExponent"))
        p, q = factor(n, e, d)
        assert p * q == n
        sign_lines.append(" ".join(["key", h, number(n), str(e)] + [
            number(x) for x in (p, q, d % (p - 1), d % (q - 1), pow(q, -1, p))
        ] + [name]))
        for t in group["tests"]:
            assert t["result"] == "valid" or t["flags"] == ["SmallPublicKey"]
            sign_lines.append(" ".join([str(t["tcId"]), field(t["msg"]), field(t["sig"])]))
            signed += 1

write("rsa", [], """
In the verification vectors, a line "key scheme hash n e file" applies to the
cases after it, each of which is "tcId verdict message signature" in hex, with
- for an empty field. In the signing vectors, a line "key hash n e p q dp dq
qinv file" applies to cases "tcId message signature".
""" + SUBSET, [
    baf_const("wycheproof_rsa_verify", verify_lines),
    baf_const("wycheproof_rsa_sign", sign_lines),
], """
fn wycheproof_digest(h Hash, message []u8) []u8 {
	hasher := new_hash(h)
	_, _ = hasher.write(message)
	return hasher.sum(nil)
}

fn test_wycheproof_verify(t *testing.T) void {
	count := 0
	accepted := 0
	var key *PublicKey
	scheme := ""
	h := Hash.sha256
	file := ""
	for _, line := range strings.split(wycheproof_rsa_verify, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		if f[0] == "key" {
			scheme = f[1]
			h = hash_named(f[2])
			e, _ := strconv.atoi(f[4])
			key = new_public_key(wycheproof_field(f[3]), e) catch {
				panic("invalid Wycheproof key: " + f[5])
			}
			file = f[5]
			continue
		}
		digest := wycheproof_digest(h, wycheproof_field(f[2]))
		signature := wycheproof_field(f[3])
		got := false
		if scheme == "pkcs1" {
			got = verify_pkcs1v15(key, h, digest, signature)
		} else {
			got = verify_pss(key, h, digest, signature)
		}
		t.assert(got == (f[1] == "1"), file + " tcId " + f[0])
		if got {
			accepted++
		}
		count++
	}
	t.assert(count == %d && accepted == %d, "every case ran: " + strconv.itoa(count))
}

fn test_wycheproof_sign(t *testing.T) void {
	count := 0
	var key *PrivateKey
	h := Hash.sha256
	file := ""
	for _, line := range strings.split(wycheproof_rsa_sign, "\\n") {
		if line == "" {
			continue
		}
		f := strings.split(line, " ")
		if f[0] == "key" {
			h = hash_named(f[1])
			e, _ := strconv.atoi(f[3])
			key = new_private_key(
				wycheproof_field(f[2]), e, wycheproof_field(f[4]), wycheproof_field(f[5]),
				wycheproof_field(f[6]), wycheproof_field(f[7]), wycheproof_field(f[8]),
			) catch {
				panic("invalid Wycheproof key: " + f[9])
			}
			file = f[9]
			continue
		}
		signature, err := sign_pkcs1v15(key, h, wycheproof_digest(h, wycheproof_field(f[1])))
		t.assert(err == nil && hex.encode_to_string(signature) == f[2], file + " tcId " + f[0])
		count++
	}
	t.assert(count == %d, "every case ran: " + strconv.itoa(count))
}
""" % (cases, accepted, signed))
