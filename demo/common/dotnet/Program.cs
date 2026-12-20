int actors = int.Parse(args[1]);
int slots = int.Parse(args[2]);
int steps = int.Parse(args[3]);
if (actors < 2 || steps < 1)
    throw new ArgumentException("invalid workload");
ThreadPool.GetMinThreads(out _, out int minIO);
ThreadPool.GetMaxThreads(out _, out int maxIO);
if (slots < 1 || !ThreadPool.SetMinThreads(slots, minIO) || !ThreadPool.SetMaxThreads(slots, maxIO))
    throw new InvalidOperationException("cannot set ThreadPool width");

(int Warmup, int WarmSteps, long Expected, Func<int, int, Task<Measurement>> Run) timed = args[0] switch
{
    "policy_engine" => (2, 2, 20041728, PolicyEngine.Run),
    "fairness" => (2, 4, 36, Fairness.Run),
    "wakeup_storm" => (32, 4, 8256, WakeupStorm.Run),
    "allocation_churn" => (2, 2, 31494016, AllocationChurn.Run),
    _ => default
};
if (timed.Run != null)
{
    if ((await timed.Run(timed.Warmup, timed.WarmSteps)).Result != timed.Expected)
        throw new InvalidOperationException("wrong warmup checksum");
    var measurement = await timed.Run(actors, steps);
    if (Environment.GetEnvironmentVariable("BENCH_LATENCY_FILE") is string path)
        File.WriteAllLines(path, measurement.Samples.Select(ns => ns.ToString()));
    Console.WriteLine($"{measurement.Result}\t{measurement.Elapsed}");
    return;
}

(int Warmup, int WarmSteps, Func<int, int, Task<(long, long)>> Run) benchmark = args[0] switch
{
    "big" => (10, 1000, Big.Run),
    "thread_ring" => (31, 1000, ThreadRing.Run),
    "ping_pong" => (2, 1000, PingPong.Run),
    "bounded_buffer" => (2, 1000, BoundedBuffer.Run),
    "snapshot" => (2, 2, Snapshot.Run),
    "mandelbrot" => (32, 128, Mandelbrot.Run),
    _ => throw new ArgumentException("unknown benchmark")
};
await benchmark.Run(benchmark.Warmup, benchmark.WarmSteps);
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
