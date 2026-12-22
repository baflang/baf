// Writes certificate chains made with Go's crypto/x509, mostly Ed25519:
// the path validation fixtures in std/crypto/x509/chains.test.baf and,
// with the tls argument, a long-lived chain with Ed25519, P-256 and P-384
// leaves and their keys for the TLS tests, and with the httptest argument,
// the test CA and P-256 server certificate of net/http/httptest.
//
//	go run tools/gen_x509_ed25519_chains.go > std/crypto/x509/chains.test.baf
//	go run tools/gen_x509_ed25519_chains.go tls > std/net/tls/chain.test.baf
//	go run tools/gen_x509_ed25519_chains.go httptest > std/net/http/httptest/certificate.baf
//	build/compiler/baf fmt std/crypto/x509/chains.test.baf std/net/tls/chain.test.baf std/net/http/httptest/certificate.baf
//
// Keys come from fixed seeds, and Ed25519 and RFC 6979 ECDSA signatures
// are deterministic. The RSA-PSS certificate signatures use random salts.
//
//go:build ignore

package main

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/mldsa"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/sha3"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/asn1"
	"encoding/pem"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/url"
	"os"
	"os/exec"
	"strings"
	"time"
)

type entity struct {
	name string
	key  ed25519.PrivateKey
	cert *x509.Certificate
	der  []byte
}

var serial int64

func key(name string) ed25519.PrivateKey {
	seed := sha256.Sum256([]byte(fmt.Sprintf("baf x509 %s %d", name, serial)))
	return ed25519.NewKeyFromSeed(seed[:])
}

func date(year int) time.Time {
	return time.Date(year, 1, 1, 0, 0, 0, 0, time.UTC)
}

// Issues a certificate for name, signed by parent (self-signed if nil),
// after edit adjusts the template.
func issue(name string, parent *entity, edit func(*x509.Certificate)) *entity {
	serial++
	k := key(name)
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(serial),
		Subject:      pkix.Name{CommonName: name},
		NotBefore:    date(2020),
		NotAfter:     date(2120),
	}
	edit(tmpl)
	signerCert, signerKey := tmpl, k
	if parent != nil {
		signerCert, signerKey = parent.cert, parent.key
	}
	der, err := x509.CreateCertificate(nil, tmpl, signerCert, k.Public(), signerKey)
	if err != nil {
		panic(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		panic(err)
	}
	return &entity{name: name, key: k, cert: cert, der: der}
}

// Signs ECDSA deterministically (RFC 6979), whatever random source
// crypto/x509 passes.
type deterministic struct{ key *ecdsa.PrivateKey }

func (d deterministic) Public() crypto.PublicKey { return &d.key.PublicKey }

func (d deterministic) Sign(_ io.Reader, digest []byte, opts crypto.SignerOpts) ([]byte, error) {
	return d.key.Sign(nil, digest, opts)
}

func ecKey(curve elliptic.Curve, name string) *ecdsa.PrivateKey {
	size := (curve.Params().N.BitLen() + 7) / 8
	seed := sha256.Sum256([]byte("baf x509 ecdsa " + name))
	raw := append(seed[:], seed[:]...)[:size]
	raw[0] &= 0x7f
	k, err := ecdsa.ParseRawPrivateKey(curve, raw)
	if err != nil {
		panic(err)
	}
	return k
}

// Issues an ECDSA certificate; parent nil means self-signed.
func issueECDSA(name string, key *ecdsa.PrivateKey, parent *x509.Certificate, parentKey *ecdsa.PrivateKey, edit func(*x509.Certificate)) (*x509.Certificate, []byte) {
	serial++
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(serial),
		Subject:      pkix.Name{CommonName: name},
		NotBefore:    date(2020),
		NotAfter:     date(2120),
	}
	edit(tmpl)
	if parent == nil {
		parent, parentKey = tmpl, key
	}
	der, err := x509.CreateCertificate(nil, tmpl, parent, &key.PublicKey, deterministic{parentKey})
	if err != nil {
		panic(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		panic(err)
	}
	return cert, der
}

// An RSA key built from primes found in a SHAKE stream seeded with name.
func rsaKey(bits int, name string) *rsa.PrivateKey {
	stream := sha3.NewSHAKE128()
	stream.Write([]byte("baf x509 rsa " + name))
	prime := func(bits int) *big.Int {
		b := make([]byte, (bits+7)/8)
		for {
			stream.Read(b)
			p := new(big.Int).SetBytes(b)
			p.Rsh(p, uint(len(b)*8-bits))
			p.SetBit(p, bits-1, 1)
			p.SetBit(p, bits-2, 1)
			p.SetBit(p, 0, 1)
			if p.ProbablyPrime(32) {
				return p
			}
		}
	}
	for {
		p, q := prime(bits/2), prime(bits/2)
		n := new(big.Int).Mul(p, q)
		phi := new(big.Int).Mul(new(big.Int).Sub(p, big.NewInt(1)), new(big.Int).Sub(q, big.NewInt(1)))
		d := new(big.Int).ModInverse(big.NewInt(65537), phi)
		if n.BitLen() != bits || d == nil {
			continue
		}
		k := &rsa.PrivateKey{PublicKey: rsa.PublicKey{N: n, E: 65537}, D: d, Primes: []*big.Int{p, q}}
		k.Precompute()
		return k
	}
}

