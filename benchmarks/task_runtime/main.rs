use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use tokio::sync::{Barrier, RwLock};

const SPAWN_BATCH_COUNT: usize = 128;
const TASKS_PER_BATCH: usize = 1024;
const MUTEX_WORKERS: usize = 4;
const MUTEX_BATCH_COUNT: usize = 512;
const LOCKS_PER_BATCH: usize = 512;

async fn spawn_batches(samples: &mut Vec<u128>) -> i64 {
    let mut tasks = Vec::with_capacity(TASKS_PER_BATCH);
    let mut checksum = 0;
    for batch in 0..SPAWN_BATCH_COUNT {
        let started = Instant::now();
        for i in 0..TASKS_PER_BATCH {
            tasks.push(tokio::spawn(async move {
                ((batch * TASKS_PER_BATCH + i) % 97) as i64
            }));
        }
        for task in tasks.drain(..) {
            checksum += task.await.expect("short task failed");
        }
        samples.push(started.elapsed().as_nanos());
    }
    checksum
}

// Spawns every task before any finishes: each one parks until all have
// started, so the peak memory holds one parked task per spawn.
async fn idle_batches(samples: &mut Vec<u128>) -> i64 {
    let total = SPAWN_BATCH_COUNT * TASKS_PER_BATCH;
    let ready = Arc::new(AtomicUsize::new(0));
    let release = Arc::new(RwLock::new(()));
    let gate = release.write().await;
    let mut tasks = Vec::with_capacity(total);
    for batch in 0..SPAWN_BATCH_COUNT {
        let started = Instant::now();
        for i in 0..TASKS_PER_BATCH {
            let idx = batch * TASKS_PER_BATCH + i;
            let ready = Arc::clone(&ready);
            let release = Arc::clone(&release);
            tasks.push(tokio::spawn(async move {
                ready.fetch_add(1, Ordering::AcqRel);
                let _open = release.read().await;
                (idx % 97) as i64
            }));
        }
        samples.push(started.elapsed().as_nanos());
    }
    while ready.load(Ordering::Acquire) < total {
        tokio::task::yield_now().await;
    }
    drop(gate);
    let mut checksum = 0;
    for task in tasks {
        checksum += task.await.expect("idle task failed");
    }
    checksum
}

async fn mutex_batches(samples: &mut Vec<u128>) -> i64 {
    let counter = Arc::new(Mutex::new(0));
    let ready = Arc::new(Barrier::new(MUTEX_WORKERS));
    let mut tasks = Vec::with_capacity(MUTEX_WORKERS);
    for worker in 0..MUTEX_WORKERS {
        let counter = Arc::clone(&counter);
        let ready = Arc::clone(&ready);
        tasks.push(tokio::spawn(async move {
            let mut samples = Vec::with_capacity(MUTEX_BATCH_COUNT);
            ready.wait().await;
            for _ in 0..MUTEX_BATCH_COUNT {
                let started = Instant::now();
                for _ in 0..LOCKS_PER_BATCH {
                    *counter.lock().expect("counter lock poisoned") += (worker + 1) as i64;
                }
                samples.push(started.elapsed().as_nanos());
            }
            samples
        }));
    }
    for task in tasks {
        samples.extend(task.await.expect("mutex worker failed"));
    }
    *counter.lock().expect("counter lock poisoned")
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert!(args.len() == 3, "usage: task_runtime spawn|idle|mutex cpus");
    let cpus = args[2].parse().expect("cpus must be a positive integer");
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(cpus)
        .build()
        .expect("scheduler setup failed");

    let (sample_count, work) = match args[1].as_str() {
        "spawn" | "idle" => (SPAWN_BATCH_COUNT, SPAWN_BATCH_COUNT * TASKS_PER_BATCH),
        "mutex" => (
            MUTEX_WORKERS * MUTEX_BATCH_COUNT,
            MUTEX_WORKERS * MUTEX_BATCH_COUNT * LOCKS_PER_BATCH,
        ),
        _ => panic!("usage: task_runtime spawn|idle|mutex cpus"),
    };
    let mut samples = Vec::with_capacity(sample_count);
    let started = Instant::now();
    let checksum = match args[1].as_str() {
        "spawn" => runtime.block_on(spawn_batches(&mut samples)),
        "idle" => runtime.block_on(idle_batches(&mut samples)),
        _ => runtime.block_on(mutex_batches(&mut samples)),
    };
    let elapsed = started.elapsed().as_nanos();

    println!("{checksum} {work} {elapsed}");
    for sample in samples {
        println!("{sample}");
    }
}
