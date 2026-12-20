package churn

import "pkt.systems/luthr/demo/common/go/rounds"

type node struct {
	value       int64
	left, right *node
}

func tree(base, index int64) *node {
	t := &node{value: base + index}
	if index < 16 {
		t.left = tree(base, index*2)
		t.right = tree(base, index*2+1)
	}
	return t
}

func sum(t *node) int64 {
	if t.left == nil {
		return t.value
	}
	return t.value + sum(t.left) + sum(t.right)
}

func Run(n, count int) (int64, int64, []int64) {
	return rounds.Run(n, count, false, func(id, round int) int64 {
		base := int64((round-1)*n+id) * 64 * 31
		var roots [64]*node
		for i := range roots {
			roots[i] = tree(base+int64(i)*31, 1)
		}
		var total int64
		for i := len(roots) - 1; i >= 0; i-- {
			total += sum(roots[i])
		}
		return total
	})
}
