use std::env;
use std::io::Write;

#[path = "../../../allocation_churn/rust/allocation_churn.rs"]
mod allocation_churn;
#[path = "../../../fairness/rust/fairness.rs"]
mod fairness;
#[path = "../../../policy_engine/rust/policy_engine.rs"]
mod policy_engine;
mod rounds;
#[path = "../../../wakeup_storm/rust/wakeup_storm.rs"]
mod wakeup_storm;

#[path = "../../../big/rust/big.rs"]
mod big;
#[path = "../../../ping_pong/rust/ping_pong.rs"]
mod ping_pong;
#[path = "../../../thread_ring/rust/thread_ring.rs"]
mod thread_ring;

#[path = "../../../bounded_buffer/rust/bounded_buffer.rs"]
mod bounded_buffer;
#[path = "../../../mandelbrot/rust/mandelbrot.rs"]
mod mandelbrot;
#[path = "../../../snapshot/rust/snapshot.rs"]
mod snapshot;

fn main() {
    let mut args = env::args().skip(1);
    let name = args.next().unwrap();
    let n: usize = args.next().unwrap().parse().unwrap();
    let slots = args.next().unwrap().parse().unwrap();
    let steps: usize = args.next().unwrap().parse().unwrap();
    assert!(n >= 2 && steps > 0);
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(slots)
        .build()
        .unwrap();
    // Panics in spawned tasks would otherwise strand the coordinator.
    let report = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        report(info);
        std::process::exit(1);
    }));
    runtime.block_on(async {
        let timed = match name.as_str() {
            "policy_engine" => {
                assert_eq!(policy_engine::run(2, 2).await.0, 20041728);
                Some(policy_engine::run(n, steps).await)
            }
            "fairness" => {
                assert_eq!(fairness::run(2, 4).await.0, 36);
                Some(fairness::run(n, steps).await)
            }
            "wakeup_storm" => {
                assert_eq!(wakeup_storm::run(32, 4).await.0, 8256);
                Some(wakeup_storm::run(n, steps).await)
            }
            "allocation_churn" => {
                assert_eq!(allocation_churn::run(2, 2).await.0, 31494016);
                Some(allocation_churn::run(n, steps).await)
            }
            _ => None,
        };
        if let Some((result, elapsed, samples)) = timed {
            if let Some(path) = env::var_os("BENCH_LATENCY_FILE") {
                let mut file = std::io::BufWriter::new(std::fs::File::create(path).unwrap());
                for ns in samples {
                    writeln!(file, "{ns}").unwrap();
                }
                file.flush().unwrap();
            }
            println!("{result}\t{elapsed}");
            return;
        }
        let (result, elapsed) = match name.as_str() {
            "big" => {
                big::run(10, 1000).await;
                big::run(n, steps).await
            }
            "thread_ring" => {
                thread_ring::run(31, 1000).await;
                thread_ring::run(n, steps).await
            }
            "ping_pong" => {
                assert_eq!(n, 2);
                ping_pong::run(1000).await;
                ping_pong::run(steps).await
            }
            "bounded_buffer" => {
                bounded_buffer::run(2, 1000).await;
                bounded_buffer::run(n, steps).await
            }
            "snapshot" => {
                snapshot::run(2, 2).await;
                snapshot::run(n, steps).await
            }
            "mandelbrot" => {
                mandelbrot::run(32, 128).await;
                mandelbrot::run(n, steps).await
            }
            _ => panic!("unknown benchmark"),
        };
        println!("{result}\t{elapsed}");
    });
}
