using System.Diagnostics;
using System.Threading.Channels;

static class BoundedBuffer
{
    public static async Task<(long, long)> Run(int n, int items)
    {
        var buffer = Channel.CreateBounded<long>(64);
        var ready = Channel.CreateBounded<bool>(2*n);
        var start = Channel.CreateBounded<bool>(2*n);
        var sums = Channel.CreateBounded<long>(2*n);
        var squares = Channel.CreateBounded<long>(n);
        var tasks = new List<Task>();
        long total = n*items;
        for (int i = 0; i < n; i++)
        {
            long offset = i*items;
            tasks.Add(Worker.Spawn(async () =>
            {
                await ready.Writer.WriteAsync(true);
                await start.Reader.ReadAsync();
                for (int j = 1; j <= items; j++)
                    await buffer.Writer.WriteAsync(offset+j);
                await sums.Writer.WriteAsync(0);
            }));
            tasks.Add(Worker.Spawn(async () =>
            {
                long sum = 0, square = 0;
                await ready.Writer.WriteAsync(true);
                await start.Reader.ReadAsync();
                for (int j = 0; j < items; j++)
                {
                    long v = await buffer.Reader.ReadAsync();
                    if (v <= 0 || v > total) throw new InvalidOperationException("invalid ticket");
                    sum += v;
                    square += v*v;
                }
                await sums.Writer.WriteAsync(sum);
                await squares.Writer.WriteAsync(square);
            }));
        }
        for (int i = 0; i < 2*n; i++) await ready.Reader.ReadAsync();
        long before = Stopwatch.GetTimestamp();
        for (int i = 0; i < 2*n; i++) await start.Writer.WriteAsync(true);
        long tickets = 0, squared = 0;
        for (int i = 0; i < 2*n; i++) tickets += await sums.Reader.ReadAsync();
        for (int i = 0; i < n; i++) squared += await squares.Reader.ReadAsync();
        long ns = (long)Stopwatch.GetElapsedTime(before).TotalNanoseconds;
        await Task.WhenAll(tasks);
        if (tickets != total*(total+1)/2 || squared != total*(total+1)*(2*total+1)/6)
            throw new InvalidOperationException("invalid totals");
        return (tickets, ns);
    }
}
