static class Fairness
{
    public static Task<Measurement> Run(int n, int count) =>
        Rounds.Run(n, count, true, (id, round) =>
        {
            long seed = (round-1)*n + id+1, x = seed;
            for (int i = 0; i < 16384; i++) x = x*48271 % 2147483647;
            if (x != seed*1706997846 % 2147483647)
                throw new InvalidOperationException("wrong CPU result");
            return seed;
        });
}
