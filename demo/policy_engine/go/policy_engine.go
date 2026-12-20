package policy

import (
	"pkt.systems/luthr/demo/common/go/rounds"
	"strconv"
	"sync/atomic"
)

type rule struct{ role, route int }
type view struct {
	generation int
	routes     map[string]rule
}

func build(paths []string, g int) *view {
	routes := make(map[string]rule, 3584)
	for k, path := range paths {
		if k%8 != 7 {
			routes[path] = rule{(k >> 3) & 3, g*4096 + ((k + 137*g) & 4095)}
		}
	}
	return &view{g, routes}
}

func Run(n, count int) (int64, int64, []int64) {
	paths := make([]string, 4096)
	for k := range paths {
		paths[k] = "/tenant/" + strconv.Itoa(k)
	}
	var current atomic.Pointer[view]
	current.Store(build(paths, 0))
	sum, ns, samples := rounds.Run(n+1, count, false, func(id, round int) int64 {
		if id == n {
			current.Store(build(paths, round))
			return 0
		}
		last, total := round-1, 0
		for i := range 4096 {
			k := (4051*i + 103*id) & 4095
			v := current.Load()
			g := v.generation
			if g < last || g > round {
				panic("unexpected generation")
			}
			last = g
			r, ok := v.routes[paths[k]]
			if !ok {
				if k%8 != 7 {
					panic("missing route")
				}
				total += 404
				continue
			}
			tenant := (r.route - 137*g) & 4095
			if r.route/4096 != g || tenant != k || k%8 == 7 {
				panic("inconsistent route")
			}
			if k&3 < r.role {
				total += 403
			} else {
				total += tenant + 1
			}
		}
		if total != 5010432 {
			panic("wrong policy result")
		}
		return int64(total)
	})
	if current.Load().generation != count {
		panic("missing publication")
	}
	return sum, ns, samples
}
