using System.Diagnostics;
using System.Threading.Channels;

static class ThreadRing
{
    public static async Task<(long, long)> Run(int n, int hops)
    {
        var boxes = new Channel<long>[n];
        var control = Channel.CreateBounded<long>(0);
        var workers = new Task[n];
        for (int i = 0; i < n; i++)
            boxes[i] = Channel.CreateBounded<long>(0);
        for (int i = 0; i < n; i++)
        {
            int id = i + 1;
            var inbox = boxes[i];
            var next = boxes[id % n];
            workers[i] = Worker.Spawn(async () =>
            {
                await control.Writer.WriteAsync(0);
                long count = 0;
                while (true)
                {
                    long token = await inbox.Reader.ReadAsync();
                    if (token < 0) break;
                    count++;
                    if (token == 0) await control.Writer.WriteAsync(id);
                    else await next.Writer.WriteAsync(token - 1);
                }
                await control.Writer.WriteAsync(count);
            });
        }
        for (int i = 0; i < n; i++) await control.Reader.ReadAsync();
        long start = Stopwatch.GetTimestamp();
        await boxes[0].Writer.WriteAsync(hops);
        long winner = await control.Reader.ReadAsync();
        long ns = (long)Stopwatch.GetElapsedTime(start).TotalNanoseconds;
        foreach (var box in boxes) await box.Writer.WriteAsync(-1);
        long visits = 0;
        for (int i = 0; i < n; i++) visits += await control.Reader.ReadAsync();
        await Task.WhenAll(workers);
        if (winner != 1 + hops % n || visits != hops + 1)
            throw new InvalidOperationException("wrong ring traversal");
        return (winner, ns);
    }
}
