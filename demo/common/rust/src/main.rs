use std::env;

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
