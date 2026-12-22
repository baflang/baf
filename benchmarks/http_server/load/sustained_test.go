package main

import (
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"runtime"
	"sync/atomic"
	"testing"
	"time"
)

func TestSummarizeLatencies(t *testing.T) {
	for _, tc := range []struct {
		count  int
		median float64
		p999   float64
	}{
		{999, 500, 999},
		{1_000, 500.5, 999},
		{1_001, 501, 1_000},
	} {
		latencies := make([]time.Duration, tc.count)
		for i := range latencies {
			latencies[i] = time.Duration(tc.count-i) * time.Millisecond
		}
		got := summarizeLatencies(latencies)
		if got.MedianMS != tc.median || got.P999MS != tc.p999 {
			t.Fatalf("%d samples: unexpected median and p99.9: %+v", tc.count, got)
		}
	}
}

func TestMeasureSustainedReusesOneConnectionPerClient(t *testing.T) {
	var accepted atomic.Int32
	server := httptest.NewUnstartedServer(http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		if req.URL.Path != "/" {
			http.NotFound(w, req)
			return
		}
		if req.Method != http.MethodGet {
			w.Header().Set("Allow", "GET")
			http.Error(w, "Method Not Allowed", http.StatusMethodNotAllowed)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		io.WriteString(w, hello.body)
	}))
	server.Config.ConnState = func(_ net.Conn, state http.ConnState) {
		if state == http.StateNew {
			accepted.Add(1)
		}
	}
	server.Start()
	defer server.Close()

	const clients = 4
	got, err := measureSustained(server.Listener.Addr().String(), clients, 100*time.Millisecond)
	if err != nil {
		t.Fatal(err)
	}
	if got.RequestsPerSecond <= 0 || got.MedianMS <= 0 || got.P999MS < got.MedianMS {
		t.Fatalf("invalid sustained measurement: %+v", got)
	}
	if connections := accepted.Load(); connections != clients {
		t.Fatalf("opened %d connections for %d clients", connections, clients)
	}
}

func TestNearestRank(t *testing.T) {
	samples := make([]time.Duration, 1_000)
	for i := range samples {
		samples[i] = time.Duration(i + 1)
	}
	if got := nearestRank(samples, 0.99); got != 990 {
		t.Fatalf("p99 of 1..1000 = %d; want 990", got)
	}
	if got := nearestRank(samples[:1], 0.999); got != 1 {
		t.Fatalf("p99.9 of one sample = %d; want 1", got)
	}
}

func TestSourceAddrSpreadsLoopbackConnections(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("source addresses are spread only on Linux")
	}
	server := &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 80}
	for _, tc := range []struct {
		conn int
		want string
	}{{0, "127.0.0.1"}, {connsPerSource - 1, "127.0.0.1"}, {connsPerSource, "127.0.0.2"}, {255 * connsPerSource, "127.0.1.0"}} {
		if got := sourceAddr(server, tc.conn).IP.String(); got != tc.want {
			t.Fatalf("connection %d: source %s; want %s", tc.conn, got, tc.want)
		}
	}
	if got := sourceAddr(&net.TCPAddr{IP: net.IPv4(10, 0, 0, 1)}, 0); got != nil {
		t.Fatalf("non-loopback server: got source %v; want nil", got)
	}
}

func TestMeasureOpenLoopHoldsConnectionsAtRate(t *testing.T) {
	var accepted, served atomic.Int32
	server := httptest.NewUnstartedServer(http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		served.Add(1)
		if req.URL.Path != "/" {
			http.NotFound(w, req)
			return
		}
		if req.Method != http.MethodGet {
			w.Header().Set("Allow", "GET")
			http.Error(w, "Method Not Allowed", http.StatusMethodNotAllowed)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		io.WriteString(w, hello.body)
	}))
	server.Config.ConnState = func(_ net.Conn, state http.ConnState) {
		if state == http.StateNew {
			accepted.Add(1)
		}
	}
	server.Start()
	defer server.Close()

	const conns, rate = 20, 200.0
	const window = 500 * time.Millisecond
	var phases []string
	var servedAtConnect int32
	got, err := measureOpenLoop(server.Listener.Addr().String(), conns, rate, window, func(name string) error {
		phases = append(phases, name)
		if name == "connected" {
			servedAtConnect = served.Load()
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(phases) != 2 || phases[0] != "connected" || phases[1] != "measured" {
		t.Fatalf("phases %v; want [connected measured]", phases)
	}
	if n := accepted.Load(); n != conns {
		t.Fatalf("opened %d connections; want %d", n, conns)
	}
	// Each connection sends every conns/rate = 100 ms, so the window schedules
	// exactly rate * window requests.
	if n := served.Load() - servedAtConnect; n != int32(rate*window.Seconds()) {
		t.Fatalf("served %d requests in the window; want %d", n, int(rate*window.Seconds()))
	}
	if got.RequestsPerSecond <= 0 || got.MedianMS <= 0 || got.P99MS < got.MedianMS ||
		got.P999MS < got.P99MS || got.MaxMS < got.P999MS {
		t.Fatalf("invalid open-loop measurement: %+v", got)
	}
}
