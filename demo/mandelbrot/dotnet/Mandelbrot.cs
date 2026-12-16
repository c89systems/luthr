using System.Diagnostics;
using System.Threading.Channels;

static class Mandelbrot
{
    const long Scale = 1L << 24;
    static long Row(long y, long n, int steps)
    {
        long b = (2*y-n)*Scale/n, sum = 0;
        for (long col = 0; col < n; col++)
        {
            long a = (3*col-2*n)*Scale/n;
            long x = 0, z = 0, k = 0;
            while (k < steps)
            {
                long xx = x*x, zz = z*z;
                if (xx+zz > 4*Scale*Scale) break;
                (x, z) = (((xx-zz) >> 24)+a, ((2*x*z) >> 24)+b);
                k++;
            }
            sum += k;
        }
        return sum*(y+1);
    }

    public static async Task<(long, long)> Run(int n, int steps)
    {
        var results = Channel.CreateBounded<long>(n);
        var tasks = new Task[n];
        long before = Stopwatch.GetTimestamp();
        for (int i = 0; i < n; i++)
        {
            int y = i;
            tasks[i] = Worker.Spawn(async () => await results.Writer.WriteAsync(Row(y, n, steps)));
        }
        long sum = 0;
        for (int i = 0; i < n; i++) sum += await results.Reader.ReadAsync();
        long ns = (long)Stopwatch.GetElapsedTime(before).TotalNanoseconds;
        await Task.WhenAll(tasks);
        if (n == 32 && sum != 667940) throw new InvalidOperationException("invalid image");
        return (sum, ns);
    }
}
