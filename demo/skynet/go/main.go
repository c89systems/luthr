package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"
	"time"
)

func node(parent chan<- int64, first, size, width int64) {
	if size == 1 {
		parent <- first
		return
	}
	replies := make(chan int64)
	step := size / 10
	var sum int64
	for start := int64(0); start < 10; start += width {
		for i := start; i < start+width; i++ {
			go node(replies, first+i*step, step, 10)
		}
		for range width {
			sum += <-replies
		}
	}
	parent <- sum
}

func run(size, batch int64) (int64, int64) {
	root := make(chan int64)
	start := time.Now()
	go node(root, 0, size, batch)
	sum := <-root
	elapsed := time.Since(start)
	if sum != size*(size-1)/2 {
		panic("wrong Skynet sum")
	}
	return sum, elapsed.Nanoseconds()
}

func main() {
	leaves, err := strconv.ParseInt(os.Args[1], 10, 64)
	if err != nil || leaves < 1 || leaves > 1000000 {
		panic("invalid leaf count")
	}
	for n := leaves; n > 1; n /= 10 {
		if n%10 != 0 {
			panic("expected power of ten")
		}
	}
	slots, err := strconv.Atoi(os.Args[2])
	if err != nil || slots < 1 {
		panic("invalid slot count")
	}
	runtime.GOMAXPROCS(slots)
	batch, err := strconv.ParseInt(os.Args[3], 10, 64)
	if err != nil || batch < 1 || 10%batch != 0 {
		panic("root batch must divide 10")
	}
	run(1000, batch)
	sum, ns := run(leaves, batch)
	fmt.Printf("%d\t%d\n", sum, ns)
}
