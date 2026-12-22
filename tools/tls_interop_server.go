// A TLS 1.3 echo server built on Go's crypto/tls, for the interoperability
// tests in std/net/tls/interop.test.baf.
//
// It listens on the -addr address and echoes each connection's data back
// until the client sends close_notify, then sends its own close_notify.
// It exits when standard input closes. The certificate is a fresh
// self-signed ECDSA P-256 one, or with -chain, a fresh leaf for
// interop.test under an intermediate and a root, whose certificate is
// written in PEM to the -root-file before the server listens. -chain
// ed25519 and rsa use Ed25519 or RSA-2048 keys throughout; p256 and p384
// use a P-384 root and a P-256 intermediate over a leaf on the named
// curve; mldsa44, mldsa65 and mldsa87 use ML-DSA keys of that parameter
// set throughout.
//
// With -client-ca, the server requires a client certificate that leads
// to a root in that PEM file.
//
// With -connect, it is a client instead: it connects to a TLS echo server
// at that address, verifies its certificate for -server-name against the
// roots in -root-file, sends -size bytes, closes its writing side, checks
// that the same bytes come back, and prints the negotiated group, cipher
// suite and ALPN protocol. With -cert and -key, PEM files of a chain and
// its PKCS #8 key, it presents that chain when the server asks.
//
// Run the tests with tools/tls_interop.sh, which builds this server.
//
//go:build ignore

package main

import (
	"bufio"
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/mldsa"
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"os"
	"strings"
	"time"
)

func main() {
	addr := flag.String("addr", "127.0.0.1:0", "address to listen on")
	groups := flag.String("groups", "", "comma-separated groups to accept, most preferred first (X25519MLKEM768, X25519, P256, P384)")
	alpn := flag.String("alpn", "", "comma-separated application protocols")
	clientAuth := flag.Bool("request-client-cert", false, "send a CertificateRequest")
	chainKind := flag.String("chain", "", "serve a chain of ed25519, rsa, p256, p384, mldsa44, mldsa65 or mldsa87 keys")
	rootFile := flag.String("root-file", "", "with -chain, the file to write the root certificate to; with -connect, the roots to trust")
	connect := flag.String("connect", "", "run as a client of the echo server at this address")
	serverName := flag.String("server-name", "", "with -connect, the name to verify")
	size := flag.Int("size", 100000, "with -connect, the bytes to echo")
	clientCA := flag.String("client-ca", "", "require client certificates that verify against the roots in this file")
	certFile := flag.String("cert", "", "with -connect, the certificate chain to present")
	keyFile := flag.String("key", "", "with -connect, the key of -cert")
	resume := flag.Bool("resume", false, "with -connect, connect twice with a session cache and verify resumption on the second connection")
	flag.Parse()

	if *connect != "" {
		var clientCerts []tls.Certificate
		if *certFile != "" {
			cert, err := tls.LoadX509KeyPair(*certFile, *keyFile)
			if err != nil {
				log.Fatal(err)
			}
			clientCerts = []tls.Certificate{cert}
		}
		runClient(*connect, *serverName, *rootFile, *groups, *alpn, *size, clientCerts, *resume)
		return
	}

	var certificate tls.Certificate
	if *chainKind != "" {
		certificate = newChain(*chainKind, *rootFile)
	} else {
		certificate = ecdsaCertificate()
	}
	config := &tls.Config{
		MinVersion:   tls.VersionTLS13,
		Certificates: []tls.Certificate{certificate},
	}

	if *groups != "" {
		config.CurvePreferences = parseGroups(*groups)
	}
	if *alpn != "" {
		config.NextProtos = strings.Split(*alpn, ",")
	}
	if *clientAuth {
		config.ClientAuth = tls.RequestClientCert
	}
	if *clientCA != "" {
		data, err := os.ReadFile(*clientCA)
		if err != nil {
			log.Fatal(err)
		}
		config.ClientCAs = x509.NewCertPool()
		if !config.ClientCAs.AppendCertsFromPEM(data) {
			log.Fatal("no client roots")
		}
		config.ClientAuth = tls.RequireAndVerifyClientCert
	}

	ln, err := tls.Listen("tcp", *addr, config)
	if err != nil {
		log.Fatal(err)
	}

	go func() {
		_, _ = io.Copy(io.Discard, bufio.NewReader(os.Stdin))
		os.Exit(0)
	}()

	for {
		conn, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		go serve(conn.(*tls.Conn))
	}
}

func parseGroups(list string) []tls.CurveID {
	var ids []tls.CurveID
	for _, name := range strings.Split(list, ",") {
		switch name {
		case "X25519MLKEM768":
			ids = append(ids, tls.X25519MLKEM768)
		case "X25519":
			ids = append(ids, tls.X25519)
		case "P256":
			ids = append(ids, tls.CurveP256)
		case "P384":
			ids = append(ids, tls.CurveP384)
		default:
			log.Fatalf("unknown group %q", name)
		}
	}
	return ids
}

