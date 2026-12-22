package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/rand"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/coder/websocket"
)

type Result struct {
	Mode      string  `json:"mode"`
	Size      int     `json:"size"`
	Clients   int     `json:"clients"`
	Seconds   float64 `json:"seconds"`
	Ops       int64   `json:"ops"`
	OpsPerSec float64 `json:"ops_per_sec"`
	MBPerSec  float64 `json:"mb_per_sec"`
	P50Us     float64 `json:"p50_us"`
	P999Us    float64 `json:"p999_us"`
}

func dialRaw(addr string) (net.Conn, *bufio.Reader, error) {
	conn, err := net.Dial("tcp4", addr)
	if err != nil {
		return nil, nil, err
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}
	var keyBytes [16]byte
	_, _ = rand.Read(keyBytes[:])
	key := base64.StdEncoding.EncodeToString(keyBytes[:])
	req := "GET / HTTP/1.1\r\nHost: " + addr + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\n\r\n"
	if _, err := io.WriteString(conn, req); err != nil {
		conn.Close()
		return nil, nil, err
	}
	br := bufio.NewReaderSize(conn, 65536)
	status, err := br.ReadString('\n')
	if err != nil {
		conn.Close()
		return nil, nil, err
	}
	if !strings.HasPrefix(status, "HTTP/1.1 101") {
		conn.Close()
		return nil, nil, fmt.Errorf("unexpected status: %q", status)
	}
	for {
		line, err := br.ReadString('\n')
		if err != nil {
			conn.Close()
			return nil, nil, err
		}
		if line == "\r\n" {
			break
		}
	}
	return conn, br, nil
}

func buildMaskedFrame(buf []byte, opcode byte, payload []byte, mask [4]byte) []byte {
	buf = buf[:0]
	buf = append(buf, 0x80|opcode)
	n := len(payload)
	switch {
	case n <= 125:
		buf = append(buf, 0x80|byte(n))
	case n <= 65535:
		buf = append(buf, 0x80|126, byte(n>>8), byte(n))
	default:
		var lenBuf [8]byte
		binary.BigEndian.PutUint64(lenBuf[:], uint64(n))
		buf = append(buf, 0x80|127)
		buf = append(buf, lenBuf[:]...)
	}
	buf = append(buf, mask[0], mask[1], mask[2], mask[3])
	start := len(buf)
	buf = append(buf, payload...)
	for i := 0; i < n; i++ {
		buf[start+i] ^= mask[i&3]
	}
	return buf
}

func readServerFrame(br *bufio.Reader, dst []byte) (byte, []byte, error) {
	var hdr [2]byte
	if _, err := io.ReadFull(br, hdr[:]); err != nil {
		return 0, nil, err
	}
	op := hdr[0] & 0x0f
	n := int64(hdr[1] & 0x7f)
	if n == 126 {
		var ext [2]byte
		if _, err := io.ReadFull(br, ext[:]); err != nil {
			return 0, nil, err
		}
		n = int64(binary.BigEndian.Uint16(ext[:]))
	} else if n == 127 {
		var ext [8]byte
		if _, err := io.ReadFull(br, ext[:]); err != nil {
			return 0, nil, err
		}
		n = int64(binary.BigEndian.Uint64(ext[:]))
	}
	if int64(cap(dst)) < n {
		dst = make([]byte, n)
	}
	dst = dst[:n]
	if _, err := io.ReadFull(br, dst); err != nil {
		return 0, nil, err
	}
	return op, dst, nil
}

func makePayload(size int) []byte {
	p := make([]byte, size)
	for i := range p {
		p[i] = byte((i*31 + 17) & 0xff)
	}
	return p
}

