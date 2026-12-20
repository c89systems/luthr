use crate::rounds;

pub async fn run(n: usize, count: usize) -> rounds::Result {
    rounds::run(n, count, false, move |id, round| {
        ((round - 1) * n + id + 1) as i64
    })
    .await
}
