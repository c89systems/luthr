package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"

	"pkt.systems/luthr/demo/big/go"
	"pkt.systems/luthr/demo/ping_pong/go"
	"pkt.systems/luthr/demo/thread_ring/go"
)

func positive(s string) int {
	n, err := strconv.Atoi(s)
	if err != nil || n <= 0 {
		panic("expected positive integer")
	}
	return n
}

func main() {
	actors, slots, steps := positive(os.Args[2]), positive(os.Args[3]), positive(os.Args[4])
	runtime.GOMAXPROCS(slots)
	var run func(int, int) (int64, int64)
	var warmup int
	switch os.Args[1] {
	case "big":
		run, warmup = big.Run, 10
	case "thread_ring":
		run, warmup = ring.Run, 31
	case "ping_pong":
		run, warmup = pingpong.Run, 2
	default:
		panic("unknown benchmark")
	}
	run(warmup, 1000)
	result, ns := run(actors, steps)
	fmt.Printf("%d\t%d\n", result, ns)
}
