//go:build !linux

package main

import (
	"net"
	"syscall"
)

const connsPerSource = 20_000

// Other systems typically configure only 127.0.0.1 on loopback, so leave the
// source address to the kernel.
func sourceAddr(*net.TCPAddr, int) *net.TCPAddr { return nil }

func bindAddressNoPort(string, string, syscall.RawConn) error { return nil }
