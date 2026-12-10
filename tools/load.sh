#!/bin/sh
# Transport acceptance test: 1,000 idle workers, then misbehaving ones on top.
# Usage: tools/load.sh path/to/netload   (takes about 4 minutes)
set -eu
bin=$1
addr=127.0.0.1:17500
out=$(mktemp -d)

"$bin" server $addr 220 > "$out/server" &
server=$!
sleep 1
"$bin" healthy $addr 212 1000 > "$out/healthy" &
sleep 60 # idle only
"$bin" slow $addr 130 20 > "$out/slow" &
"$bin" dead $addr 130 50 > "$out/dead" &
"$bin" churn $addr 130 100 > "$out/churn" &
wait $server || { echo "server failed"; exit 1; }
wait

# mean and max CPU, and peak memory, between two times
window() {
    awk -v name="$1" -v from="$2" -v to="$3" '{
        for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
        if (v["t"] < from || v["t"] > to) next
        n++; cpu += v["cpu"]
        if (v["cpu"] > max) max = v["cpu"]
        if (v["rss_mb"] > rss) rss = v["rss_mb"]
    } END { printf "%-22s cpu mean %.2f%%  max %.2f%%  peak rss %.1f MB\n", name, cpu/n, max, rss }' "$out/server"
}
window "idle, first half" 10 35
window "idle, second half" 35 60
window "chaos, 1st third" 65 105
window "chaos, 2nd third" 105 145
window "chaos, last third" 145 185
window "after chaos" 198 208
echo "--- last server line with workers"
awk '/^t=20[0-9] /' "$out/server" | tail -1
echo "--- workers"
cat "$out/healthy" "$out/slow" "$out/dead" "$out/churn"
rm -r "$out"
