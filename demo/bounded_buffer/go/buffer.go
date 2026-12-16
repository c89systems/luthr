package buffer

import "time"

func Run(n, items int) (int64, int64) {
	buffer := make(chan int64, 64)
	ready, start := make(chan bool, 2*n), make(chan bool, 2*n)
	sums, squares := make(chan int64, 2*n), make(chan int64, n)
	total := int64(n * items)
	for i := range n {
		go func() {
			ready <- true
			<-start
			for j := 1; j <= items; j++ {
				buffer <- int64(i*items + j)
			}
			sums <- 0
		}()
		go func() {
			var sum, square int64
			ready <- true
			<-start
			for range items {
				v := <-buffer
				if v <= 0 || v > total {
					panic("invalid ticket")
				}
				sum += v
				square += v * v
			}
			sums <- sum
			squares <- square
		}()
	}
	for range 2 * n {
		<-ready
	}
	before := time.Now()
	for range 2 * n {
		start <- true
	}
	var sum, square int64
	for range 2 * n {
		sum += <-sums
	}
	for range n {
		square += <-squares
	}
	ns := time.Since(before).Nanoseconds()
	if sum != total*(total+1)/2 || square != total*(total+1)*(2*total+1)/6 {
		panic("invalid totals")
	}
	return sum, ns
}
