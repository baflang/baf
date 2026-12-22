package main

import (
	"net"
	"syscall"
)

// Linux's IP_BIND_ADDRESS_NO_PORT, missing from package syscall.
const ipBindAddressNoPort = 24

// Loopback allows about 28k ephemeral ports per source address, so spread
// large connection counts over several 127.0.0.0/8 source addresses.
const connsPerSource = 20_000

// sourceAddr picks the local address for connection i, or nil to let the
// kernel choose when the server is not on IPv4 loopback.
func sourceAddr(server *net.TCPAddr, i int) *net.TCPAddr {
	ip := server.IP.To4()
	if ip == nil || !ip.IsLoopback() {
		return nil
	}
	n := 1 + i/connsPerSource
	return &net.TCPAddr{IP: net.IPv4(127, byte(n>>16), byte(n>>8), byte(n))}
}

// bindAddressNoPort defers choosing the local port of a bound socket to
// connect, which can share a port across destinations and reuse ports that a
// previous run left in TIME_WAIT. bind with port 0 reserves a fresh port
// instead and fails once the range is exhausted.
func bindAddressNoPort(_, _ string, raw syscall.RawConn) error {
	var sockErr error
	err := raw.Control(func(fd uintptr) {
		sockErr = syscall.SetsockoptInt(int(fd), syscall.IPPROTO_IP, ipBindAddressNoPort, 1)
	})
	if err != nil {
		return err
	}
	return sockErr
}
