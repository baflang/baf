package main

import (
	"bufio"
	"fmt"
	"math"
	"net"
	"runtime"
	"runtime/debug"
	"slices"
	"sync"
	"sync/atomic"
	"time"
)

// Connection attempts in flight while opening connections. The servers listen
// with a 4096 backlog, so this stays well clear of dropped SYNs and their
// one-second retransmits.
const dialWorkers = 128

// A small read buffer keeps the load generator's own memory modest at 100k
// connections. Responses here are under 200 bytes.
const idleReadBuffer = 512

// Collect during the measurement window only if the load generator's heap
// passes this size.
const clientMemoryLimit = 4 << 30

type openLoopMeasurement struct {
	RequestsPerSecond float64 `json:"requests_per_second"`
	latencyMeasurement
	P99MS         float64 `json:"p99_ms"`
	MaxMS         float64 `json:"max_ms"`
	SendLagP999MS float64 `json:"send_lag_p999_ms"`
}

// openConns opens and verifies count keep-alive connections in parallel.
func openConns(address string, count int, request loadRequest) ([]*loadConn, error) {
	server, err := net.ResolveTCPAddr("tcp4", address)
	if err != nil {
		return nil, err
	}
	conns := make([]*loadConn, count)
	var next atomic.Int64
	var failed atomic.Bool
	errs := make([]error, dialWorkers)
	var workers sync.WaitGroup
	for w := range min(dialWorkers, count) {
		workers.Go(func() {
			for !failed.Load() {
				i := int(next.Add(1) - 1)
				if i >= count {
					return
				}
				dialer := net.Dialer{Timeout: requestTimeout}
				if local := sourceAddr(server, i); local != nil {
					dialer.LocalAddr = local
					dialer.Control = bindAddressNoPort
				}
				conn, err := dialer.Dial("tcp4", address)
				if err != nil {
					errs[w] = fmt.Errorf("client %d connecting: %w", i+1, err)
					failed.Store(true)
					return
				}
				lc := &loadConn{conn, bufio.NewReaderSize(conn, idleReadBuffer), make([]byte, 64)}
				conns[i] = lc
				if err := conn.SetDeadline(time.Now().Add(requestTimeout)); err != nil {
					errs[w] = err
					failed.Store(true)
					return
				}
				if err := request.check(lc); err != nil {
					errs[w] = fmt.Errorf("client %d verifying GET /: %w", i+1, err)
					failed.Store(true)
					return
				}
			}
		})
	}
	workers.Wait()
	for _, err := range errs {
		if err != nil {
			closeConns(conns)
			return nil, err
		}
	}
	return conns, nil
}

// closeConns resets the connections instead of closing them gracefully, so
// they leave no TIME_WAIT sockets and the firewall's connection tracking, which
// also covers loopback, drops them after seconds rather than minutes. Otherwise
// back-to-back runs at 100k connections can fill the tracking table, and the
// kernel then drops new SYNs.
func closeConns(conns []*loadConn) {
	for _, conn := range conns {
		if conn == nil {
			continue
		}
		if tcp, ok := conn.Conn.(*net.TCPConn); ok {
			tcp.SetLinger(0)
		}
		conn.Close()
	}
}

// measureOpenLoop holds count keep-alive connections and sends rate requests
// per second across them for duration. Connection i sends at
// start + (i + k*count)/rate for k = 0, 1, ..., so every connection sends once
// per count/rate seconds and arrivals are evenly spaced. Latency runs from the
// scheduled send time, so a slow response or a late client wakeup counts
// against the request rather than silently delaying the next one. phase is
// called with "connected" once every connection is open and verified, and with
// "measured" after the last response, before any connection closes.
func measureOpenLoop(
	address string, count int, rate float64, duration time.Duration, phase func(string) error,
) (openLoopMeasurement, error) {
	request, err := prepareRequest(address, hello)
	if err != nil {
		return openLoopMeasurement{}, err
	}
	conns, err := openConns(address, count, request)
	if err != nil {
		return openLoopMeasurement{}, err
	}
	defer closeConns(conns)
	if err := verifyErrors(address, conns[0]); err != nil {
		return openLoopMeasurement{}, err
	}
	if err := phase("connected"); err != nil {
		return openLoopMeasurement{}, err
	}
	// The client's own collections delay its scheduled sends by tens of
	// milliseconds at 100k connections, which would read as server tail
	// latency. Collect the setup garbage now and leave the window to the
	// memory limit.
	runtime.GC()
	defer debug.SetGCPercent(debug.SetGCPercent(-1))
	defer debug.SetMemoryLimit(debug.SetMemoryLimit(clientMemoryLimit))

	type workerResult struct {
		latencies, lags []time.Duration
		inWindow        int
		err             error
	}
	results := make([]workerResult, count)
	interval := time.Duration(float64(count) / rate * float64(time.Second))
	perConn := int(duration/interval) + 1
	// Give every goroutine time to start before the first scheduled send.
	start := time.Now().Add(100 * time.Millisecond)
	deadline := start.Add(duration)
	var workers sync.WaitGroup
	for i, conn := range conns {
		workers.Go(func() {
			result := &results[i]
			result.latencies = make([]time.Duration, 0, perConn)
			result.lags = make([]time.Duration, 0, perConn)
			scheduled := start.Add(time.Duration(float64(i) / rate * float64(time.Second)))
			for ; scheduled.Before(deadline); scheduled = scheduled.Add(interval) {
				time.Sleep(time.Until(scheduled))
				sent := time.Now()
				if err := conn.SetDeadline(sent.Add(requestTimeout)); err != nil {
					result.err = err
					return
				}
				if err := request.check(conn); err != nil {
					result.err = err
					return
				}
				finished := time.Now()
				if finished.Before(deadline) {
					result.inWindow++
				}
				result.latencies = append(result.latencies, finished.Sub(scheduled))
				result.lags = append(result.lags, sent.Sub(scheduled))
			}
		})
	}
	workers.Wait()

	total, inWindow := 0, 0
	for i, result := range results {
		if result.err != nil {
			return openLoopMeasurement{}, fmt.Errorf("client %d during measurement: %w", i+1, result.err)
		}
		total += len(result.latencies)
		inWindow += result.inWindow
	}
	if total == 0 {
		return openLoopMeasurement{}, fmt.Errorf("no requests scheduled in %s", duration)
	}
	if err := phase("measured"); err != nil {
		return openLoopMeasurement{}, err
	}
	latencies := make([]time.Duration, 0, total)
	lags := make([]time.Duration, 0, total)
	for _, result := range results {
		latencies = append(latencies, result.latencies...)
		lags = append(lags, result.lags...)
	}
	summary := summarizeLatencies(latencies) // sorts latencies
	slices.Sort(lags)
	return openLoopMeasurement{
		RequestsPerSecond:  float64(inWindow) / duration.Seconds(),
		latencyMeasurement: summary,
		P99MS:              milliseconds(nearestRank(latencies, 0.99)),
		MaxMS:              milliseconds(latencies[len(latencies)-1]),
		SendLagP999MS:      milliseconds(nearestRank(lags, 0.999)),
	}, nil
}

// nearestRank returns the q quantile of sorted samples.
func nearestRank(sorted []time.Duration, q float64) time.Duration {
	rank := int(math.Ceil(float64(len(sorted)) * q))
	return sorted[max(rank, 1)-1]
}

func milliseconds(d time.Duration) float64 {
	return float64(d) / float64(time.Millisecond)
}
