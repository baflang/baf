package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"strings"
	"time"
)

func main() {
	if len(os.Args) != 6 {
		os.Exit(2)
	}
	fd, err := strconv.Atoi(os.Args[1])
	if err != nil || fd < 3 {
		os.Exit(2)
	}
	file := os.NewFile(uintptr(fd), "baf-network")
	conn, err := net.FileConn(file)
	file.Close()
	if err != nil {
		os.Exit(2)
	}
	defer conn.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	switch os.Args[2] {
	case "lookup":
		ips, err := net.DefaultResolver.LookupIPAddr(ctx, os.Args[3])
		if err != nil {
			fail(conn, err)
			return
		}
		var reply strings.Builder
		if err := writeStatus(conn, "OK"); err != nil {
			return
		}
		for _, ip := range ips {
			fmt.Fprintln(&reply, ip.String())
		}
		io.WriteString(conn, reply.String())
	case "tls":
		openTLS(ctx, conn, os.Args[3], os.Args[4], os.Args[5])
	}
}

func fail(conn net.Conn, err error) {
	_ = writeStatus(conn, "ERR "+err.Error())
}

func writeStatus(conn net.Conn, status string) error {
	if len(status) > 8192 {
		status = status[:8192]
	}
	frame := make([]byte, 2, 2+len(status))
	binary.BigEndian.PutUint16(frame, uint16(len(status)))
	frame = append(frame, status...)
	_, err := conn.Write(frame)
	return err
}

func openTLS(ctx context.Context, local net.Conn, address, serverName, caFile string) {
	config := &tls.Config{
		ServerName: serverName,
		MinVersion: tls.VersionTLS12,
	}
	if caFile != "" {
		pem, err := os.ReadFile(caFile)
		if err != nil {
			fail(local, err)
			return
		}
		config.RootCAs = x509.NewCertPool()
		if !config.RootCAs.AppendCertsFromPEM(pem) {
			fail(local, errors.New("CA file contains no certificates"))
			return
		}
	}
	dialer := &tls.Dialer{Config: config}
	remote, err := dialer.DialContext(ctx, "tcp", address)
	if err != nil {
		fail(local, err)
		return
	}
	defer remote.Close()

	if err := writeStatus(local, fmt.Sprintf("OK %s %s", remote.LocalAddr(), remote.RemoteAddr())); err != nil {
		return
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		_, _ = io.Copy(remote, local)
		_ = remote.Close()
	}()
	_, _ = io.Copy(local, remote)
	_ = local.(*net.UnixConn).CloseWrite()
	local.Close()
	<-done
}
