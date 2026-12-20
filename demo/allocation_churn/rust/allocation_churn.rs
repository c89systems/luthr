use crate::rounds;

struct Node {
    value: i64,
    left: Option<Box<Node>>,
    right: Option<Box<Node>>,
}

impl Node {
    fn new(base: i64, index: i64) -> Box<Self> {
        Box::new(Self {
            value: base + index,
            left: (index < 16).then(|| Self::new(base, 2 * index)),
            right: (index < 16).then(|| Self::new(base, 2 * index + 1)),
        })
    }

    fn total(&self) -> i64 {
        match (&self.left, &self.right) {
            (Some(l), Some(r)) => self.value + l.total() + r.total(),
            (None, None) => self.value,
            _ => unreachable!(),
        }
    }
}

pub async fn run(n: usize, count: usize) -> rounds::Result {
    rounds::run(n, count, false, move |id, round| {
        let base = ((round - 1) * n + id) as i64 * 64 * 31;
        let roots: Vec<_> = (0..64).map(|i| Node::new(base + i * 31, 1)).collect();
        roots.iter().rev().map(|tree| tree.total()).sum()
    })
    .await
}
