use regex::Regex;
use std::time::Instant;

struct Patterns {
    health: Regex,
    request: Regex,
    diagnostic: Regex,
    separator: Regex,
    secret: Regex,
}

fn mix(hash: u64, value: u64) -> u64 {
    (hash ^ value).wrapping_mul(1_099_511_628_211)
}

impl Patterns {
    fn process(&self, line: &str, mut hash: u64) -> u64 {
        hash = mix(hash, u64::from(self.health.is_match(line)));

        if let Some(captures) = self.request.captures(line) {
            hash = mix(hash, captures.len() as u64);
            for capture in captures.iter() {
                let (start, end) =
                    capture.map_or((0, 0), |span| (span.start() + 1, span.end() + 1));
                hash = mix(hash, start as u64);
                hash = mix(hash, end as u64);
            }
        } else {
            hash = mix(hash, 0);
        }

        let mut matches = 0;
        for span in self.diagnostic.find_iter(line) {
            hash = mix(hash, span.start() as u64);
            hash = mix(hash, span.end() as u64);
            matches += 1;
        }
        hash = mix(hash, matches);

        let mut fields = 0;
        for part in self.separator.split(line) {
            hash = mix(hash, part.len() as u64);
            fields += 1;
        }
        hash = mix(hash, fields);

        let redacted = self.secret.replace_all(line, "${label}=[redacted]");
        hash = mix(hash, redacted.len() as u64);
        for byte in redacted.bytes() {
            hash = mix(hash, u64::from(byte));
        }
        hash
    }
}

struct ScanPatterns {
    email: Regex,
    address: Regex,
    absent: Regex,
    status: Regex,
}

impl ScanPatterns {
    fn process(&self, doc: &str, mut hash: u64) -> u64 {
        let mut emails = 0;
        for span in self.email.find_iter(doc) {
            hash = mix(hash, span.start() as u64);
            hash = mix(hash, span.end() as u64);
            emails += 1;
        }
        hash = mix(hash, emails);

        let mut addresses = 0;
        for span in self.address.find_iter(doc) {
            hash = mix(hash, span.start() as u64);
            hash = mix(hash, span.end() as u64);
            addresses += 1;
        }
        hash = mix(hash, addresses);

        hash = mix(hash, u64::from(self.absent.is_match(doc)));

        if let Some(captures) = self.status.captures(doc) {
            hash = mix(hash, captures.len() as u64);
            for capture in captures.iter() {
                let (start, end) =
                    capture.map_or((0, 0), |span| (span.start() + 1, span.end() + 1));
                hash = mix(hash, start as u64);
                hash = mix(hash, end as u64);
            }
        } else {
            hash = mix(hash, 0);
        }
        hash
    }
}

fn scan_document() -> (String, usize) {
    let templates = [
        "2026-12-18T09:14:03Z worker-7 accepted job 4411 from ops@example.com via 10.0.4.17",
        "2026-12-18T09:14:05Z worker-2 retried upload for café-owner@bistro.fr after 250ms",
        "2026-12-18T09:14:09Z gateway forwarded 3 requests to 192.168.12.200 and 172.16.0.3",
        "2026-12-18T09:14:12Z scheduler queued nightly report for 東京 team, owner kenji.sato@corp.example.jp",
        "2026-12-18T09:14:20Z cache evicted 1024 entries; next sweep in 30s",
        "2026-12-18T09:14:31Z auth rejected token for 203.0.113.9: expired 2 hours ago",
    ];
    let lines = 256;
    let mut doc = String::new();
    for i in 0..lines {
        doc.push_str(templates[i % templates.len()]);
        doc.push_str(" seq=");
        doc.push_str(&i.to_string());
        doc.push('\n');
    }
    doc.push_str("2026-12-18T23:59:59Z shutdown complete, exit status 0\n");
    (doc, lines + 1)
}

fn run_scan(batches: usize) {
    let patterns = ScanPatterns {
        email: Regex::new(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}").unwrap(),
        address: Regex::new(r"(?:[0-9]{1,3}\.){3}[0-9]{1,3}").unwrap(),
        absent: Regex::new(r"(?i)(?:panic|fatal error|segfault)").unwrap(),
        status: Regex::new(r"(?<what>[a-z]+) complete, exit status (?<code>[0-9]+)").unwrap(),
    };
    let (doc, lines) = scan_document();
    let mut samples = vec![0; batches];
    let mut hash = 0xcbf2_9ce4_8422_2325;
    let started = Instant::now();
    for sample in &mut samples {
        let batch_started = Instant::now();
        hash = patterns.process(&doc, hash);
        *sample = batch_started.elapsed().as_nanos();
    }
    let elapsed = started.elapsed().as_nanos();

    println!(
        "{} {} {elapsed}",
        hash & 0x7fff_ffff_ffff_ffff,
        batches * lines
    );
    for sample in samples {
        println!("{sample}");
    }
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert_eq!(args.len(), 3, "usage: regexp logs|scan batches");
    let batches: usize = args[2].parse().expect("invalid batch count");
    assert!(
        (1..=1_000_000).contains(&batches),
        "batches must be between 1 and 1000000"
    );
    match args[1].as_str() {
        "logs" => run_logs(batches),
        "scan" => run_scan(batches),
        _ => panic!("mode must be logs or scan"),
    }
}

fn run_logs(batches: usize) {
    let patterns = Patterns {
        health: Regex::new(r"^INFO (?:GET|HEAD) /(?:healthz|readyz)[? ]").unwrap(),
        request: Regex::new(
            r"^(?:INFO|WARN|ERROR) [A-Z]+ (?<path>[^ ]+) (?<status>[0-9]{3})(?: (?<ms>[0-9]+)ms)?(?: |$)",
        )
        .unwrap(),
        diagnostic: Regex::new(r"(?:ERR|WARN)-[0-9]{2,5}").unwrap(),
        separator: Regex::new(r"[ \t]*\|[ \t]*").unwrap(),
        secret: Regex::new(r"(?<label>token|session)=[A-Za-z0-9_-]+").unwrap(),
    };
    let lines = [
        "INFO GET /healthz 200 1ms | node=east-1 | cache=miss",
        "WARN GET /v1/items/42?filter=咖啡 429 85ms | token=test-A7; session=demo123 | WARN-104 WARN-887",
        "ERROR POST /v1/orders 503 | token=retry-demo | ERR-8542 ERR-42 ERR-700",
        "DEBUG warmed /assets/éclair.svg | node=west-2 | cache=hit",
        "INFO HEAD /readyz?deep=1 204 2ms | session=probe_42 | WARN-23",
        "INFO GET /assets/圖標.svg 304 3ms",
        "WARN PATCH /v1/プロフィール 422 28ms | session=stale_13 | ERR-003",
        "ERROR malformed request | token=invalid-demo | ERR-921 WARN-71",
    ];
    let mut samples = vec![0; batches];
    let mut hash = 0xcbf2_9ce4_8422_2325;
    let started = Instant::now();
    for sample in &mut samples {
        let batch_started = Instant::now();
        for line in lines {
            hash = patterns.process(line, hash);
        }
        *sample = batch_started.elapsed().as_nanos();
    }
    let elapsed = started.elapsed().as_nanos();

    println!(
        "{} {} {elapsed}",
        hash & 0x7fff_ffff_ffff_ffff,
        batches * lines.len()
    );
    for sample in samples {
        println!("{sample}");
    }
}
