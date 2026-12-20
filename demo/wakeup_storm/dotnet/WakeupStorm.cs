static class WakeupStorm
{
    public static Task<Measurement> Run(int n, int count) =>
        Rounds.Run(n, count, false, (id, round) => (round-1)*n + id+1);
}
