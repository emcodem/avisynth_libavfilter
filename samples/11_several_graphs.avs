# One slow filter on several cores: four graphs, each makes every fourth frame. Needs Prefetch.
# Only for filters that look at the current picture alone (not hqdn3d, yadif, ...) and without n or t in expressions.
# Some filters are faster with one graph and their own threads (bilateral): measure.
Import(ScriptDir() + "load.avsi")

function Lavfi4(clip c, string graph)
{
    return Interleave(c.SelectEvery(4, 0).Lavfi(graph, threads=1), c.SelectEvery(4, 1).Lavfi(graph, threads=1),
        \             c.SelectEvery(4, 2).Lavfi(graph, threads=1), c.SelectEvery(4, 3).Lavfi(graph, threads=1))
}

TestClip().Lavfi4("sab")
Prefetch(8)