// Issues a certificate for key, signed by parentKey (self-signed if parent
// is nil). PKCS #1 v1.5 RSA signatures are deterministic.
func issueWith(name string, key crypto.Signer, parent *x509.Certificate, parentKey crypto.Signer, edit func(*x509.Certificate)) (*x509.Certificate, []byte) {
	serial++
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(serial),
		Subject:      pkix.Name{CommonName: name},
		NotBefore:    date(2020),
		NotAfter:     date(2120),
	}
	edit(tmpl)
	if parent == nil {
		parent, parentKey = tmpl, key
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, parent, key.Public(), parentKey)
	if err != nil {
		panic(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		panic(err)
	}
	return cert, der
}

// An ML-DSA key from a fixed seed.
func mldsaKey(params mldsa.Parameters, name string) *mldsa.PrivateKey {
	seed := sha256.Sum256([]byte("baf x509 mldsa " + name))
	k, err := mldsa.NewPrivateKey(params, seed[:])
	if err != nil {
		panic(err)
	}
	return k
}

// Signs with deterministic ML-DSA, so that certificates do not change
// between runs.
type deterministicMLDSA struct{ key *mldsa.PrivateKey }

func (d deterministicMLDSA) Public() crypto.PublicKey { return d.key.PublicKey() }

func (d deterministicMLDSA) Sign(_ io.Reader, message []byte, _ crypto.SignerOpts) ([]byte, error) {
	return d.key.SignDeterministic(message, nil)
}

// Returns the PKCS #8 encoding OpenSSL writes for an ML-DSA seed in one of
// its output formats: seed-only, priv-only or seed-priv.
func opensslMLDSA(name string, seed []byte, format string) []byte {
	out, err := exec.Command("openssl", "genpkey", "-algorithm", name,
		"-pkeyopt", fmt.Sprintf("hexseed:%x", seed),
		"-provparam", "ml-dsa.output_formats="+format, "-outform", "DER").Output()
	if err != nil {
		panic(err)
	}
	return out
}

func ca(pathLen int) func(*x509.Certificate) {
	return func(t *x509.Certificate) {
		t.IsCA = true
		t.BasicConstraintsValid = true
		t.KeyUsage = x509.KeyUsageCertSign | x509.KeyUsageCRLSign
		t.MaxPathLen = pathLen
		t.MaxPathLenZero = pathLen == 0
	}
}

func leaf(edit func(*x509.Certificate)) func(*x509.Certificate) {
	return func(t *x509.Certificate) {
		t.DNSNames = []string{"example.test", "*.example.test"}
		t.NotBefore = date(2025)
		t.NotAfter = date(2027)
		t.KeyUsage = x509.KeyUsageDigitalSignature
		t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}
		if edit != nil {
			edit(t)
		}
	}
}

