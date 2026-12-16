use std::time::Instant;

const SEED: u64 = 0x243f6a8885a308d3;
const HASH_OFFSET: u64 = 0xcbf29ce484222325;
const HASH_PRIME: u64 = 0x100000001b3;

#[derive(Clone, Copy, Default)]
struct Record {
    key: u64,
    id: u64,
    guard: u64,
}

fn next_value(mut state: u64) -> u64 {
    state ^= state << 13;
    state ^= state >> 7;
    state ^ (state << 17)
}

fn fill_keys(keys: &mut [u64], pattern: &str, mut state: u64) {
    let size = keys.len();
    for (i, key) in keys.iter_mut().enumerate() {
        *key = match pattern {
            "sorted" | "nearly_sorted" => i as u64,
            "reverse" => (size - 1 - i) as u64,
            _ => {
                state = next_value(state);
                if pattern == "few_unique" {
                    state & 7
                } else {
                    state
                }
            }
        };
    }
    if pattern == "nearly_sorted" {
        for i in 1..=4 {
            let at = i * size / 5;
            keys.swap(at, at + 1);
        }
    }
}

fn bench_keys(size: usize, pattern: &str, samples: &mut [u128]) -> u64 {
    let mut keys = vec![0; size];
    let mut checksum = HASH_OFFSET;
    for (i, sample) in samples.iter_mut().enumerate() {
        fill_keys(&mut keys, pattern, SEED + i as u64);
        let started = Instant::now();
        keys.sort_unstable_by(u64::cmp);
        *sample = started.elapsed().as_nanos();
        for (j, &key) in keys.iter().enumerate() {
            assert!(j == 0 || keys[j - 1] <= key, "unordered keys");
            checksum = (checksum ^ key).wrapping_mul(HASH_PRIME);
        }
    }
    checksum
}

fn bench_records(size: usize, samples: &mut [u128]) -> u64 {
    let mut records = vec![Record::default(); size];
    let mut checksum = HASH_OFFSET;
    for (i, sample) in samples.iter_mut().enumerate() {
        let mut state = SEED + i as u64;
        for (j, record) in records.iter_mut().enumerate() {
            state = next_value(state);
            let id = j as u64;
            *record = Record {
                key: state,
                id,
                guard: state ^ id,
            };
        }
        let started = Instant::now();
        records.sort_unstable_by(|a, b| a.key.cmp(&b.key));
        *sample = started.elapsed().as_nanos();
        for (j, record) in records.iter().enumerate() {
            assert!(j == 0 || records[j - 1].key < record.key, "unordered keys");
            assert_eq!(record.guard, record.key ^ record.id, "corrupt record");
            checksum = ((checksum ^ record.key).wrapping_mul(HASH_PRIME) ^ record.id)
                .wrapping_mul(HASH_PRIME);
        }
    }
    checksum
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert_eq!(
        args.len(),
        4,
        "usage: sort random|sorted|reverse|nearly_sorted|few_unique|records size samples"
    );
    let pattern = args[1].as_str();
    let size = args[2].parse::<usize>().expect("invalid size");
    let count = args[3].parse::<usize>().expect("invalid sample count");
    assert!(size >= 8 && count >= 1, "invalid size or sample count");
    let mut samples = vec![0; count];
    let checksum = match pattern {
        "records" => bench_records(size, &mut samples),
        "random" | "sorted" | "reverse" | "nearly_sorted" | "few_unique" => {
            bench_keys(size, pattern, &mut samples)
        }
        _ => panic!("invalid sort pattern"),
    };
    let elapsed: u128 = samples.iter().sum();
    println!("{checksum} {} {elapsed}", size * count);
    for sample in samples {
        println!("{sample}");
    }
}
