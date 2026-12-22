package main

import (
	"fmt"
	"sync"
	"time"
)

func measureSustained(address string, concurrency int, duration time.Duration) (measurement, error) {
	request, err := prepareRequest(address, hello)
	if err != nil {
		return measurement{}, err
	}

	// Give each client its own verified keep-alive connection before starting the clock.
	conns := make([]*loadConn, 0, concurrency)
	defer func() {
		for _, conn := range conns {
			conn.Close()
		}
	}()
	for i := range concurrency {
		conn, err := dial(address)
		if err != nil {
			return measurement{}, fmt.Errorf("client %d connecting: %w", i+1, err)
		}
		conns = append(conns, conn)
		if err := conn.SetDeadline(time.Now().Add(requestTimeout)); err != nil {
			return measurement{}, err
		}
		if err := request.check(conn); err != nil {
			return measurement{}, fmt.Errorf("client %d verifying GET /: %w", i+1, err)
		}
	}
	if err := verifyErrors(address, conns[0]); err != nil {
		return measurement{}, err
	}

	type workerResult struct {
		latencies []time.Duration
		err       error
	}
	results := make([]workerResult, concurrency)
	var ready, workers sync.WaitGroup
	ready.Add(concurrency)
	start := make(chan struct{})
	var deadline time.Time
	for i, conn := range conns {
		workers.Go(func() {
			ready.Done()
			<-start
			result := &results[i]
			if err := conn.SetDeadline(deadline.Add(requestTimeout)); err != nil {
				result.err = err
				return
			}
			for started := time.Now(); started.Before(deadline); started = time.Now() {
				if err := request.check(conn); err != nil {
					result.err = err
					return
				}
				finished := time.Now()
				if !finished.Before(deadline) {
					return
				}
				result.latencies = append(result.latencies, finished.Sub(started))
			}
		})
	}
	ready.Wait()
	deadline = time.Now().Add(duration)
	close(start)
	workers.Wait()

	count := 0
	for i, result := range results {
		if result.err != nil {
			return measurement{}, fmt.Errorf("client %d during measurement: %w", i+1, result.err)
		}
		count += len(result.latencies)
	}
	if count == 0 {
		return measurement{}, fmt.Errorf("no requests completed in %s", duration)
	}
	latencies := make([]time.Duration, 0, count)
	for _, result := range results {
		latencies = append(latencies, result.latencies...)
	}
	return measurement{float64(count) / duration.Seconds(), summarizeLatencies(latencies)}, nil
}

func verifyErrors(address string, conn *loadConn) error {
	if err := conn.SetDeadline(time.Now().Add(requestTimeout)); err != nil {
		return err
	}
	for _, want := range []requestCase{
		{"GET", "/missing", 404, "text/plain; charset=utf-8", "404 page not found\n"},
		{"POST", "/", 405, "text/plain; charset=utf-8", "Method Not Allowed\n"},
	} {
		request, err := prepareRequest(address, want)
		if err != nil {
			return err
		}
		if err := request.check(conn); err != nil {
			return fmt.Errorf("verifying %s %s: %w", want.method, want.path, err)
		}
	}
	return nil
}
