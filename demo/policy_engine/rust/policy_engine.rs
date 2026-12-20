use crate::rounds;
use std::collections::HashMap;
use std::sync::{Arc, RwLock};

fn build(paths: &[Arc<str>], g: usize) -> (usize, HashMap<Arc<str>, (usize, usize)>) {
    let mut routes = HashMap::with_capacity(3584);
    for (k, path) in paths.iter().enumerate() {
        if k % 8 != 7 {
            routes.insert(
                path.clone(),
                ((k >> 3) & 3, g * 4096 + ((k + 137 * g) & 4095)),
            );
        }
    }
    (g, routes)
}

pub async fn run(n: usize, count: usize) -> rounds::Result {
    let paths: Vec<Arc<str>> = (0..4096)
        .map(|k| Arc::from(format!("/tenant/{k}")))
        .collect();
    let current = Arc::new(RwLock::new(build(&paths, 0)));
    let shared = current.clone();
    let result = rounds::run(n + 1, count, false, move |id, round| {
        if id == n {
            let next = build(&paths, round);
            let old = std::mem::replace(&mut *shared.write().unwrap(), next);
            drop(old);
            return 0;
        }
        let mut last = round - 1;
        let mut total = 0;
        for i in 0..4096 {
            let k = (4051 * i + 103 * id) & 4095;
            let (g, rule) = {
                let view = shared.read().unwrap();
                (view.0, view.1.get(&paths[k]).copied())
            };
            assert!(g >= last && g <= round);
            last = g;
            if let Some((role, route)) = rule {
                let tenant = route.wrapping_sub(137 * g) & 4095;
                assert!(route / 4096 == g && tenant == k && k % 8 != 7);
                total += if k & 3 < role { 403 } else { tenant + 1 };
            } else {
                assert_eq!(k % 8, 7);
                total += 404;
            }
        }
        assert_eq!(total, 5010432);
        total as i64
    })
    .await;
    assert_eq!(current.read().unwrap().0, count);
    result
}