func main() {
	if len(os.Args) > 1 && os.Args[1] == "policies" {
		policyCertificates()
		return
	}
	if len(os.Args) > 1 && os.Args[1] == "httptest" {
		httptestCertificate()
		return
	}
	root := issue("Root", nil, ca(-1))
	inter := issue("Intermediate", root, ca(0))
	good := issue("Leaf", inter, leaf(nil))

	notCA := issue("Not a CA", root, func(t *x509.Certificate) {
		t.BasicConstraintsValid = true
		t.KeyUsage = x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign
	})
	underNotCA := issue("Leaf under a non-CA", notCA, leaf(nil))

	deep := issue("Too deep", inter, ca(-1))
	underDeep := issue("Leaf under too deep", deep, leaf(nil))

	clientOnly := issue("Client only", inter, leaf(func(t *x509.Certificate) {
		t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth}
	}))

	critical := issue("Unknown critical", inter, leaf(func(t *x509.Certificate) {
		t.ExtraExtensions = []pkix.Extension{{Id: asn1.ObjectIdentifier{1, 3, 6, 1, 4, 1, 99999, 1}, Critical: true, Value: []byte{5, 0}}}
	}))

	constrained := issue("Constrained", root, func(t *x509.Certificate) {
		ca(-1)(t)
		t.PermittedDNSDomains = []string{"example.test"}
	})
	underConstrained := issue("Leaf under constrained", constrained, leaf(nil))

	badSignature := append([]byte{}, good.der...)
	badSignature[len(badSignature)-1] ^= 1

	// A different root with the same name as Root.
	impostor := issue("Root", nil, ca(-1))

	if len(os.Args) > 1 && os.Args[1] == "tls" {
		tlsLeaf := issue("TLS leaf", inter, leaf(func(t *x509.Certificate) {
			t.NotBefore = date(2020)
			t.NotAfter = date(2120)
		}))
		fmt.Println("// Generated by tools/gen_x509_ed25519_chains.go tls. Do not edit.")
		fmt.Println()
		fmt.Println("// Root → Intermediate → leaf for example.test and *.example.test, valid")
		fmt.Println("// 2020 to 2120, with Ed25519 keys; the leaf key's seed; and a second root")
		fmt.Println("// with the same name and another key.")
		writePEM("tls_chain_root", root.der)
		fmt.Printf("\nconst tls_chain_intermediate str = \"%x\"\n", inter.der)
		fmt.Printf("\nconst tls_chain_leaf str = \"%x\"\n", tlsLeaf.der)
		fmt.Printf("\nconst tls_chain_leaf_seed str = \"%x\"\n", tlsLeaf.key.Seed())
		writePEM("tls_chain_impostor_root", impostor.der)

		// ECDSA leaves under the same intermediate, issued after the rest so
		// that the output above does not change.
		long := leaf(func(t *x509.Certificate) {
			t.NotBefore = date(2020)
			t.NotAfter = date(2120)
		})
		for _, c := range []struct {
			name  string
			curve elliptic.Curve
		}{{"p256", elliptic.P256()}, {"p384", elliptic.P384()}} {
			k := ecKey(c.curve, "tls "+c.name)
			_, der := issueWith("TLS "+c.name+" leaf", k, inter.cert, inter.key, long)
			fmt.Printf("\n// The same chain's intermediate over an ECDSA %s leaf, and its key.\n", c.name)
			fmt.Printf("const tls_chain_%s_leaf str = \"%x\"\n", c.name, der)
			fmt.Printf("\nconst tls_chain_%s_leaf_key str = \"%x\"\n", c.name, k.D.FillBytes(make([]byte, (c.curve.Params().N.BitLen()+7)/8)))
		}

		// An RSA-2048 leaf under the same intermediate, and its PKCS #1 key.
		rk := rsaKey(2048, "tls leaf")
		_, der := issueWith("TLS rsa leaf", rk, inter.cert, inter.key, long)
		fmt.Println("\n// The same chain's intermediate over an RSA-2048 leaf, and its key.")
		fmt.Printf("const tls_chain_rsa_leaf str = \"%x\"\n", der)
		writeBlock("tls_chain_rsa_leaf_key", "RSA PRIVATE KEY", x509.MarshalPKCS1PrivateKey(rk))

		// An Ed25519 leaf for another name, for certificate selection.
		other := issue("TLS other leaf", inter, leaf(func(t *x509.Certificate) {
			t.DNSNames = []string{"other.test"}
			t.NotBefore = date(2020)
			t.NotAfter = date(2120)
		}))
		fmt.Println("\n// The same chain's intermediate over an Ed25519 leaf for other.test, and its")
		fmt.Println("// key's seed.")
		fmt.Printf("const tls_chain_other_leaf str = \"%x\"\n", other.der)
		fmt.Printf("\nconst tls_chain_other_leaf_seed str = \"%x\"\n", other.key.Seed())

		// An all-ML-DSA chain: an ML-DSA-87 root and an ML-DSA-65
		// intermediate over a leaf of each parameter set, for example.test
		// and *.example.test.
		mlRootKey := deterministicMLDSA{mldsaKey(mldsa.MLDSA87(), "tls root")}
		mlRoot, mlRootDER := issueWith("ML-DSA Root", mlRootKey, nil, nil, func(t *x509.Certificate) {
			ca(-1)(t)
			t.NotBefore = date(2020)
			t.NotAfter = date(2120)
		})
		mlInterKey := deterministicMLDSA{mldsaKey(mldsa.MLDSA65(), "tls intermediate")}
		mlInter, mlInterDER := issueWith("ML-DSA Intermediate", mlInterKey, mlRoot, mlRootKey, func(t *x509.Certificate) {
			ca(0)(t)
			t.NotBefore = date(2020)
			t.NotAfter = date(2120)
		})
		fmt.Println("\n// ML-DSA-87 Root → ML-DSA-65 Intermediate → leaves of each ML-DSA")
		fmt.Println("// parameter set for example.test and *.example.test, valid 2020 to 2120,")
		fmt.Println("// with the leaves' seeds.")
		writePEM("tls_mldsa_root", mlRootDER)
		fmt.Printf("\nconst tls_mldsa_intermediate str = \"%x\"\n", mlInterDER)
		for _, c := range []struct {
			name   string
			params mldsa.Parameters
		}{{"44", mldsa.MLDSA44()}, {"65", mldsa.MLDSA65()}, {"87", mldsa.MLDSA87()}} {
			k := mldsaKey(c.params, "tls leaf "+c.name)
			_, der := issueWith("TLS ML-DSA-"+c.name+" leaf", deterministicMLDSA{k}, mlInter, mlInterKey, long)
			fmt.Printf("\nconst tls_mldsa%s_leaf str = \"%x\"\n", c.name, der)
			fmt.Printf("\nconst tls_mldsa%s_leaf_seed str = \"%x\"\n", c.name, k.Bytes())
		}

		// An ML-DSA-65 leaf under the Ed25519 intermediate: post-quantum
		// CertificateVerify, classical chain.
		mixedKey := mldsaKey(mldsa.MLDSA65(), "tls mixed leaf")
		_, mixedDER := issueWith("TLS ML-DSA-65 leaf under Ed25519", deterministicMLDSA{mixedKey}, inter.cert, inter.key, long)
		fmt.Println("\n// The Ed25519 chain's intermediate over an ML-DSA-65 leaf, and its seed.")
		fmt.Printf("const tls_chain_mldsa65_leaf str = \"%x\"\n", mixedDER)
		fmt.Printf("\nconst tls_chain_mldsa65_leaf_seed str = \"%x\"\n", mixedKey.Bytes())

		// Client certificates: an Ed25519 leaf under the Ed25519
		// intermediate and an ML-DSA-44 leaf under the ML-DSA
		// intermediate, both for client authentication only.
		clientLong := func(t *x509.Certificate) {
			long(t)
			t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth}
			t.DNSNames = nil
		}
		edClient := key("tls client")
		_, edClientDER := issueWith("TLS client", edClient, inter.cert, inter.key, clientLong)
		mlClient := mldsaKey(mldsa.MLDSA44(), "tls client")
		_, mlClientDER := issueWith("TLS ML-DSA client", deterministicMLDSA{mlClient}, mlInter, mlInterKey, clientLong)
		fmt.Println("\n// Client certificates, for client authentication only: an Ed25519 leaf")
		fmt.Println("// under the Ed25519 intermediate and an ML-DSA-44 leaf under the ML-DSA")
		fmt.Println("// intermediate, with their seeds.")
		fmt.Printf("const tls_client_leaf str = \"%x\"\n", edClientDER)
		fmt.Printf("\nconst tls_client_leaf_seed str = \"%x\"\n", edClient.Seed())
		fmt.Printf("\nconst tls_mldsa_client_leaf str = \"%x\"\n", mlClientDER)
		fmt.Printf("\nconst tls_mldsa_client_leaf_seed str = \"%x\"\n", mlClient.Bytes())

		// The same signing key as the TLS server leaf, but with a key usage
		// that does not authorize TLS signatures. Either peer must reject it.
		_, badUsageDER := issueWith("TLS leaf without digitalSignature", tlsLeaf.key, inter.cert, inter.key, func(t *x509.Certificate) {
			long(t)
			t.KeyUsage = x509.KeyUsageContentCommitment
			t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth}
		})
		fmt.Println("\n// The server leaf's key, with contentCommitment only and both TLS EKUs.")
		fmt.Printf("const tls_chain_bad_key_usage_leaf str = \"%x\"\n", badUsageDER)

		// An Ed25519 TLS credential whose certificate signature is RSA-PSS.
		pssRootKey := rsaKey(3072, "tls pss root")
		pssRoot, pssRootDER := issueWith("TLS RSA Root", pssRootKey, nil, nil, ca(-1))
		_, pssLeafDER := issueWith("TLS RSA-PSS signed leaf", tlsLeaf.key, pssRoot, pssRootKey, func(t *x509.Certificate) {
			long(t)
			t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth}
			t.SignatureAlgorithm = x509.SHA256WithRSAPSS
		})
		writePEM("tls_pss_root", pssRootDER)
		fmt.Printf("\nconst tls_pss_leaf str = \"%x\"\n", pssLeafDER)
		ncInter := issue("TLS constrained intermediate", root, func(t *x509.Certificate) {
			ca(0)(t)
			t.PermittedDNSDomainsCritical = true
			t.PermittedDNSDomains = []string{"example.test"}
			t.ExcludedDNSDomains = []string{"blocked.example.test"}
		})
		fmt.Printf("\nconst tls_nc_intermediate str = \"%x\"\n", ncInter.der)
		for _, wildcard := range []bool{false, true} {
			name := "good"
			if wildcard {
				name = "bad"
			}
			_, der := issueWith("TLS constrained "+name+" leaf", tlsLeaf.key, ncInter.cert, ncInter.key, func(t *x509.Certificate) {
				long(t)
				t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth}
				t.DNSNames = []string{"www.example.test"}
				if wildcard {
					t.DNSNames = append(t.DNSNames, "*.example.test")
				}
			})
			fmt.Printf("\nconst tls_nc_%s_leaf str = \"%x\"\n", name, der)
		}
		return
	}

	ecRootKey := ecKey(elliptic.P384(), "root")
	ecRoot, ecRootDER := issueECDSA("ECDSA Root", ecRootKey, nil, nil, ca(-1))
	ecInterKey := ecKey(elliptic.P256(), "intermediate")
	ecInter, ecInterDER := issueECDSA("ECDSA Intermediate", ecInterKey, ecRoot, ecRootKey, ca(0))
	_, ecLeafDER := issueECDSA("ECDSA Leaf", ecKey(elliptic.P256(), "leaf"), ecInter, ecInterKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"ecdsa.example.test"}
	})

	// An RSA-3072 root (SHA-384) over an RSA-2048 leaf (SHA-256) and a
	// P-256 leaf (SHA-512).
	rsaRootKey := rsaKey(3072, "root")
	rsaRoot, rsaRootDER := issueWith("RSA Root", rsaRootKey, nil, nil, func(t *x509.Certificate) {
		ca(-1)(t)
		t.SignatureAlgorithm = x509.SHA384WithRSA
	})
	rsaLeafKey := rsaKey(2048, "leaf")
	_, rsaLeafDER := issueWith("RSA Leaf", rsaLeafKey, rsaRoot, rsaRootKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"rsa.example.test"}
		t.SignatureAlgorithm = x509.SHA256WithRSA
	})
	_, ecUnderRSADER := issueWith("ECDSA under RSA", deterministic{ecKey(elliptic.P256(), "under rsa")}, rsaRoot, rsaRootKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"rsa.example.test"}
		t.SignatureAlgorithm = x509.SHA512WithRSA
	})

	fmt.Println("// Generated by tools/gen_x509_ed25519_chains.go. Do not edit.")
	fmt.Println()
	fmt.Println("// Root → Intermediate (path length 0) → Leaf for example.test and")
	fmt.Println("// *.example.test, valid 2025 to 2027 with server authentication; and")
	fmt.Println("// certificates that break one rule each.")
	for _, e := range []struct {
		name string
		der  []byte
	}{
		{"root", root.der},
		{"intermediate", inter.der},
		{"leaf", good.der},
		{"not_ca", notCA.der},
		{"leaf_under_not_ca", underNotCA.der},
		{"too_deep", deep.der},
		{"leaf_under_too_deep", underDeep.der},
		{"client_only", clientOnly.der},
		{"unknown_critical", critical.der},
		{"constrained", constrained.der},
		{"leaf_under_constrained", underConstrained.der},
		{"bad_signature", badSignature},
		{"impostor_root", impostor.der},
		{"ecdsa_root", ecRootDER},
		{"ecdsa_intermediate", ecInterDER},
		{"ecdsa_leaf", ecLeafDER},
		{"rsa_root", rsaRootDER},
		{"rsa_leaf", rsaLeafDER},
		{"ecdsa_under_rsa", ecUnderRSADER},
	} {
		writePEM("chain_"+e.name, e.der)
	}

	// The RSA leaf's private key, as PKCS #1 and as PKCS #8.
	pkcs8, err := x509.MarshalPKCS8PrivateKey(rsaLeafKey)
	if err != nil {
		panic(err)
	}
	writeBlock("chain_rsa_leaf_key_pkcs1", "RSA PRIVATE KEY", x509.MarshalPKCS1PrivateKey(rsaLeafKey))
	writeBlock("chain_rsa_leaf_key_pkcs8", "PRIVATE KEY", pkcs8)

	// An ML-DSA chain, ML-DSA-87 root → ML-DSA-65 intermediate → ML-DSA-44
	// leaf, and chains that mix ML-DSA and Ed25519. Issued last so that the
	// output above does not change.
	mlRootKey := deterministicMLDSA{mldsaKey(mldsa.MLDSA87(), "root")}
	mlRoot, mlRootDER := issueWith("ML-DSA Root", mlRootKey, nil, nil, ca(-1))
	mlInterKey := deterministicMLDSA{mldsaKey(mldsa.MLDSA65(), "intermediate")}
	mlInter, mlInterDER := issueWith("ML-DSA Intermediate", mlInterKey, mlRoot, mlRootKey, ca(0))
	mlLeafKey := mldsaKey(mldsa.MLDSA44(), "leaf")
	_, mlLeafDER := issueWith("ML-DSA Leaf", deterministicMLDSA{mlLeafKey}, mlInter, mlInterKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"mldsa.example.test"}
	})
	// An ML-DSA-65 leaf under the Ed25519 intermediate, and an Ed25519 leaf
	// under the ML-DSA intermediate.
	_, mlUnderEdDER := issueWith("ML-DSA under Ed25519", deterministicMLDSA{mldsaKey(mldsa.MLDSA65(), "under ed25519")}, inter.cert, inter.key, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"mixed.example.test"}
	})
	_, edUnderMLDER := issueWith("Ed25519 under ML-DSA", key("under mldsa"), mlInter, mlInterKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"mixed.example.test"}
	})
	fmt.Println()
	fmt.Println("// ML-DSA-87 Root → ML-DSA-65 Intermediate (path length 0) → ML-DSA-44")
	fmt.Println("// Leaf for mldsa.example.test, valid 2025 to 2027; an ML-DSA-65 leaf under")
	fmt.Println("// the Ed25519 Intermediate and an Ed25519 leaf under the ML-DSA")
	fmt.Println("// Intermediate, both for mixed.example.test.")
	for _, e := range []struct {
		name string
		der  []byte
	}{
		{"mldsa_root", mlRootDER},
		{"mldsa_intermediate", mlInterDER},
		{"mldsa_leaf", mlLeafDER},
		{"mldsa_under_ed25519", mlUnderEdDER},
		{"ed25519_under_mldsa", edUnderMLDER},
	} {
		writePEM("chain_"+e.name, e.der)
	}

	// The ML-DSA leaf's key: its seed, Go's PKCS #8 (seed only), and
	// OpenSSL's in its three output formats.
	mlPKCS8, err := x509.MarshalPKCS8PrivateKey(mlLeafKey)
	if err != nil {
		panic(err)
	}
	fmt.Println("\n// The ML-DSA-44 leaf's seed, and its PKCS #8 encodings: Go's, and")
	fmt.Println("// OpenSSL's with the seed, the expanded key, or both.")
	fmt.Printf("const chain_mldsa_leaf_seed str = \"%x\"\n", mlLeafKey.Bytes())
	writeBlock("chain_mldsa_leaf_key_go", "PRIVATE KEY", mlPKCS8)
	for _, f := range []string{"seed-only", "priv-only", "seed-priv"} {
		writeBlock("chain_mldsa_leaf_key_openssl_"+strings.ReplaceAll(f, "-", "_"), "PRIVATE KEY", opensslMLDSA("ML-DSA-44", mlLeafKey.Bytes(), f))
	}

	// The RSA root signs each leaf using the corresponding TLS PSS scheme.
	for _, tc := range []struct {
		name string
		alg  x509.SignatureAlgorithm
	}{{"sha256", x509.SHA256WithRSAPSS}, {"sha384", x509.SHA384WithRSAPSS}, {"sha512", x509.SHA512WithRSAPSS}} {
		_, der := issueWith("RSA-PSS "+tc.name+" leaf", rsaLeafKey, rsaRoot, rsaRootKey, func(t *x509.Certificate) {
			leaf(nil)(t)
			t.DNSNames = []string{"rsa.example.test"}
			t.SignatureAlgorithm = tc.alg
		})
		writePEM("chain_rsa_pss_"+tc.name+"_leaf", der)
	}

	// An intermediate rotates its key with a self-issued certificate.
	// Both intermediates have pathLenConstraint 0; the renewal is not counted.
	selfIssued := issue("Intermediate", inter, ca(0))
	underSelfIssued := issue("Leaf under self-issued intermediate", selfIssued, leaf(nil))
	writePEM("chain_self_issued", selfIssued.der)
	writePEM("chain_leaf_under_self_issued", underSelfIssued.der)

	// ML-DSA is a signing algorithm. Its certificate may not permit key
	// encipherment or key agreement, even alongside a valid signing usage.
	_, wrongMLUsage := issueWith("ML-DSA with an invalid key usage", deterministicMLDSA{mlLeafKey}, mlInter, mlInterKey, func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"mldsa.example.test"}
		t.KeyUsage |= x509.KeyUsageKeyEncipherment
	})
	writePEM("chain_mldsa_leaf_bad_key_usage", wrongMLUsage)
	nameConstraintFixtures(root, constrained)
}

