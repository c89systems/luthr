using System.Diagnostics;
using System.Threading.Channels;

record Measurement(long Result, long Elapsed, long[] Samples);

static class Rounds
{
    static async Task Work(int id, int count, ChannelReader<int> start,
                           ChannelWriter<long> done, Func<int, int, long> job)
    {
        await done.WriteAsync(0);
        for (int round = 1; round <= count; round++)
        {
            if (await start.ReadAsync() != round)
                throw new InvalidOperationException("unexpected round");
            await done.WriteAsync(job(id, round));
        }
    }

    public static async Task<Measurement> Run(int n, int count, bool probe, Func<int, int, long> job)
    {
        var starts = new Channel<int>[probe ? n+1 : n];
        var done = Channel.CreateBounded<long>(n);
        var tasks = new List<Task>();
        for (int i = 0; i < n; i++)
        {
            int id = i;
            var start = starts[i] = Channel.CreateBounded<int>(1);
            tasks.Add(Worker.Spawn(() => Work(id, count, start.Reader, done.Writer, job)));
        }
        var ping = probe ? Channel.CreateBounded<int>(1) : null;
        var reply = probe ? Channel.CreateBounded<long>(1) : null;
        if (probe)
        {
            starts[n] = ping;
            tasks.Add(Worker.Spawn(() => Work(n, count, ping.Reader, reply.Writer, (_, r) => r)));
            await reply.Reader.ReadAsync();
        }
        for (int i = 0; i < n; i++) await done.Reader.ReadAsync();
        var samples = new long[count];
        long sum = 0, before = Stopwatch.GetTimestamp();
        for (int round = 1; round <= count; round++)
        {
            int position = (round-1) % (n+1);
            if (probe) (starts[position], starts[n]) = (starts[n], starts[position]);
            long begin = Stopwatch.GetTimestamp();
            foreach (var start in starts) await start.Writer.WriteAsync(round);
            if (probe)
            {
                if (await reply.Reader.ReadAsync() != round)
                    throw new InvalidOperationException("wrong echo");
                samples[round-1] = (long)Stopwatch.GetElapsedTime(begin).TotalNanoseconds;
                (starts[position], starts[n]) = (starts[n], starts[position]);
            }
            for (int i = 0; i < n; i++) sum += await done.Reader.ReadAsync();
            if (!probe) samples[round-1] = (long)Stopwatch.GetElapsedTime(begin).TotalNanoseconds;
        }
        long ns = (long)Stopwatch.GetElapsedTime(before).TotalNanoseconds;
        await Task.WhenAll(tasks);
        return new Measurement(sum, ns, samples);
    }
}
