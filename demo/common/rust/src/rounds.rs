use std::sync::Arc;
use std::time::Instant;

pub type Result = (i64, u128, Vec<u128>);

pub async fn run<F>(n: usize, count: usize, probe: bool, work: F) -> Result
where
    F: Fn(usize, usize) -> i64 + Send + Sync + 'static,
{
    let (done, results) = flume::bounded(n);
    let mut starts = Vec::with_capacity(n);
    let work = Arc::new(work);
    for id in 0..n {
        let (start, commands) = flume::bounded(1);
        starts.push(start);
        let work = work.clone();
        let done = done.clone();
        tokio::spawn(async move {
            done.send_async(0).await.unwrap();
            for round in 1..=count {
                assert_eq!(commands.recv_async().await.unwrap(), round);
                done.send_async(work(id, round)).await.unwrap();
            }
        });
    }
    let echo = if probe {
        let (ping, requests) = flume::bounded(1);
        let (reply, responses) = flume::bounded(1);
        tokio::spawn(async move {
            reply.send_async(0).await.unwrap();
            for _ in 0..count {
                reply
                    .send_async(requests.recv_async().await.unwrap())
                    .await
                    .unwrap();
            }
        });
        responses.recv_async().await.unwrap();
        starts.push(ping);
        Some(responses)
    } else {
        None
    };
    for _ in 0..n {
        results.recv_async().await.unwrap();
    }
    let mut samples = Vec::with_capacity(count);
    let mut sum = 0;
    let before = Instant::now();
    for round in 1..=count {
        let position = (round - 1) % (n + 1);
        if probe {
            starts.swap(position, n);
        }
        let start = Instant::now();
        for ch in &starts {
            ch.send_async(round).await.unwrap();
        }
        if let Some(reply) = &echo {
            assert_eq!(reply.recv_async().await.unwrap(), round);
            samples.push(start.elapsed().as_nanos());
            starts.swap(position, n);
        }
        for _ in 0..n {
            sum += results.recv_async().await.unwrap();
        }
        if !probe {
            samples.push(start.elapsed().as_nanos());
        }
    }
    (sum, before.elapsed().as_nanos(), samples)
}
