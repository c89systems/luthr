using System.Diagnostics;
using System.Threading.Channels;

static class PingPong
{
    public static async Task<(long, long)> Run(int n, int rounds)
    {
        if (n != 2) throw new ArgumentException("expected two actors");
        var request = Channel.CreateBounded<long>(0);
        var reply = Channel.CreateBounded<long>(0);
        var control = Channel.CreateBounded<long>(0);
        var ping = Worker.Spawn(async () =>
        {
            await control.Writer.WriteAsync(0);
            if (await reply.Reader.ReadAsync() != 0)
                throw new InvalidOperationException("unexpected start");
            for (long i = 1; i <= rounds; i++)
            {
                await request.Writer.WriteAsync(i);
                if (await reply.Reader.ReadAsync() != i)
                    throw new InvalidOperationException("wrong echo");
            }
            await control.Writer.WriteAsync(rounds);
        });
        var pong = Worker.Spawn(async () =>
        {
            await control.Writer.WriteAsync(0);
            for (int i = 0; i < rounds; i++)
                await reply.Writer.WriteAsync(await request.Reader.ReadAsync());
        });
        await control.Reader.ReadAsync();
        await control.Reader.ReadAsync();
        long start = Stopwatch.GetTimestamp();
        await reply.Writer.WriteAsync(0);
        long result = await control.Reader.ReadAsync();
        long ns = (long)Stopwatch.GetElapsedTime(start).TotalNanoseconds;
        await Task.WhenAll(ping, pong);
        if (result != rounds) throw new InvalidOperationException("wrong round count");
        return (result, ns);
    }
}