func runEcho(addr string, size, clients int, duration time.Duration) Result {
	payload := makePayload(size)
	mask := [4]byte{0xaa, 0xbb, 0xcc, 0xdd}
	frame := buildMaskedFrame(nil, 2, payload, mask)

	type connPair struct {
		conn net.Conn
		br   *bufio.Reader
	}
	conns := make([]connPair, clients)
	for i := range conns {
		c, br, err := dialRaw(addr)
		if err != nil {
			log.Fatalf("dial %d: %v", i, err)
		}
		conns[i] = connPair{c, br}
		// Warm up & verify echo.
		if _, err := c.Write(frame); err != nil {
			log.Fatalf("warmup write %d: %v", i, err)
		}
		op, got, err := readServerFrame(br, make([]byte, size))
		if err != nil || op != 2 || !bytes.Equal(got, payload) {
			log.Fatalf("warmup echo mismatch on %d: op=%d err=%v len=%d", i, op, err, len(got))
		}
	}

	var stop atomic.Bool
	var totalOps atomic.Int64
	samples := make([][]int64, clients)
	var wg sync.WaitGroup
	start := time.Now()
	end := start.Add(duration)
	for i := 0; i < clients; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			c, br := conns[idx].conn, conns[idx].br
			recv := make([]byte, size)
			var local []int64
			var ops int64
			for !stop.Load() {
				t0 := time.Now()
				if _, err := c.Write(frame); err != nil {
					if stop.Load() {
						break
					}
					log.Fatalf("write %d: %v", idx, err)
				}
				op, got, err := readServerFrame(br, recv)
				if err != nil {
					if stop.Load() {
						break
					}
					log.Fatalf("read %d: %v", idx, err)
				}
				if op != 2 || len(got) != size {
					log.Fatalf("bad frame: op=%d len=%d want=%d", op, len(got), size)
				}
				dt := time.Since(t0).Nanoseconds()
				if len(local) < 100000 {
					local = append(local, dt)
				}
				ops++
			}
			totalOps.Add(ops)
			samples[idx] = local
		}(i)
	}
	time.Sleep(time.Until(end))
	stop.Store(true)
	wg.Wait()
	elapsed := time.Since(start).Seconds()
	for _, cp := range conns {
		_ = cp.conn.Close()
	}
	return summarize("echo", size, clients, elapsed, totalOps.Load(), samples)
}

func runUpgrade(addr string, size, clients int, duration time.Duration) Result {
	payload := makePayload(size)
	mask := [4]byte{0x11, 0x22, 0x33, 0x44}
	frame := buildMaskedFrame(nil, 2, payload, mask)
	closeFrame := buildMaskedFrame(nil, 8, []byte{0x03, 0xe8}, mask)

	var stop atomic.Bool
	var totalOps atomic.Int64
	samples := make([][]int64, clients)
	var wg sync.WaitGroup
	start := time.Now()
	end := start.Add(duration)
	for i := 0; i < clients; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			recv := make([]byte, size)
			var local []int64
			var ops int64
			for !stop.Load() {
				t0 := time.Now()
				c, br, err := dialRaw(addr)
				if err != nil {
					if stop.Load() {
						break
					}
					log.Fatalf("upgrade dial %d: %v", idx, err)
				}
				if _, err := c.Write(frame); err != nil {
					c.Close()
					log.Fatalf("upgrade write %d: %v", idx, err)
				}
				op, got, err := readServerFrame(br, recv)
				if err != nil || op != 2 || len(got) != size {
					c.Close()
					log.Fatalf("upgrade read %d: op=%d len=%d err=%v", idx, op, len(got), err)
				}
				_, _ = c.Write(closeFrame)
				_ = c.Close()
				dt := time.Since(t0).Nanoseconds()
				if len(local) < 50000 {
					local = append(local, dt)
				}
				ops++
			}
			totalOps.Add(ops)
			samples[idx] = local
		}(i)
	}
	time.Sleep(time.Until(end))
	stop.Store(true)
	wg.Wait()
	elapsed := time.Since(start).Seconds()
	return summarize("upgrade", size, clients, elapsed, totalOps.Load(), samples)
}