func nameConstraintFixtures(root, constrained *entity) {
	network := func(cidr string) *net.IPNet {
		_, n, err := net.ParseCIDR(cidr)
		if err != nil {
			panic(err)
		}
		return n
	}
	uri := func(raw string) *url.URL {
		u, err := url.Parse(raw)
		if err != nil {
			panic(err)
		}
		return u
	}
	ncRoot := issue("Name constraints root", nil, func(t *x509.Certificate) {
		ca(-1)(t)
		t.PermittedDNSDomainsCritical = true
		t.PermittedDNSDomains = []string{"example.test"}
		t.ExcludedDNSDomains = []string{"blocked.service.example.test"}
		t.PermittedIPRanges = []*net.IPNet{network("192.0.2.0/24"), network("2001:db8::/32")}
		t.ExcludedIPRanges = []*net.IPNet{network("192.0.2.64/26"), network("2001:db8:bad::/48")}
		t.PermittedEmailAddresses = []string{".example.test"}
		t.ExcludedEmailAddresses = []string{"blocked@service.example.test"}
		t.PermittedURIDomains = []string{".example.test"}
	})
	intermediate := func(t *x509.Certificate) {
		ca(0)(t)
		t.PermittedDNSDomainsCritical = true
		t.PermittedDNSDomains = []string{"service.example.test"}
		t.PermittedEmailAddresses = []string{"service.example.test"}
		t.PermittedURIDomains = []string{"service.example.test"}
		// This SAN is allowed by the parent and outside this CA's own subtree.
		t.DNSNames = []string{"ca.example.test"}
	}
	ncInter := issue("Name constraints intermediate", ncRoot, intermediate)
	goodLeaf := func(t *x509.Certificate) {
		leaf(nil)(t)
		t.DNSNames = []string{"service.example.test", "WWW.Service.Example.Test"}
		t.IPAddresses = []net.IP{net.ParseIP("192.0.2.1"), net.ParseIP("2001:db8::1")}
		t.EmailAddresses = []string{"user@service.example.test"}
		t.URIs = []*url.URL{uri("https://user:pass@Service.Example.Test:8443/path")}
	}
	writePEM("chain_nc_root", ncRoot.der)
	writePEM("chain_nc_intermediate", ncInter.der)
	writePEM("chain_nc_good", issue("Constrained leaf", ncInter, goodLeaf).der)
	for _, tc := range []struct {
		name string
		edit func(*x509.Certificate)
	}{
		{"dns", func(t *x509.Certificate) { t.DNSNames = append(t.DNSNames, "another.example.test") }},
		{"wildcard", func(t *x509.Certificate) { t.DNSNames = append(t.DNSNames, "*.service.example.test") }},
		{"ipv4", func(t *x509.Certificate) { t.IPAddresses = append(t.IPAddresses, net.ParseIP("192.0.2.65")) }},
		{"ipv6", func(t *x509.Certificate) { t.IPAddresses = append(t.IPAddresses, net.ParseIP("2001:db8:bad::1")) }},
		{"email", func(t *x509.Certificate) { t.EmailAddresses = append(t.EmailAddresses, "blocked@service.example.test") }},
		{"uri", func(t *x509.Certificate) { t.URIs = append(t.URIs, uri("https://sub.service.example.test/")) }},
	} {
		cert := issue("Constrained leaf with disallowed "+tc.name, ncInter, func(t *x509.Certificate) {
			goodLeaf(t)
			tc.edit(t)
		})
		writePEM("chain_nc_bad_"+tc.name, cert.der)
	}
	badInter := issue("Name constraints invalid intermediate", ncRoot, func(t *x509.Certificate) {
		intermediate(t)
		t.DNSNames = []string{"outside.example.org"}
	})
	writePEM("chain_nc_bad_intermediate", badInter.der)
	writePEM("chain_nc_under_bad_intermediate", issue("Leaf under invalid intermediate", badInter, goodLeaf).der)
	selfIssued := issue(ncRoot.name, ncRoot, func(t *x509.Certificate) {
		intermediate(t)
		t.DNSNames = []string{"outside.example.org"}
	})
	writePEM("chain_nc_self_issued", selfIssued.der)
	writePEM("chain_nc_under_self_issued", issue("Leaf under self-issued intermediate", selfIssued, goodLeaf).der)

	// Another certificate for the same intermediate key and subject, with
	// incompatible constraints. The valid alternate must still be considered.
	_, alternate := issueWith(constrained.name, constrained.key, root.cert, root.key, func(t *x509.Certificate) {
		ca(-1)(t)
		t.PermittedDNSDomainsCritical = true
		t.PermittedDNSDomains = []string{"other.test"}
	})
	writePEM("chain_nc_alternate_rejected", alternate)
	// The self-issued exception never applies to the target certificate.
	selfIssuedLeaf := issue(ncInter.name, ncInter, func(t *x509.Certificate) {
		goodLeaf(t)
		t.DNSNames = append(t.DNSNames, "outside.example.org")
	})
	writePEM("chain_nc_self_issued_leaf", selfIssuedLeaf.der)
	// The extension is only legal in CA certificates.
	nonCA := issue("Name constraints on a leaf", ncInter, func(t *x509.Certificate) {
		goodLeaf(t)
		t.PermittedDNSDomains = []string{"service.example.test"}
	})
	writePEM("chain_nc_non_ca", nonCA.der)
}

