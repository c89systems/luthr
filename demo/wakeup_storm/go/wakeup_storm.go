package wakeup

import "pkt.systems/luthr/demo/common/go/rounds"

func Run(n, count int) (int64, int64, []int64) {
	return rounds.Run(n, count, false, func(id, round int) int64 {
		return int64((round-1)*n + id + 1)
	})
}
