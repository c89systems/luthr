# Input sorted by width, runtime and workload nanoseconds.
BEGIN {
    printf "runtime\tslots\tcompleted\tattempted\tmedian_ms"
    if (workload != "skynet") printf "\tmessages_per_s\tp95_ms"
    if (workload == "thread_ring") printf "\tns_per_hop"
    if (workload == "ping_pong") printf "\tns_per_round_trip"
    print ""
}

function summarize(    m, ns, median, rate, p95, step) {
    if (!total) return
    median = rate = p95 = step = "-"
    if (passed == total) {
        m = int((total + 1) / 2)
        ns = (times[m] + times[total+1-m]) / 2
        median = sprintf("%.6f", ns / 1000000)
        rate = sprintf("%.0f", units * 1000000000 / ns)
        step = sprintf("%.3f", ns / steps)
        if (total >= 20)
            p95 = sprintf("%.6f", times[int((95*total+99)/100)] / 1000000)
    }
    printf "%s\t%d\t%d\t%d\t%s", name, slots, passed, total, median
    if (workload != "skynet") printf "\t%s\t%s", rate, p95
    if (workload == "thread_ring" || workload == "ping_pong") printf "\t%s", step
    print ""
    passed = total = 0
}

name != $1 || slots != $5 { summarize(); name = $1; slots = $5 }
{ total++; if ($8 == "0") times[++passed] = $10 }
END { summarize() }
