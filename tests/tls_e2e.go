package main

import (
	"encoding/pem"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
)

func main() {
	if len(os.Args) != 3 {
		log.Fatal("usage: tls_e2e <baf> <client.baf>")
	}
	if err := run(os.Args[1], os.Args[2]); err != nil {
		log.Fatal(err)
	}
}

func run(baf, client string) error {
	server := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Length", "8")
		_, _ = io.WriteString(w, "verified")
	}))
	defer server.Close()

	dir, err := os.MkdirTemp("", "baf-tls-e2e-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)

	ca := filepath.Join(dir, "ca.pem")
	block := &pem.Block{Type: "CERTIFICATE", Bytes: server.Certificate().Raw}
	if err := os.WriteFile(ca, pem.EncodeToMemory(block), 0600); err != nil {
		return err
	}

	for _, mode := range []string{"--debug", "--optimized"} {
		binary := filepath.Join(dir, "client")
		build := exec.Command(baf, "build", client, mode, "-o", binary)
		if output, err := build.CombinedOutput(); err != nil {
			return fmt.Errorf("%s build: %w\n%s", mode, err, output)
		}
		check := exec.Command(binary, server.URL, ca)
		check.Env = []string{"PATH="}
		if output, err := check.CombinedOutput(); err != nil {
			return fmt.Errorf("%s TLS client: %w\n%s", mode, err, output)
		}
	}
	return nil
}
