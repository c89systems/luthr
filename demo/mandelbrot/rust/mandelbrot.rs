use std::time::Instant;

const SCALE: i64 = 1 << 24;
fn row(y: i64, n: i64, steps: i64) -> i64 {
    let b = (2 * y - n) * SCALE / n;
    let mut sum = 0;
    for col in 0..n {
        let a = (3 * col - 2 * n) * SCALE / n;
        let (mut x, mut z, mut k) = (0, 0, 0);
        while k < steps {
            let (xx, zz) = (x * x, z * z);
            if xx + zz > 4 * SCALE * SCALE {
                break;
            }
            (x, z) = (((xx - zz) >> 24) + a, ((2 * x * z) >> 24) + b);
            k += 1;
        }
        sum += k;
    }
    sum * (y + 1)
}
pub async fn run(n: usize, steps: usize) -> (i64, u128) {
    let (tx, rx) = flume::bounded(n);
    let before = Instant::now();
    for y in 0..n {
        let tx = tx.clone();
        tokio::spawn(async move {
            tx.send_async(row(y as i64, n as i64, steps as i64))
                .await
                .unwrap();
        });
    }
    let mut sum = 0;
    for _ in 0..n {
        sum += rx.recv_async().await.unwrap();
    }
    let ns = before.elapsed().as_nanos();
    if n == 32 {
        assert_eq!(sum, 667940);
    }
    (sum, ns)
}
