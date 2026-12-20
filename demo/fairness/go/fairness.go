package fairness

import "pkt.systems/luthr/demo/common/go/rounds"

func Run(n, count int) (int64, int64, []int64) {
	return rounds.Run(n, count, true, func(id, round int) int64 {
		seed := int64((round-1)*n + id + 1)
		x := seed
		for range 16384 {
			x = x * 48271 % 2147483647
		}
		if x != seed*1706997846%2147483647 {
			panic("wrong CPU result")
		}
		return seed
	})
}
