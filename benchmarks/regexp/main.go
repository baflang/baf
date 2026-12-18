package main

import (
	"fmt"
	"os"
	"regexp"
	"strconv"
	"strings"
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

type scanPatterns struct {
	email, address, absent, status *regexp.Regexp
}

func (p scanPatterns) process(doc string, hash uint64) uint64 {
	emails := p.email.FindAllStringIndex(doc, -1)
	for _, span := range emails {
		hash = mix(hash, uint64(span[0]))
		hash = mix(hash, uint64(span[1]))
	}
	hash = mix(hash, uint64(len(emails)))

	addresses := p.address.FindAllStringIndex(doc, -1)
	for _, span := range addresses {
		hash = mix(hash, uint64(span[0]))
		hash = mix(hash, uint64(span[1]))
	}
	hash = mix(hash, uint64(len(addresses)))

	if p.absent.MatchString(doc) {
		hash = mix(hash, 1)
	} else {
		hash = mix(hash, 0)
	}

	captures := p.status.FindStringSubmatchIndex(doc)
	hash = mix(hash, uint64(len(captures)/2))
	for _, offset := range captures {
		hash = mix(hash, uint64(offset+1))
	}
	return hash
}

func scanDocument() (string, int) {
	templates := [...]string{
		"2026-12-18T09:14:03Z worker-7 accepted job 4411 from ops@example.com via 10.0.4.17",
		"2026-12-18T09:14:05Z worker-2 retried upload for café-owner@bistro.fr after 250ms",
		"2026-12-18T09:14:09Z gateway forwarded 3 requests to 192.168.12.200 and 172.16.0.3",
		"2026-12-18T09:14:12Z scheduler queued nightly report for 東京 team, owner kenji.sato@corp.example.jp",
		"2026-12-18T09:14:20Z cache evicted 1024 entries; next sweep in 30s",
		"2026-12-18T09:14:31Z auth rejected token for 203.0.113.9: expired 2 hours ago",
	}
	var doc strings.Builder
	const lines = 256
	for i := 0; i < lines; i++ {
		doc.WriteString(templates[i%len(templates)])
		doc.WriteString(" seq=")
		doc.WriteString(strconv.Itoa(i))
		doc.WriteByte('\n')
	}
	doc.WriteString("2026-12-18T23:59:59Z shutdown complete, exit status 0\n")
	return doc.String(), lines + 1
}

func runScan(batches int) {
	p := scanPatterns{
		email:   regexp.MustCompile("[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.[A-Za-z]{2,}"),
		address: regexp.MustCompile("(?:[0-9]{1,3}\\.){3}[0-9]{1,3}"),
		absent:  regexp.MustCompile("(?i)(?:panic|fatal error|segfault)"),
		status:  regexp.MustCompile("(?<what>[a-z]+) complete, exit status (?<code>[0-9]+)"),
	}
	doc, lines := scanDocument()
	samples := make([]int64, batches)
	hash := uint64(0xcbf29ce484222325)
	started := time.Now()
	for i := range samples {
		batchStarted := time.Now()
		hash = p.process(doc, hash)
		samples[i] = time.Since(batchStarted).Nanoseconds()
	}
	elapsed := time.Since(started).Nanoseconds()

	fmt.Println(hash&0x7fffffffffffffff, batches*lines, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}

func main() {
	if len(os.Args) != 3 {
		panic("usage: regexp logs|scan batches")
	}
	batches, err := strconv.Atoi(os.Args[2])
	if err != nil || batches < 1 || batches > 1_000_000 {
		panic("batches must be between 1 and 1000000")
	}
	switch os.Args[1] {
	case "logs":
		runLogs(batches)
	case "scan":
		runScan(batches)
	default:
		panic("mode must be logs or scan")
	}
}

func runLogs(batches int) {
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
