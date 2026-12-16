package snapshot

import (
	"sync/atomic"
	"time"
)

const size = 16384
const mask = size - 1

type snapshot struct {
	generation int
	routes     [size]int64
}

func build(g int) *snapshot {
	view := &snapshot{generation: g}
	for key := range size {
		view.routes[key] = int64(g*size + ((key + g*137) & mask))
	}
	return view
}

func Run(n, updates int) (int64, int64) {
	var current atomic.Pointer[snapshot]
	current.Store(build(0))
	starts := make([]chan int, n+1)
	done := make(chan int64, n+1)
	for id := range n + 1 {
		start := make(chan int, 1)
		starts[id] = start
		go func() {
			done <- 0
			for round := 1; round <= updates; round++ {
				if <-start != round {
					panic("unexpected round")
				}
				var sum int64
				if id == n {
					current.Store(build(round))
				} else {
					last := round - 1
					for i := range size {
						key := (i*4051 + id*103) & mask
						view := current.Load()
						g, v := view.generation, view.routes[key]
						decoded := (int(v) - g*137) & mask
						if g < last || g > round || int(v)/size != g || decoded != key {
							panic("inconsistent snapshot")
						}
						last = g
						sum += int64(decoded + 1)
					}
				}
				done <- sum
			}
		}()
	}
	for range starts {
		<-done
	}
	before := time.Now()
	var sum int64
	for round := 1; round <= updates; round++ {
		for _, start := range starts {
			start <- round
		}
		for range starts {
			sum += <-done
		}
		if current.Load().generation != round {
			panic("missing publication")
		}
	}
	ns := time.Since(before).Nanoseconds()
	if sum != int64(n)*int64(updates)*size*(size+1)/2 {
		panic("wrong key sum")
	}
	return sum, ns
}
