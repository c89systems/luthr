use flume::{Receiver, Sender};
use std::sync::Arc;
use std::time::Instant;

fn route(state: &mut u64, id: usize, n: usize) -> usize {
    *state = *state * 48271 % 2147483647;
    let peer = 1 + *state as usize % (n - 1);
    if peer >= id {
        peer + 1
    } else {
        peer
    }
}

async fn actor(
    id: usize,
    rounds: usize,
    boxes: Arc<Vec<Sender<i64>>>,
    inbox: Receiver<i64>,
    control: Sender<i64>,
    expected: usize,
) {
    let n = boxes.len();
    let mut state = id as u64;
    let (mut sent, mut received, mut waiting, mut sum) = (0, 0, 0, 0);
    control.send_async(0).await.unwrap();
    loop {
        let msg = inbox.recv_async().await.unwrap();
        if msg == 0 && sent == rounds {
            break;
        }
        if msg > 0 {
            let sender = (msg - 1) as usize % n;
            received += 1;
            sum += msg;
            boxes[sender].send_async(-msg).await.unwrap();
        } else {
            assert_eq!(msg, -waiting);
            if sent == rounds {
                control.send_async(sent as i64).await.unwrap();
            } else {
                let peer = route(&mut state, id, n);
                waiting = (sent * n + id) as i64;
                sent += 1;
                boxes[peer - 1].send_async(waiting).await.unwrap();
            }
        }
    }
    assert_eq!(received, expected);
    control.send_async(sum).await.unwrap();
}

pub async fn run(n: usize, rounds: usize) -> (i64, u128) {
    let mut incoming = vec![0; n];
    for id in 1..=n {
        let mut state = id as u64;
        for _ in 0..rounds {
            incoming[route(&mut state, id, n) - 1] += 1;
        }
    }
    let (tx, rx) = flume::bounded(0);
    let (boxes, inboxes): (Vec<_>, Vec<_>) = incoming
        .iter()
        .map(|count| flume::bounded(n.min(count + 1)))
        .unzip();
    let boxes = Arc::new(boxes);
    for (i, inbox) in inboxes.into_iter().enumerate() {
        tokio::spawn(actor(
            i + 1,
            rounds,
            boxes.clone(),
            inbox,
            tx.clone(),
            incoming[i],
        ));
    }
    for _ in 0..n {
        rx.recv_async().await.unwrap();
    }
    let start = Instant::now();
    for mailbox in boxes.iter() {
        mailbox.send_async(0).await.unwrap();
    }
    let mut completed = 0;
    for _ in 0..n {
        completed += rx.recv_async().await.unwrap();
    }
    let ns = start.elapsed().as_nanos();
    for mailbox in boxes.iter() {
        mailbox.send_async(0).await.unwrap();
    }
    let mut sum = 0;
    for _ in 0..n {
        sum += rx.recv_async().await.unwrap();
    }
    let total = (n * rounds) as i64;
    assert_eq!(completed, total);
    assert_eq!(sum, total * (total + 1) / 2);
    (sum, ns)
}
