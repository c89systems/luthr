package ring

import "time"

func member(id int, in <-chan int64, next, control chan<- int64) {
	control <- 0
	var count int64
	for {
		token := <-in
		if token < 0 {
			break
		}
		count++
		if token == 0 {
			control <- int64(id)
		} else {
			next <- token - 1
		}
	}
	control <- count
}

func Run(n, hops int) (int64, int64) {
	if n < 2 {
		panic("too few actors")
	}
	boxes := make([]chan int64, n)
	for i := range boxes {
		boxes[i] = make(chan int64)
	}
	control := make(chan int64)
	for i, box := range boxes {
		go member(i+1, box, boxes[(i+1)%n], control)
	}
	for range n {
		<-control
	}
	start := time.Now()
	boxes[0] <- int64(hops)
	winner := <-control
	ns := time.Since(start).Nanoseconds()
	for _, box := range boxes {
		box <- -1
	}
	var visits int64
	for range n {
		visits += <-control
	}
	if winner != int64(1+hops%n) || visits != int64(hops+1) {
		panic("wrong ring traversal")
	}
	return winner, ns
}
