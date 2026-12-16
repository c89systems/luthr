int actors = int.Parse(args[1]);
int slots = int.Parse(args[2]);
int steps = int.Parse(args[3]);
if (actors < 2 || steps < 1)
    throw new ArgumentException("invalid workload");
ThreadPool.GetMinThreads(out _, out int minIO);
ThreadPool.GetMaxThreads(out _, out int maxIO);
if (slots < 1 || !ThreadPool.SetMinThreads(slots, minIO) || !ThreadPool.SetMaxThreads(slots, maxIO))
    throw new InvalidOperationException("cannot set ThreadPool width");

(int Warmup, Func<int, int, Task<(long, long)>> Run) benchmark = args[0] switch
{
    "big" => (10, Big.Run),
    "thread_ring" => (31, ThreadRing.Run),
    "ping_pong" => (2, PingPong.Run),
    _ => throw new ArgumentException("unknown benchmark")
};
await benchmark.Run(benchmark.Warmup, 1000);
var (result, elapsed) = await benchmark.Run(actors, steps);
Console.WriteLine($"{result}\t{elapsed}");

static class Worker
{
    // Propagate faults even if the coordinator is waiting for a message.
    public static Task Spawn(Func<Task> body) => Task.Run(async () =>
    {
        try { await body(); }
        catch (Exception error)
        {
            Console.Error.WriteLine(error);
            Environment.Exit(1);
        }
    });
}
