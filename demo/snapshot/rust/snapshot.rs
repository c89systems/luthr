use std::sync::{Arc, RwLock};
use std::time::Instant;

const SIZE: usize = 16384;
const MASK: usize = SIZE - 1;

fn build(g: usize) -> (usize, Vec<i64>) {
    (
        g,
        (0..SIZE)
            .map(|key| (g * SIZE + ((key + g * 137) & MASK)) as i64)
            .collect(),
    )
}

pub async fn run(n: usize, updates: usize) -> (i64, u128) {
    let current = Arc::new(RwLock::new(build(0)));
    let (done, results) = flume::bounded(n + 1);
    let mut starts = Vec::new();
    for id in 0..=n {
        let (start, commands) = flume::bounded(1);
        starts.push(start);
        let current = current.clone();
        let done = done.clone();
        tokio::spawn(async move {
            done.send_async(0).await.unwrap();
            for round in 1..=updates {
                assert_eq!(commands.recv_async().await.unwrap(), round);
                let mut sum = 0;
                if id == n {
                    let next = build(round);
                    *current.write().unwrap() = next;
                } else {
                    let mut last = round - 1;
                    for i in 0..SIZE {
                        let key = (i * 4051 + id * 103) & MASK;
                        let (g, v) = {
                            let view = current.read().unwrap();
                            (view.0, view.1[key] as usize)
                        };
                        let decoded = v.wrapping_sub(g * 137) & MASK;
                        assert!(g >= last && g <= round && v / SIZE == g && decoded == key);
                        last = g;
                        sum += (decoded + 1) as i64;
                    }
                }
                done.send_async(sum).await.unwrap();
            }
        });
    }
    for _ in &starts {
        results.recv_async().await.unwrap();
    }
    let before = Instant::now();
    let mut sum = 0;
    for round in 1..=updates {
        for start in &starts {
            start.send_async(round).await.unwrap();
        }
        for _ in &starts {
            sum += results.recv_async().await.unwrap();
        }
        assert_eq!(current.read().unwrap().0, round);
    }
    let ns = before.elapsed().as_nanos();
    assert_eq!(
        sum,
        (n * updates) as i64 * SIZE as i64 * (SIZE + 1) as i64 / 2
    );
    (sum, ns)
}
