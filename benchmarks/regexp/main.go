package main

import (
	"fmt"
	"os"
	"regexp"
	"strconv"
	"time"
)

type patterns struct {
	health, request, diagnostic, separator, secret *regexp.Regexp
}

func mix(hash, value uint64) uint64 {
	return (hash ^ value) * 1_099_511_628_211
}

func (p patterns) process(line string, hash uint64) uint64 {
	if p.health.MatchString(line) {
		hash = mix(hash, 1)
	} else {
		hash = mix(hash, 0)
	}

	captures := p.request.FindStringSubmatchIndex(line)
	hash = mix(hash, uint64(len(captures)/2))
	for _, offset := range captures {
		hash = mix(hash, uint64(offset+1))
	}

	diagnostics := p.diagnostic.FindAllStringIndex(line, -1)
	for _, span := range diagnostics {
		hash = mix(hash, uint64(span[0]))
		hash = mix(hash, uint64(span[1]))
	}
	hash = mix(hash, uint64(len(diagnostics)))

	parts := p.separator.Split(line, -1)
	for _, part := range parts {
		hash = mix(hash, uint64(len(part)))
	}
	hash = mix(hash, uint64(len(parts)))

	redacted := p.secret.ReplaceAllString(line, "${label}=[redacted]")
	hash = mix(hash, uint64(len(redacted)))
	for i := 0; i < len(redacted); i++ {
		hash = mix(hash, uint64(redacted[i]))
	}
	return hash
}

func main() {
	if len(os.Args) != 2 {
		panic("usage: regexp batches")
	}
	batches, err := strconv.Atoi(os.Args[1])
	if err != nil || batches < 1 || batches > 1_000_000 {
		panic("batches must be between 1 and 1000000")
	}

	p := patterns{
		health:     regexp.MustCompile("^INFO (?:GET|HEAD) /(?:healthz|readyz)[? ]"),
		request:    regexp.MustCompile("^(?:INFO|WARN|ERROR) [A-Z]+ (?<path>[^ ]+) (?<status>[0-9]{3})(?: (?<ms>[0-9]+)ms)?(?: |$)"),
		diagnostic: regexp.MustCompile("(?:ERR|WARN)-[0-9]{2,5}"),
		separator:  regexp.MustCompile("[ \\t]*\\|[ \\t]*"),
		secret:     regexp.MustCompile("(?<label>token|session)=[A-Za-z0-9_-]+"),
	}
	lines := [...]string{
		"INFO GET /healthz 200 1ms | node=east-1 | cache=miss",
		"WARN GET /v1/items/42?filter=咖啡 429 85ms | token=test-A7; session=demo123 | WARN-104 WARN-887",
		"ERROR POST /v1/orders 503 | token=retry-demo | ERR-8542 ERR-42 ERR-700",
		"DEBUG warmed /assets/éclair.svg | node=west-2 | cache=hit",
		"INFO HEAD /readyz?deep=1 204 2ms | session=probe_42 | WARN-23",
		"INFO GET /assets/圖標.svg 304 3ms",
		"WARN PATCH /v1/プロフィール 422 28ms | session=stale_13 | ERR-003",
		"ERROR malformed request | token=invalid-demo | ERR-921 WARN-71",
	}
	samples := make([]int64, batches)
	hash := uint64(0xcbf29ce484222325)
	started := time.Now()
	for i := range samples {
		batchStarted := time.Now()
		for _, line := range lines {
			hash = p.process(line, hash)
		}
		samples[i] = time.Since(batchStarted).Nanoseconds()
	}
	elapsed := time.Since(started).Nanoseconds()

	fmt.Println(hash&0x7fffffffffffffff, batches*len(lines), elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
