package main

import (
	"bytes"
	"fmt"
	"os"
	"runtime"
	"strconv"

	"pkt.systems/luthr/demo/allocation_churn/go"
	"pkt.systems/luthr/demo/big/go"
	"pkt.systems/luthr/demo/bounded_buffer/go"
	"pkt.systems/luthr/demo/fairness/go"
	"pkt.systems/luthr/demo/mandelbrot/go"
	"pkt.systems/luthr/demo/ping_pong/go"
	"pkt.systems/luthr/demo/policy_engine/go"
	"pkt.systems/luthr/demo/snapshot/go"
	"pkt.systems/luthr/demo/thread_ring/go"
	"pkt.systems/luthr/demo/wakeup_storm/go"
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
	var timed func(int, int) (int64, int64, []int64)
	var expected int64
	var warmup int
	warmSteps := 1000
	switch os.Args[1] {
	case "big":
		run, warmup = big.Run, 10
	case "thread_ring":
		run, warmup = ring.Run, 31
	case "ping_pong":
		run, warmup = pingpong.Run, 2
	case "bounded_buffer":
		run, warmup, warmSteps = buffer.Run, 2, 1000
	case "snapshot":
		run, warmup, warmSteps = snapshot.Run, 2, 2
	case "mandelbrot":
		run, warmup, warmSteps = mandelbrot.Run, 32, 128
	case "policy_engine":
		timed, warmup, warmSteps, expected = policy.Run, 2, 2, 20041728
	case "fairness":
		timed, warmup, warmSteps, expected = fairness.Run, 2, 4, 36
	case "wakeup_storm":
		timed, warmup, warmSteps, expected = wakeup.Run, 32, 4, 8256
	case "allocation_churn":
		timed, warmup, warmSteps, expected = churn.Run, 2, 2, 31494016
	default:
		panic("unknown benchmark")
	}
	var result, ns int64
	if timed != nil {
		if check, _, _ := timed(warmup, warmSteps); check != expected {
			panic("wrong warmup checksum")
		}
		var samples []int64
		result, ns, samples = timed(actors, steps)
		if path := os.Getenv("BENCH_LATENCY_FILE"); path != "" {
			var buf bytes.Buffer
			for _, v := range samples {
				fmt.Fprintln(&buf, v)
			}
			if err := os.WriteFile(path, buf.Bytes(), 0644); err != nil {
				panic(err)
			}
		}
	} else {
		run(warmup, warmSteps)
		result, ns = run(actors, steps)
	}
	fmt.Printf("%d\t%d\n", result, ns)
}
