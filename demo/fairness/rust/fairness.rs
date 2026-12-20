use crate::rounds;

pub async fn run(n: usize, count: usize) -> rounds::Result {
    rounds::run(n, count, true, move |id, round| {
        let seed = ((round - 1) * n + id + 1) as i64;
        let mut x = seed;
        for _ in 0..16384 {
            x = x * 48271 % 2147483647;
        }
        assert_eq!(x, seed * 1706997846 % 2147483647);
        seed
    })
    .await
}
