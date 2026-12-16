package big

import "time"

func route(state int64, id, n int) (int64, int) {
	state = state * 48271 % 2147483647
	peer := 1 + int(state%int64(n-1))
	if peer >= id {
		peer++
	}
	return state, peer
}

func actor(id, n, rounds int, boxes []chan int64, control chan<- int64, expected int) {
	inbox := boxes[id]
	state := int64(id)
	var sent, received int
	var waiting, sum int64
	control <- 0
	for {
		msg := <-inbox
		if msg == 0 && sent == rounds {
			break
		}
		if msg > 0 {
			sender := 1 + (msg-1)%int64(n)
			received++
			sum += msg
			boxes[sender] <- -msg
		} else {
			if msg != -waiting {
				panic("unexpected reply")
			}
			if sent == rounds {
				control <- int64(sent)
			} else {
				var peer int
				state, peer = route(state, id, n)
				waiting = int64(sent*n + id)
				sent++
				boxes[peer] <- waiting
			}
		}
	}
	if received != expected {
		panic("wrong inbound count")
	}
	control <- sum
}

func Run(n, rounds int) (int64, int64) {
	if n < 2 {
		panic("too few actors")
	}
	incoming := make([]int, n+1)
	for id := 1; id <= n; id++ {
		state := int64(id)
		for range rounds {
			var peer int
			state, peer = route(state, id, n)
			incoming[peer]++
		}
	}
	boxes := make([]chan int64, n+1)
	for id := 1; id <= n; id++ {
		boxes[id] = make(chan int64, min(n, incoming[id]+1))
	}
	control := make(chan int64)
	for id := 1; id <= n; id++ {
		go actor(id, n, rounds, boxes, control, incoming[id])
	}
	for range n {
		<-control
	}
	start := time.Now()
	for _, box := range boxes[1:] {
		box <- 0
	}
	var completed int64
	for range n {
		completed += <-control
	}
	ns := time.Since(start).Nanoseconds()
	for _, box := range boxes[1:] {
		box <- 0
	}
	var sum int64
	for range n {
		sum += <-control
	}
	total := int64(n) * int64(rounds)
	if completed != total || sum != total*(total+1)/2 {
		panic("wrong Big result")
	}
	return sum, ns
}
