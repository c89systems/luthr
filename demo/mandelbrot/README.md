# Mandelbrot

```sh
make benchmark-mandelbrot BENCH_RUNTIMES="luthr go dotnet rust python3" BENCH_SLOTS="1 2 4 8"
```

Compute a square escape-time image with one scheduled task per row.
`MANDELBROT_SIZE` selects 32, 128, 512 (default) or 1,024 pixels per side.
The 32-pixel warmup runs before timing. The clock includes task creation,
all pixel calculations and result delivery through a queue sized to hold
one result per row. No image is rendered.

For column c and row r starting at zero, sample
`(-2 + 3*c/size, -1 + 2*r/size)`. Start at zero and iterate
`z = z*z + sample` up to 128 times, stopping when the squared magnitude
exceeds four. Components are signed integers in units of 2⁻²⁴.
After each complex multiplication, round each component down to that
grid using floor division or an arithmetic right shift. This fixes the
same boundary decisions for all runtimes.

The [runner](run.sh) checks a precomputed sum of iteration counts weighted
by one-based row number. Rows near the center generally take more work
than rows near the edges. See [shared settings](../README.md).
