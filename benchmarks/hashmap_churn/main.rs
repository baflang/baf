use std::collections::HashMap;
use std::time::Instant;

const LIVE_KEYS: i64 = 40_000;
const BATCH_SIZE: i64 = 128;

fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert!(args.len() == 3, "usage: hashmap_churn reuse|rotate batches");
    let rotate = match args[1].as_str() {
        "reuse" => false,
        "rotate" => true,
        _ => panic!("usage: hashmap_churn reuse|rotate batches"),
    };
    let batches: i64 = args[2].parse().expect("invalid batch count");
    assert!(
        (1..=1_000_000).contains(&batches),
        "batches must be between 1 and 1000000"
    );

    let mut table = HashMap::with_capacity(LIVE_KEYS as usize);
    for key in 0..LIVE_KEYS {
        table.insert(key, key);
    }

    let mut samples = Vec::with_capacity(batches as usize);
    let mut checksum = 0;
    let started = Instant::now();
    for batch in 0..batches {
        let batch_started = Instant::now();
        for offset in 0..BATCH_SIZE {
            let i = batch * BATCH_SIZE + offset;
            let reused_key = i % LIVE_KEYS;
            let (old_key, new_key) = if rotate {
                (i, i + LIVE_KEYS)
            } else {
                (reused_key, reused_key)
            };
            table.remove(&old_key);
            table.insert(new_key, i);
            checksum += table[&new_key];
        }
        samples.push(batch_started.elapsed().as_nanos());
    }
    let elapsed = started.elapsed().as_nanos();
    let work = batches * BATCH_SIZE;
    assert_eq!(table.len(), LIVE_KEYS as usize);
    assert_eq!(checksum, work * (work - 1) / 2);
    println!("{checksum} {work} {elapsed}");
    for sample in samples {
        println!("{sample}");
    }
}