func policyCertificates() {
	policy := func(text string) x509.OID {
		oid, err := x509.ParseOID(text)
		if err != nil {
			panic(err)
		}
		return oid
	}
	a, b, any := policy("1.2.3.4"), policy("1.2.3.5"), policy("2.5.29.32.0")
	root := issue("Policy root", nil, ca(-1))
	inter := issue("Policy CA", root, func(t *x509.Certificate) {
		ca(0)(t)
		t.Policies = []x509.OID{a}
		t.ExtraExtensions = []pkix.Extension{
			{Id: asn1.ObjectIdentifier{2, 5, 29, 36}, Critical: true, Value: []byte{0x30, 3, 0x80, 1, 0}},
			{Id: asn1.ObjectIdentifier{2, 5, 29, 54}, Critical: true, Value: []byte{2, 1, 0}},
			{Id: asn1.ObjectIdentifier{2, 5, 29, 33}, Critical: true, Value: []byte{0x30, 12, 0x30, 10, 6, 3, 42, 3, 4, 6, 3, 42, 3, 5}},
		}
	})
	// Same issuer key and subject, but no mapping to the leaf's policy.
	_, alternate := issueWith(inter.name, inter.key, root.cert, root.key, func(t *x509.Certificate) {
		ca(0)(t)
		t.Policies = []x509.OID{a}
		t.ExtraExtensions = []pkix.Extension{{Id: asn1.ObjectIdentifier{2, 5, 29, 36}, Critical: true, Value: []byte{0x30, 3, 0x80, 1, 0}}}
	})
	fmt.Println("// Generated by tools/gen_x509_ed25519_chains.go policies. Do not edit.")
	writePEM("policy_root", root.der)
	writePEM("policy_inter", inter.der)
	writePEM("policy_alternate", alternate)
	for _, c := range []struct {
		name     string
		policies []x509.OID
	}{{"mapped", []x509.OID{b}}, {"unmapped", []x509.OID{a}}, {"any", []x509.OID{any}}, {"missing", nil}} {
		writePEM("policy_leaf_"+c.name, issue("Policy leaf "+c.name, inter, leaf(func(t *x509.Certificate) {
			t.Policies = c.policies
		})).der)
	}
	writePEM("policy_empty_subject", issue("", inter, leaf(func(t *x509.Certificate) {
		t.Subject = pkix.Name{}
		t.Policies = []x509.OID{b}
	})).der)
}