func runCompressedEcho(addr string, size, clients int, duration time.Duration) Result {
	unit := "the quick brown fox jumps over the lazy dog 0123456789 "
	payload := []byte(strings.Repeat(unit, (size/len(unit))+1)[:size])
	ctx := context.Background()
	conns := make([]*websocket.Conn, clients)
	for i := range conns {
		c, _, err := websocket.Dial(ctx, "ws://"+addr+"/", &websocket.DialOptions{
			CompressionMode: websocket.CompressionContextTakeover,
		})
		if err != nil {
			log.Fatalf("compressed dial %d: %v", i, err)
		}
		c.SetReadLimit(32 << 20)
		conns[i] = c
		if err := c.Write(ctx, websocket.MessageText, payload); err != nil {
			log.Fatalf("compressed warmup write: %v", err)
		}
		mt, got, err := c.Read(ctx)
		if err != nil || mt != websocket.MessageText || !bytes.Equal(got, payload) {
			log.Fatalf("compressed warmup mismatch: mt=%v len=%d err=%v", mt, len(got), err)
		}
	}

	var stop atomic.Bool
	var totalOps atomic.Int64
	samples := make([][]int64, clients)
	var wg sync.WaitGroup
	start := time.Now()
	end := start.Add(duration)
	for i := 0; i < clients; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			c := conns[idx]
			var local []int64
			var ops int64
			for !stop.Load() {
				t0 := time.Now()
				if err := c.Write(ctx, websocket.MessageText, payload); err != nil {
					if stop.Load() {
						break
					}
					log.Fatalf("compressed write: %v", err)
				}
				mt, got, err := c.Read(ctx)
				if err != nil {
					if stop.Load() {
						break
					}
					log.Fatalf("compressed read: %v", err)
				}
				if mt != websocket.MessageText || len(got) != size {
					log.Fatalf("compressed mismatch: mt=%v len=%d", mt, len(got))
				}
				dt := time.Since(t0).Nanoseconds()
				if len(local) < 50000 {
					local = append(local, dt)
				}
				ops++
			}
			totalOps.Add(ops)
			samples[idx] = local
		}(i)
	}
	time.Sleep(time.Until(end))
	stop.Store(true)
	wg.Wait()
	elapsed := time.Since(start).Seconds()
	for _, c := range conns {
		_ = c.CloseNow()
	}
	return summarize("compressed", size, clients, elapsed, totalOps.Load(), samples)
}

func summarize(mode string, size, clients int, elapsed float64, ops int64, samples [][]int64) Result {
	var all []int64
	for _, s := range samples {
		all = append(all, s...)
	}
	slices.Sort(all)
	p50 := 0.0
	p999 := 0.0
	if len(all) > 0 {
		p50 = float64(all[len(all)/2]) / 1e3
		idx := (len(all)*999 + 999) / 1000 - 1
		if idx >= len(all) {
			idx = len(all) - 1
		}
		p999 = float64(all[idx]) / 1e3
	}
	opsPerSec := float64(ops) / elapsed
	mbPerSec := (float64(ops) * float64(size) * 2.0) / (elapsed * 1024 * 1024)
	return Result{
		Mode:      mode,
		Size:      size,
		Clients:   clients,
		Seconds:   elapsed,
		Ops:       ops,
		OpsPerSec: opsPerSec,
		MBPerSec:  mbPerSec,
		P50Us:     p50,
		P999Us:    p999,
	}
}

func main() {
	addr := flag.String("addr", "", "server host:port")
	mode := flag.String("mode", "echo", "echo, upgrade, or compressed")
	size := flag.Int("size", 64, "message size in bytes")
	clients := flag.Int("clients", 16, "concurrent clients")
	duration := flag.Duration("duration", 5*time.Second, "measurement duration")
	flag.Parse()
	if *addr == "" {
		log.Fatal("--addr is required")
	}
	var res Result
	switch *mode {
	case "echo":
		res = runEcho(*addr, *size, *clients, *duration)
	case "upgrade":
		res = runUpgrade(*addr, *size, *clients, *duration)
	case "compressed":
		res = runCompressedEcho(*addr, *size, *clients, *duration)
	default:
		log.Fatalf("unknown mode: %s", *mode)
	}
	_ = json.NewEncoder(io.Discard)
	out, _ := json.Marshal(res)
	fmt.Println(string(out))
}
