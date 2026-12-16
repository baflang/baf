package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"slices"
	"time"
)

const requestTimeout = 5 * time.Second

type requestCase struct {
	method, path string
	status       int
	contentType  string
	body         string
}

var hello = requestCase{http.MethodGet, "/", http.StatusOK, "application/json", `{"hello":"world"}`}

type loadRequest struct {
	requestCase
	request *http.Request
	wire    []byte
}

func prepareRequest(address string, want requestCase) (loadRequest, error) {
	request, err := http.NewRequest(want.method, "http://"+address+want.path, nil)
	if err != nil {
		return loadRequest{}, err
	}
	var wire bytes.Buffer
	if err := request.Write(&wire); err != nil {
		return loadRequest{}, err
	}
	return loadRequest{want, request, wire.Bytes()}, nil
}

type loadConn struct {
	net.Conn
	reader  *bufio.Reader
	scratch []byte
}

func dial(address string) (*loadConn, error) {
	conn, err := net.DialTimeout("tcp4", address, requestTimeout)
	if err != nil {
		return nil, err
	}
	return &loadConn{conn, bufio.NewReader(conn), make([]byte, 64)}, nil
}

func (want loadRequest) check(conn *loadConn) error {
	if _, err := conn.Write(want.wire); err != nil {
		return err
	}
	response, err := http.ReadResponse(conn.reader, want.request)
	if err != nil {
		return err
	}
	if response.StatusCode != want.status || response.Header.Get("Content-Type") != want.contentType {
		return fmt.Errorf("%s %s: got status %d and content type %q; want %d and %q",
			want.method, want.path, response.StatusCode, response.Header.Get("Content-Type"), want.status, want.contentType)
	}
	if response.Proto != "HTTP/1.1" || response.Close {
		return fmt.Errorf("%s %s: expected a persistent HTTP/1.1 response", want.method, want.path)
	}
	if want.status == http.StatusMethodNotAllowed && response.Header.Get("Allow") != "GET" {
		return fmt.Errorf("%s %s: expected Allow: GET", want.method, want.path)
	}
	if err := checkBody(response.Body, want.body, conn.scratch); err != nil {
		return err
	}
	return response.Body.Close()
}

func checkBody(body io.Reader, expected string, scratch []byte) error {
	for len(expected) > 0 {
		chunk := scratch[:min(len(scratch), len(expected))]
		if _, err := io.ReadFull(body, chunk); err != nil {
			return err
		}
		if string(chunk) != expected[:len(chunk)] {
			return fmt.Errorf("unexpected response body")
		}
		expected = expected[len(chunk):]
	}
	if _, err := io.ReadFull(body, scratch[:1]); err != io.EOF {
		if err != nil {
			return err
		}
		return fmt.Errorf("response body exceeds expected length")
	}
	return nil
}

type measurement struct {
	RequestsPerSecond float64 `json:"requests_per_second"`
	latencyMeasurement
}

type latencyMeasurement struct {
	MedianMS float64 `json:"median_ms"`
	P999MS   float64 `json:"p999_ms"`
}

func summarizeLatencies(latencies []time.Duration) latencyMeasurement {
	count := len(latencies)
	slices.Sort(latencies)
	middle := (float64(latencies[(count-1)/2]) + float64(latencies[count/2])) / 2
	rank := count - count/1000
	return latencyMeasurement{middle / float64(time.Millisecond), float64(latencies[rank-1]) / float64(time.Millisecond)}
}

func main() {
	concurrency := flag.Int("concurrency", 0, "number of concurrent clients")
	duration := flag.Duration("duration", 0, "measurement window")
	flag.Parse()
	if flag.NArg() != 1 || *concurrency < 1 || *duration <= 0 {
		log.Fatal("usage: http_load -concurrency C -duration T host:port")
	}

	result, err := measureSustained(flag.Arg(0), *concurrency, *duration)
	if err != nil {
		log.Fatal(err)
	}
	if err := json.NewEncoder(os.Stdout).Encode(result); err != nil {
		log.Fatal(err)
	}
}
