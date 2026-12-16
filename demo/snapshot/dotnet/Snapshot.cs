using System.Diagnostics;
using System.Threading.Channels;

static class Snapshot
{
    const int Size = 16384, Mask = Size-1;
    sealed record View(int Generation, long[] Routes);

    static View Build(int generation)
    {
        long[] routes = new long[Size];
        for (int key = 0; key < Size; key++)
            routes[key] = generation*Size + ((key + generation*137) & Mask);
        return new View(generation, routes);
    }

    public static async Task<(long, long)> Run(int n, int updates)
    {
        var current = Build(0);
        var starts = new Channel<int>[n+1];
        var done = Channel.CreateBounded<long>(n+1);
        var tasks = new List<Task>();
        for (int i = 0; i <= n; i++)
        {
            int id = i;
            var start = starts[i] = Channel.CreateBounded<int>(1);
            tasks.Add(Worker.Spawn(async () =>
            {
                await done.Writer.WriteAsync(0);
                for (int round = 1; round <= updates; round++)
                {
                    if (await start.Reader.ReadAsync() != round)
                        throw new InvalidOperationException("unexpected round");
                    long sum = 0;
                    if (id == n)
                        Volatile.Write(ref current, Build(round));
                    else
                    {
                        int last = round-1;
                        for (int j = 0; j < Size; j++)
                        {
                            int key = (j*4051 + id*103) & Mask;
                            var view = Volatile.Read(ref current);
                            int g = view.Generation;
                            long value = view.Routes[key], decoded = (value - g*137) & Mask;
                            if (g < last || g > round || value / Size != g || decoded != key)
                                throw new InvalidOperationException("inconsistent snapshot");
                            last = g;
                            sum += decoded+1;
                        }
                    }
                    await done.Writer.WriteAsync(sum);
                }
            }));
        }
        foreach (var _ in starts) await done.Reader.ReadAsync();
        long before = Stopwatch.GetTimestamp(), checksum = 0;
        for (int round = 1; round <= updates; round++)
        {
            foreach (var start in starts) await start.Writer.WriteAsync(round);
            foreach (var _ in starts) checksum += await done.Reader.ReadAsync();
            if (Volatile.Read(ref current).Generation != round)
                throw new InvalidOperationException("missing publication");
        }
        long ns = (long)Stopwatch.GetElapsedTime(before).TotalNanoseconds;
        await Task.WhenAll(tasks);
        if (checksum != (long)n*updates*Size*(Size+1)/2)
            throw new InvalidOperationException("wrong key sum");
        return (checksum, ns);
    }
}
