package mandelbrot

import "time"

const scale int64 = 1 << 24

func row(y, n, steps int64) int64 {
	b := (2*y - n) * scale / n
	var sum int64
	for col := int64(0); col < n; col++ {
		a := (3*col - 2*n) * scale / n
		var x, z, k int64
		for k < steps {
			xx, zz := x*x, z*z
			if xx+zz > 4*scale*scale {
				break
			}
			x, z = ((xx-zz)>>24)+a, ((2*x*z)>>24)+b
			k++
		}
		sum += k
	}
	return sum * (y + 1)
}

func Run(n, steps int) (int64, int64) {
	results := make(chan int64, n)
	before := time.Now()
	for y := range n {
		go func() { results <- row(int64(y), int64(n), int64(steps)) }()
	}
	var sum int64
	for range n {
		sum += <-results
	}
	ns := time.Since(before).Nanoseconds()
	if n == 32 && sum != 667940 {
		panic("invalid image")
	}
	return sum, ns
}