func writePEM(name string, der []byte) {
	writeBlock(name, "CERTIFICATE", der)
}

func writeBlock(name, label string, der []byte) {
	block := pem.EncodeToMemory(&pem.Block{Type: label, Bytes: der})
	lines := strings.Split(strings.TrimSpace(string(block)), "\n")
	fmt.Printf("\nconst %s str =", name)
	for i, l := range lines {
		sep := " +"
		if i == len(lines)-1 {
			sep = ""
		}
		fmt.Printf("\n\t\"%s\\n\"%s", l, sep)
	}
	fmt.Println()
}

// A P-256 test CA and a server certificate under it for the loopback
// addresses, localhost and example.com, valid 2020 to 2120.
func httptestCertificate() {
	caKey := ecKey(elliptic.P256(), "httptest root")
	caCert, caDER := issueECDSA("Baf httptest CA", caKey, nil, nil, ca(0))
	leafKey := ecKey(elliptic.P256(), "httptest server")
	_, leafDER := issueECDSA("Baf httptest server", leafKey, caCert, caKey, func(t *x509.Certificate) {
		t.DNSNames = []string{"localhost", "example.com", "*.example.com"}
		t.IPAddresses = []net.IP{net.IPv4(127, 0, 0, 1), net.IPv6loopback}
		t.KeyUsage = x509.KeyUsageDigitalSignature
		t.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}
	})
	pkcs8, err := x509.MarshalPKCS8PrivateKey(leafKey)
	if err != nil {
		panic(err)
	}
	fmt.Println("// Generated by tools/gen_x509_ed25519_chains.go httptest. Do not edit.")
	fmt.Println()
	fmt.Println("// The test CA, which TLS servers' certificate chains to; its key is not")
	fmt.Println("// kept. Then that certificate, for 127.0.0.1, ::1, localhost,")
	fmt.Println("// example.com and *.example.com, and its private key.")
	writePEM("test_ca_pem", caDER)
	writeBlock("server_certificate_pem", "CERTIFICATE", leafDER)
	writeBlock("server_key_pem", "PRIVATE KEY", pkcs8)
}
