use std::time::Instant;

pub async fn run(n: usize, hops: usize) -> (i64, u128) {
    let (tx, rx) = flume::bounded(0);
    let (boxes, inboxes): (Vec<_>, Vec<_>) = (0..n).map(|_| flume::bounded::<i64>(0)).unzip();
    for (i, inbox) in inboxes.into_iter().enumerate() {
        let next = boxes[(i + 1) % n].clone();
        let control = tx.clone();
        tokio::spawn(async move {
            control.send_async(0).await.unwrap();
            let mut count = 0;
            loop {
                let token = inbox.recv_async().await.unwrap();
                if token < 0 {
                    break;
                }
                count += 1;
                if token == 0 {
                    control.send_async((i + 1) as i64).await.unwrap();
                } else {
                    next.send_async(token - 1).await.unwrap();
                }
            }
            control.send_async(count).await.unwrap();
        });
    }
    for _ in 0..n {
        rx.recv_async().await.unwrap();
    }
    let start = Instant::now();
    boxes[0].send_async(hops as i64).await.unwrap();
    let winner = rx.recv_async().await.unwrap();
    let ns = start.elapsed().as_nanos();
    for mailbox in &boxes {
        mailbox.send_async(-1).await.unwrap();
    }
    let mut visits = 0;
    for _ in 0..n {
        visits += rx.recv_async().await.unwrap();
    }
    assert_eq!(winner, (1 + hops % n) as i64);
    assert_eq!(visits, (hops + 1) as i64);
    (winner, ns)
}
