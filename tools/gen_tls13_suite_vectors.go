// Computes TLS 1.3 key schedule and record values for TLS_AES_256_GCM_SHA384
// and TLS_CHACHA20_POLY1305_SHA256, which RFC 8448 does not cover, for
// std/net/tls/suites.test.baf. It uses Go's crypto/hkdf, crypto/hmac,
// crypto/aes and crypto/cipher, and golang.org/x/crypto/chacha20poly1305.
//
// From an empty directory containing this file:
//
//	go mod init tlsvec && go get golang.org/x/crypto/chacha20poly1305
//	go run gen_tls13_suite_vectors.go
//
//go:build ignore

package main

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/hkdf"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"hash"

	"golang.org/x/crypto/chacha20poly1305"
)

func expandLabel(h func() hash.Hash, secret []byte, label string, context []byte, length int) []byte {
	info := []byte{byte(length >> 8), byte(length), byte(6 + len(label))}
	info = append(info, "tls13 "+label...)
	info = append(info, byte(len(context)))
	info = append(info, context...)
	out, err := hkdf.Expand(h, secret, string(info), length)
	if err != nil {
		panic(err)
	}
	return out
}

func seal(aead cipher.AEAD, iv []byte, seq uint64, ct byte, data []byte, padding int) []byte {
	inner := append(append([]byte{}, data...), ct)
	inner = append(inner, make([]byte, padding)...)
	nonce := append([]byte{}, iv...)
	var s [8]byte
	binary.BigEndian.PutUint64(s[:], seq)
	for i := 0; i < 8; i++ {
		nonce[4+i] ^= s[i]
	}
	n := len(inner) + aead.Overhead()
	hdr := []byte{23, 3, 3, byte(n >> 8), byte(n)}
	return aead.Seal(hdr, nonce, inner, hdr)
}

func run(name string, h func() hash.Hash, keySize int, newAEAD func([]byte) cipher.AEAD) {
	size := h().Size()
	early, _ := hkdf.Extract(h, make([]byte, size), nil)
	empty := h().Sum(nil)
	derived := expandLabel(h, early, "derived", empty, size)
	shared := make([]byte, 32)
	for i := range shared {
		shared[i] = byte(i)
	}
	hs, _ := hkdf.Extract(h, shared, derived)
	th := h()
	th.Write([]byte("transcript"))
	transcript := th.Sum(nil)
	cHS := expandLabel(h, hs, "c hs traffic", transcript, size)
	key := expandLabel(h, cHS, "key", nil, keySize)
	iv := expandLabel(h, cHS, "iv", nil, 12)
	fk := expandLabel(h, cHS, "finished", nil, size)
	mac := hmac.New(h, fk)
	mac.Write(transcript)
	fin := mac.Sum(nil)
	upd := expandLabel(h, cHS, "traffic upd", nil, size)
	aead := newAEAD(key)
	r0 := seal(aead, iv, 0, 22, []byte("hello"), 0)
	r1 := seal(aead, iv, 1, 23, []byte("world!"), 3)
	ukey := expandLabel(h, upd, "key", nil, keySize)
	uiv := expandLabel(h, upd, "iv", nil, 12)
	r2 := seal(newAEAD(ukey), uiv, 0, 23, []byte("after update"), 0)
	x := hex.EncodeToString
	fmt.Printf("%s handshake_secret %s\n%s c_hs_traffic %s\n%s finished %s\n%s traffic_upd %s\n%s record0 %s\n%s record1 %s\n%s record_updated %s\n",
		name, x(hs), name, x(cHS), name, x(fin), name, x(upd), name, x(r0), name, x(r1), name, x(r2))
}

func main() {
	run("aes_256_gcm_sha384", sha512.New384, 32, func(k []byte) cipher.AEAD {
		b, _ := aes.NewCipher(k)
		a, _ := cipher.NewGCM(b)
		return a
	})
	run("chacha20_poly1305_sha256", sha256.New, 32, func(k []byte) cipher.AEAD {
		a, _ := chacha20poly1305.New(k)
		return a
	})
}
