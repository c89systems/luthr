using System.Diagnostics;
using System.Threading.Channels;

static class Big
{
    static int Route(ref long state, int id, int n)
    {
        state = state * 48271 % 2147483647;
        int peer = 1 + (int)(state % (n - 1));
        return peer >= id ? peer + 1 : peer;
    }

    static async Task Actor(int id, int n, int rounds, Channel<long>[] boxes,
                            ChannelWriter<long> control, int expected)
    {
        var inbox = boxes[id].Reader;
        long state = id, waiting = 0, sum = 0;
        int sent = 0, received = 0;
        await control.WriteAsync(0);
        while (true)
        {
            long msg = await inbox.ReadAsync();
            if (msg == 0 && sent == rounds) break;
            if (msg > 0)
            {
                int sender = 1 + (int)((msg - 1) % n);
                received++;
                sum += msg;
                await boxes[sender].Writer.WriteAsync(-msg);
            }
            else
            {
                if (msg != -waiting) throw new InvalidOperationException("unexpected reply");
                if (sent == rounds) await control.WriteAsync(sent);
                else
                {
                    int peer = Route(ref state, id, n);
                    waiting = (long)sent * n + id;
                    sent++;
                    await boxes[peer].Writer.WriteAsync(waiting);
                }
            }
        }
        if (received != expected) throw new InvalidOperationException("wrong inbound count");
        await control.WriteAsync(sum);
    }

    public static async Task<(long, long)> Run(int n, int rounds)
    {
        var incoming = new int[n + 1];
        for (int id = 1; id <= n; id++)
        {
            long state = id;
            for (int j = 0; j < rounds; j++)
                incoming[Route(ref state, id, n)]++;
        }
        var boxes = new Channel<long>[n + 1];
        var control = Channel.CreateBounded<long>(0);
        var workers = new Task[n];
        for (int id = 1; id <= n; id++)
            boxes[id] = Channel.CreateBounded<long>(Math.Min(n, incoming[id] + 1));
        for (int i = 0; i < n; i++)
        {
            int id = i + 1;
            workers[i] = Worker.Spawn(() => Actor(id, n, rounds, boxes, control.Writer, incoming[id]));
        }
        for (int i = 0; i < n; i++) await control.Reader.ReadAsync();
        long start = Stopwatch.GetTimestamp();
        for (int id = 1; id <= n; id++) await boxes[id].Writer.WriteAsync(0);
        long completed = 0;
        for (int i = 0; i < n; i++) completed += await control.Reader.ReadAsync();
        long ns = (long)Stopwatch.GetElapsedTime(start).TotalNanoseconds;
        for (int id = 1; id <= n; id++) await boxes[id].Writer.WriteAsync(0);
        long sum = 0, total = (long)n * rounds;
        for (int i = 0; i < n; i++) sum += await control.Reader.ReadAsync();
        await Task.WhenAll(workers);
        if (completed != total || sum != total * (total + 1) / 2)
            throw new InvalidOperationException("wrong Big result");
        return (sum, ns);
    }
}
