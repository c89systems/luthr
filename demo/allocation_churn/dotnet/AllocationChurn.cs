static class AllocationChurn
{
    sealed class Node
    {
        readonly long value;
        readonly Node left, right;

        public Node(long offset, int index)
        {
            value = offset+index;
            if (index < 16)
            {
                left = new Node(offset, index*2);
                right = new Node(offset, index*2+1);
            }
        }

        public long Total() => left == null ? value : value + left.Total() + right.Total();
    }

    public static Task<Measurement> Run(int n, int count) =>
        Rounds.Run(n, count, false, (id, round) =>
        {
            long offset = ((round-1)*n + id)*64L*31;
            var roots = new Node[64];
            for (int i = 0; i < roots.Length; i++) roots[i] = new Node(offset+i*31, 1);
            long total = 0;
            for (int i = roots.Length-1; i >= 0; i--) total += roots[i].Total();
            return total;
        });
}
