using System.Diagnostics;
using System.Threading.Channels;

static async Task Node(ChannelWriter<long> parent, long first, long size, int width)
{
    try
    {
        if (size == 1)
        {
            await parent.WriteAsync(first);
            return;
        }
        var replies = Channel.CreateBounded<long>(0);
        long step = size / 10;
        long sum = 0;
        for (int start = 0; start < 10; start += width)
        {
            for (int i = start; i < start + width; i++)
            {
                long offset = first + i * step;
                _ = Task.Run(() => Node(replies.Writer, offset, step, 10));
            }
            for (int i = 0; i < width; i++)
                sum += await replies.Reader.ReadAsync();
        }
        await parent.WriteAsync(sum);
    }
    catch (Exception error)
    {
        // The parent waits for a reply and cannot observe a detached task's fault.
        Console.Error.WriteLine(error);
        Environment.Exit(1);
    }
}

static async Task<(long, long)> Run(long size, int batch)
{
    var root = Channel.CreateBounded<long>(0);
    long start = Stopwatch.GetTimestamp();
    _ = Task.Run(() => Node(root.Writer, 0, size, batch));
    long sum = await root.Reader.ReadAsync();
    long ns = (long)Stopwatch.GetElapsedTime(start).TotalNanoseconds;
    if (sum != size * (size - 1) / 2)
        throw new InvalidOperationException("wrong Skynet sum");
    return (sum, ns);
}

long leaves = long.Parse(args[0]);
if (leaves is < 1 or > 1000000)
    throw new ArgumentOutOfRangeException(nameof(leaves));
for (long n = leaves; n > 1; n /= 10)
    if (n % 10 != 0) throw new ArgumentException("expected power of ten");
int slots = int.Parse(args[1]);
ThreadPool.GetMinThreads(out _, out int minIO);
ThreadPool.GetMaxThreads(out _, out int maxIO);
if (slots < 1 || !ThreadPool.SetMinThreads(slots, minIO) || !ThreadPool.SetMaxThreads(slots, maxIO))
    throw new InvalidOperationException("cannot set ThreadPool width");
int batch = int.Parse(args[2]);
if (batch < 1 || 10 % batch != 0) throw new ArgumentException("root batch must divide 10");
await Run(1000, batch);
var (result, elapsed) = await Run(leaves, batch);
Console.WriteLine($"{result}\t{elapsed}");
