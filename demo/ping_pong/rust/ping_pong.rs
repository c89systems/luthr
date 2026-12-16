use std::time::Instant;

pub async fn run(rounds: usize) -> (i64, u128) {
    let (request, requests) = flume::bounded(0);
    let (reply, replies) = flume::bounded(0);
    let (tx, rx) = flume::bounded(0);
    let start_signal = reply.clone();
    let ready = tx.clone();
    tokio::spawn(async move {
        tx.send_async(0).await.unwrap();
        assert_eq!(replies.recv_async().await.unwrap(), 0);
        for i in 1..=rounds as i64 {
            request.send_async(i).await.unwrap();
            assert_eq!(replies.recv_async().await.unwrap(), i);
        }
        tx.send_async(rounds as i64).await.unwrap();
    });
    tokio::spawn(async move {
        ready.send_async(0).await.unwrap();
        for _ in 0..rounds {
            let msg = requests.recv_async().await.unwrap();
            reply.send_async(msg).await.unwrap();
        }
    });
    rx.recv_async().await.unwrap();
    rx.recv_async().await.unwrap();
    let start = Instant::now();
    start_signal.send_async(0).await.unwrap();
    let result = rx.recv_async().await.unwrap();
    let ns = start.elapsed().as_nanos();
    assert_eq!(result, rounds as i64);
    (result, ns)
}
