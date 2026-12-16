package pingpong

import "time"

func Run(n, rounds int) (int64, int64) {
	if n != 2 {
		panic("expected two actors")
	}
	request, reply, control := make(chan int64), make(chan int64), make(chan int64)
	go func() {
		control <- 0
		if <-reply != 0 {
			panic("unexpected start")
		}
		for i := int64(1); i <= int64(rounds); i++ {
			request <- i
			if <-reply != i {
				panic("wrong echo")
			}
		}
		control <- int64(rounds)
	}()
	go func() {
		control <- 0
		for range rounds {
			reply <- <-request
		}
	}()
	<-control
	<-control
	start := time.Now()
	reply <- 0
	result := <-control
	ns := time.Since(start).Nanoseconds()
	if result != int64(rounds) {
		panic("wrong round count")
	}
	return result, ns
}
