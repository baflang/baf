package main

import (
	"io"
	"net"
	"net/http"
	"net/http/httptest"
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
