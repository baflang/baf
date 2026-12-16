use std::sync::Barrier;
use std::thread;
use std::time::Instant;

const BATCHES: usize = 256;
const LIVE_CHAINS: usize = 16_384;
const CHAIN_LENGTH: usize = 8;
const CHAINS_PER_BATCH: usize = 512;
const BUFFERS_PER_BATCH: usize = 32;
const BUFFER_STRIDE: usize = 4096;

struct Node {
    value: i64,
    next: Option<Box<Node>>,
}

fn make_chain(seed: usize) -> Option<Box<Node>> {
    let mut head = None;
    for i in 0..CHAIN_LENGTH {
        head = Some(Box::new(Node {
            value: (seed + i) as i64,
            next: head,
        }));
    }
    head
}

fn sum_chains(chains: &[Option<Box<Node>>]) -> i64 {
    let mut sum = 0;
    for head in chains {
        let mut next = head.as_deref();
        while let Some(node) = next {
            sum += node.value;
            next = node.next.as_deref();
        }
    }
    sum
}

fn allocate_batch(batch: usize) -> i64 {
    let chains: Vec<_> = (0..CHAINS_PER_BATCH)
        .map(|i| make_chain(batch * CHAINS_PER_BATCH + i))
        .collect();

    let mut buffers = Vec::with_capacity(BUFFERS_PER_BATCH);
    for i in 0..BUFFERS_PER_BATCH {
        let size = 16_384 + (i % 2) * 49_152;
        let mut buffer = vec![0; size];
        for offset in (0..size).step_by(BUFFER_STRIDE) {
            buffer[offset] = ((batch + i + offset / BUFFER_STRIDE) % 251) as u8;
        }
        buffers.push(buffer);
    }

    let mut sum = sum_chains(&chains);
    for buffer in &buffers {
        for offset in (0..buffer.len()).step_by(BUFFER_STRIDE) {
            sum += i64::from(buffer[offset]);
        }
    }
    sum
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert!(args.len() == 2, "usage: gc_alloc workers");
    let workers: usize = args[1].parse().expect("workers must be between 1 and 256");
    assert!(
        (1..=BATCHES).contains(&workers),
        "workers must be between 1 and 256"
    );

    let barrier = Barrier::new(workers + 1);
    let (checksum, samples, elapsed) = thread::scope(|scope| {
        let mut tasks = Vec::with_capacity(workers);
        for worker_id in 0..workers {
            let barrier = &barrier;
            tasks.push(scope.spawn(move || {
                let first_live = LIVE_CHAINS * worker_id / workers;
                let last_live = LIVE_CHAINS * (worker_id + 1) / workers;
                let roots: Vec<_> = (first_live..last_live).map(make_chain).collect();
                let first_batch = BATCHES * worker_id / workers;
                let last_batch = BATCHES * (worker_id + 1) / workers;
                let mut samples = Vec::with_capacity(last_batch - first_batch);
                barrier.wait();
                barrier.wait();

                let mut sum = 0;
                for batch in first_batch..last_batch {
                    let started = Instant::now();
                    sum += allocate_batch(batch);
                    samples.push(started.elapsed().as_nanos());
                }
                (sum + sum_chains(&roots), samples)
            }));
        }
        barrier.wait();
        let started = Instant::now();
        barrier.wait();
        let mut checksum = 0;
        let mut samples = Vec::with_capacity(BATCHES);
        for task in tasks {
            let (sum, worker_samples) = task.join().expect("allocation worker failed");
            checksum += sum;
            samples.extend(worker_samples);
        }
        (checksum, samples, started.elapsed().as_nanos())
    });

    println!("{checksum} {BATCHES} {elapsed}");
    for sample in samples {
        println!("{sample}");
    }
}
