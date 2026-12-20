use flume::Sender;
use std::time::Instant;

fn spawn(parent: Sender<u64>, first: u64, size: u64, width: u64) {
    tokio::spawn(async move {
        let mut sum = first;
        if size > 1 {
            let (tx, rx) = flume::bounded(0);
            let step = size / 10;
            sum = 0;
            for start in (0..10).step_by(width as usize) {
                for i in start..start + width {
                    spawn(tx.clone(), first + i * step, step, 10);
                }
                for _ in 0..width {
                    sum += rx.recv_async().await.unwrap();
                }
            }
        }
        parent.send_async(sum).await.unwrap();
    });
}

async fn run(size: u64, batch: u64) -> (u64, u128) {
    let (tx, rx) = flume::bounded(0);
    let start = Instant::now();
    spawn(tx, 0, size, batch);
    let result = rx.recv_async().await.unwrap();
    let elapsed = start.elapsed().as_nanos();
    assert_eq!(result, size * (size - 1) / 2);
    (result, elapsed)
}

fn main() {
    let mut args = std::env::args().skip(1);
    let leaves: u64 = args.next().unwrap().parse().unwrap();
    let slots = args.next().unwrap().parse().unwrap();
    let batch: u64 = args.next().unwrap().parse().unwrap();
    assert!(batch > 0 && 10 % batch == 0);
    assert!((0..=6).any(|n| leaves == 10u64.pow(n)));
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(slots)
        .build()
        .unwrap();
    // A detached child that panics leaves its parent waiting for a reply.
    let report = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        report(info);
        std::process::exit(1);
    }));
    runtime.block_on(async {
        run(1000, batch).await;
        let (sum, ns) = run(leaves, batch).await;
        println!("{sum}\t{ns}");
    });
}
