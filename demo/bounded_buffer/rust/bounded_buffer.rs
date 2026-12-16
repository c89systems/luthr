use std::time::Instant;

pub async fn run(n: usize, items: usize) -> (i64, u128) {
    let (send, recv) = flume::bounded::<i64>(64);
    let (ready, wait) = flume::bounded(2 * n);
    let (start, begin) = flume::bounded(2 * n);
    let (sums, tickets) = flume::bounded(2 * n);
    let (squares, squared) = flume::bounded(n);
    let total = (n * items) as i64;
    for i in 0..n {
        let (tx, r, b, s) = (send.clone(), ready.clone(), begin.clone(), sums.clone());
        tokio::spawn(async move {
            r.send_async(()).await.unwrap();
            b.recv_async().await.unwrap();
            for j in 1..=items {
                tx.send_async((i * items + j) as i64).await.unwrap();
            }
            s.send_async(0).await.unwrap();
        });
        let (rx, r, b, s, q) = (
            recv.clone(),
            ready.clone(),
            begin.clone(),
            sums.clone(),
            squares.clone(),
        );
        tokio::spawn(async move {
            let (mut sum, mut square) = (0, 0);
            r.send_async(()).await.unwrap();
            b.recv_async().await.unwrap();
            for _ in 0..items {
                let v = rx.recv_async().await.unwrap();
                assert!(v > 0 && v <= total);
                sum += v;
                square += v * v;
            }
            s.send_async(sum).await.unwrap();
            q.send_async(square).await.unwrap();
        });
    }
    for _ in 0..2 * n {
        wait.recv_async().await.unwrap();
    }
    let before = Instant::now();
    for _ in 0..2 * n {
        start.send_async(()).await.unwrap();
    }
    let (mut sum, mut square) = (0, 0);
    for _ in 0..2 * n {
        sum += tickets.recv_async().await.unwrap();
    }
    for _ in 0..n {
        square += squared.recv_async().await.unwrap();
    }
    let ns = before.elapsed().as_nanos();
    assert_eq!(sum, total * (total + 1) / 2);
    assert_eq!(square, total * (total + 1) * (2 * total + 1) / 6);
    (sum, ns)
}
