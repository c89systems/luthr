// Package rounds measures bursts of work with a barrier between releases.
package rounds

import "time"

func worker(start <-chan int, done chan<- int64, id, count int, work func(int, int) int64) {
	done <- 0
	for round := 1; round <= count; round++ {
		if <-start != round {
			panic("unexpected round")
		}
		done <- work(id, round)
	}
}

func Run(n, count int, probe bool, work func(int, int) int64) (int64, int64, []int64) {
	starts := make([]chan int, n)
	done := make(chan int64, n)
	for id := range n {
		starts[id] = make(chan int, 1)
		go worker(starts[id], done, id, count, work)
	}
	var reply chan int64
	if probe {
		ping := make(chan int, 1)
		starts = append(starts, ping)
		reply = make(chan int64, 1)
		go worker(ping, reply, n, count, func(_, round int) int64 { return int64(round) })
		<-reply
	}
	for range n {
		<-done
	}
	samples := make([]int64, count)
	var sum int64
	before := time.Now()
	for round := 1; round <= count; round++ {
		position := (round - 1) % (n + 1)
		if probe {
			starts[position], starts[n] = starts[n], starts[position]
		}
		start := time.Now()
		for _, ch := range starts {
			ch <- round
		}
		if probe {
			if <-reply != int64(round) {
				panic("wrong echo")
			}
			samples[round-1] = time.Since(start).Nanoseconds()
			starts[position], starts[n] = starts[n], starts[position]
		}
		for range n {
			sum += <-done
		}
		if !probe {
			samples[round-1] = time.Since(start).Nanoseconds()
		}
	}
	return sum, time.Since(before).Nanoseconds(), samples
}