func runClient(addr, serverName, rootFile, groups, alpn string, size int, certs []tls.Certificate, resume bool) {
	roots := x509.NewCertPool()
	data, err := os.ReadFile(rootFile)
	if err != nil {
		log.Fatal(err)
	}
	if !roots.AppendCertsFromPEM(data) {
		log.Fatal("no roots")
	}
	config := &tls.Config{ServerName: serverName, RootCAs: roots, MinVersion: tls.VersionTLS13, Certificates: certs}
	if groups != "" {
		config.CurvePreferences = parseGroups(groups)
	}
	if alpn != "" {
		config.NextProtos = strings.Split(alpn, ",")
	}
	attempts := 1
	if resume {
		config.ClientSessionCache = tls.NewLRUClientSessionCache(16)
		attempts = 2
	}
	var last tls.ConnectionState
	for i := 0; i < attempts; i++ {
		conn, err := tls.Dial("tcp", addr, config)
		if err != nil {
			log.Fatal(err)
		}
		sent := make([]byte, size)
		for j := range sent {
			sent[j] = byte(j*7 + j/251)
		}
		go func() {
			if _, err := conn.Write(sent); err != nil {
				log.Fatal(err)
			}
			if err := conn.CloseWrite(); err != nil {
				log.Fatal(err)
			}
		}()
		got, err := io.ReadAll(conn)
		if err != nil {
			log.Fatal(err)
		}
		if string(got) != string(sent) {
			log.Fatalf("echoed %d bytes that differ from the %d sent", len(got), len(sent))
		}
		last = conn.ConnectionState()
		_ = conn.Close()
	}
	fmt.Printf("group=%s suite=%s alpn=%s resumed=%t\n", last.CurveID, tls.CipherSuiteName(last.CipherSuite), last.NegotiatedProtocol, last.DidResume)
}

func ecdsaCertificate() tls.Certificate {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		log.Fatal(err)
	}
	template := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "interop.test"},
		DNSNames:     []string{"interop.test"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		log.Fatal(err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

// Issues root → intermediate → leaf with fresh keys of the given kind,
// writes the root to rootFile, and returns the leaf with the intermediate.
func newChain(kind, rootFile string) tls.Certificate {
	newKey := func(curve elliptic.Curve) crypto.Signer {
		switch kind {
		case "ed25519":
			_, key, err := ed25519.GenerateKey(rand.Reader)
			if err != nil {
				log.Fatal(err)
			}
			return key
		case "mldsa44", "mldsa65", "mldsa87":
			params := map[string]mldsa.Parameters{"mldsa44": mldsa.MLDSA44(), "mldsa65": mldsa.MLDSA65(), "mldsa87": mldsa.MLDSA87()}[kind]
			key, err := mldsa.GenerateKey(params)
			if err != nil {
				log.Fatal(err)
			}
			return key
		case "rsa":
			key, err := rsa.GenerateKey(rand.Reader, 2048)
			if err != nil {
				log.Fatal(err)
			}
			return key
		}
		key, err := ecdsa.GenerateKey(curve, rand.Reader)
		if err != nil {
			log.Fatal(err)
		}
		return key
	}
	leafCurve := elliptic.P256()
	switch kind {
	case "ed25519", "rsa", "p256", "mldsa44", "mldsa65", "mldsa87":
	case "p384":
		leafCurve = elliptic.P384()
	default:
		log.Fatalf("unknown chain %q", kind)
	}
	issue := func(serial int64, name string, ca bool, key crypto.Signer, parent *x509.Certificate, parentKey crypto.Signer) *x509.Certificate {
		template := &x509.Certificate{
			SerialNumber: big.NewInt(serial),
			Subject:      pkix.Name{CommonName: name},
			NotBefore:    time.Now().Add(-time.Hour),
			NotAfter:     time.Now().Add(time.Hour),
		}
		if ca {
			template.IsCA = true
			template.BasicConstraintsValid = true
			template.KeyUsage = x509.KeyUsageCertSign
		} else {
			template.DNSNames = []string{"interop.test"}
			template.KeyUsage = x509.KeyUsageDigitalSignature
			template.ExtKeyUsage = []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}
		}
		if parent == nil {
			parent, parentKey = template, key
		}
		der, err := x509.CreateCertificate(rand.Reader, template, parent, key.Public(), parentKey)
		if err != nil {
			log.Fatal(err)
		}
		cert, err := x509.ParseCertificate(der)
		if err != nil {
			log.Fatal(err)
		}
		return cert
	}
	rootKey := newKey(elliptic.P384())
	root := issue(1, "Interop Root", true, rootKey, nil, nil)
	intermediateKey := newKey(elliptic.P256())
	intermediate := issue(2, "Interop Intermediate", true, intermediateKey, root, rootKey)
	leafKey := newKey(leafCurve)
	leaf := issue(3, "interop.test", false, leafKey, intermediate, intermediateKey)
	block := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: root.Raw})
	if err := os.WriteFile(rootFile, block, 0o600); err != nil {
		log.Fatal(err)
	}
	return tls.Certificate{Certificate: [][]byte{leaf.Raw, intermediate.Raw}, PrivateKey: leafKey}
}

func serve(conn *tls.Conn) {
	defer conn.Close()
	if err := conn.Handshake(); err != nil {
		// The tests probe the port with connections that send nothing.
		if !errors.Is(err, io.EOF) {
			fmt.Fprintf(os.Stderr, "handshake: %v\n", err)
		}
		return
	}
	if _, err := io.Copy(conn, conn); err != nil {
		fmt.Fprintf(os.Stderr, "echo: %v\n", err)
		return
	}
	_ = conn.CloseWrite()
}
