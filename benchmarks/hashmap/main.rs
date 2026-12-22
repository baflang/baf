use std::collections::HashMap;

fn next_rand(state: &mut u64) -> u64 {
    let mut x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    x
}

fn main() {
    const ROUNDS: usize = 4;
    const OPS: usize = 200_000;
    const KEY_SPACE: u64 = 100_000;
    const DELETE_OPS: usize = 60_000;

    let mut rng: u64 = 88172645463325252;
    let mut total_remaining: i64 = 0;
    let mut total_hits: i64 = 0;
    let mut lookup_sum: i64 = 0;
    let mut remaining_sum: i64 = 0;

    for _ in 0..ROUNDS {
        let mut m: HashMap<i64, i64> = HashMap::new();
        let mut keys: Vec<i64> = Vec::with_capacity(OPS);

        for _ in 0..OPS {
            let k = (next_rand(&mut rng) % KEY_SPACE) as i64;
            keys.push(k);
            *m.entry(k).or_insert(0) += 1;
        }

        for _ in 0..OPS {
            let k = (next_rand(&mut rng) % KEY_SPACE) as i64;
            if let Some(&v) = m.get(&k) {
                total_hits += 1;
                lookup_sum += v;
            }
        }

        for &k in &keys[..DELETE_OPS] {
            m.remove(&k);
        }

        for (&k, &v) in &m {
            remaining_sum += k * 3 + v;
        }
        total_remaining += m.len() as i64;
    }

    println!(
        "{} {} {} {}",
        total_remaining, total_hits, lookup_sum, remaining_sum
    );
}
