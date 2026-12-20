static class PolicyEngine
{
    readonly record struct Rule(int Role, int Route);
    sealed record View(int Generation, Dictionary<string, Rule> Routes);

    static View Build(string[] paths, int g)
    {
        var routes = new Dictionary<string, Rule>(3584);
        for (int k = 0; k < paths.Length; k++)
            if (k%8 != 7)
                routes.Add(paths[k], new Rule((k>>3)&3, g*4096 + ((k+137*g)&4095)));
        return new View(g, routes);
    }

    public static async Task<Measurement> Run(int n, int count)
    {
        var paths = Enumerable.Range(0, 4096).Select(k => $"/tenant/{k}").ToArray();
        var current = Build(paths, 0);
        var result = await Rounds.Run(n+1, count, false, (id, round) =>
        {
            if (id == n)
            {
                Volatile.Write(ref current, Build(paths, round));
                return 0;
            }
            int last = round-1, total = 0;
            for (int i = 0; i < 4096; i++)
            {
                int k = (4051*i + 103*id)&4095;
                var view = Volatile.Read(ref current);
                int g = view.Generation;
                if (g < last || g > round)
                    throw new InvalidOperationException("unexpected generation");
                last = g;
                if (!view.Routes.TryGetValue(paths[k], out var rule))
                {
                    if (k%8 != 7) throw new InvalidOperationException("missing route");
                    total += 404;
                    continue;
                }
                int tenant = (rule.Route - 137*g)&4095;
                if (rule.Route/4096 != g || tenant != k || k%8 == 7)
                    throw new InvalidOperationException("inconsistent route");
                total += (k&3) < rule.Role ? 403 : tenant+1;
            }
            if (total != 5010432) throw new InvalidOperationException("wrong policy result");
            return total;
        });
        if (Volatile.Read(ref current).Generation != count)
            throw new InvalidOperationException("missing publication");
        return result;
    }
}
