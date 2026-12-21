#!/bin/sh
# Upgrades a running cluster, with Docker: three masters, two workers, and two
# processes of a supervisor, of which one stands by.
# Usage: tools/test-upgrade.sh NEW NEXT   (programs, built with another
# -DATLAS_RELEASE; about 5 minutes). NEXT may speak a newer language, as from
# the same source with -DCMAKE_C_FLAGS=-DAT_PROTOCOL_VERSION=2.
# Touches only containers labelled atlas.cluster=atlas-upgrade.
#
# Not covered: programs that do not work are shell scripts, which Windows does
# not run, so that part runs on Linux only.
set -u
new=$(realpath "$1") next=$(realpath "$2")
cli=$new
dir=$(mktemp -d)
cluster=atlas-upgrade
label="label=atlas.cluster=$cluster"
image=busybox:1.36.0-musl
failures=0
api=127.0.0.1:17811 # the API of m1, where the supervisor's processes enter the cluster
case $new in *.exe) exe=.exe ;; *) exe= ;; esac # Windows runs no program without it
cd "$dir"
# This directory is the admin's computer.
export HOME=$dir USERPROFILE=$dir

atlas() { "$cli" "$@" 2>&1; }
containers() { docker ps "$@" --filter "$label" --format '{{.ID}} {{.Names}}' | sort; }
# The processes that a run starts, one per line: PID and program. A run that
# was cut off, so that cleanup did not happen, leaves them running, and they
# keep connecting to the next run's masters with another cluster's
# certificates. As the containers by their label, the next run ends them.
pids=${TMPDIR:-/tmp}/atlas-upgrade.pids
note() { # $! of a process that runs an Atlas program, and that program
    if [ -z "$exe" ]; then echo "$1 $(readlink -f "$2")" >>"$pids"; return; fi
    # Git Bash keeps a process of its own between it and a Windows program, and
    # its Windows PID is that process's until the program runs, then the
    # program's: either the program or its parent has it.
    powershell.exe -NoProfile -NonInteractive -Command "\$w = $(cat /proc/$1/winpid); \$path = '$(cygpath -w "$2")'
        for (\$i = 0; \$i -lt 50; \$i++) {
            \$p = Get-CimInstance Win32_Process -Filter \"ProcessId=\$w OR ParentProcessId=\$w\" | Where-Object { \$_.ExecutablePath -eq \$path } | Sort-Object { \$_.ProcessId -ne \$w } | Select-Object -First 1
            if (\$p) { \"\$(\$p.ProcessId) \$(\$p.ExecutablePath)\"; break }
            Start-Sleep -Milliseconds 100 }" | tr -d '\r' >>"$pids"
}
program_of() { # PID: the program that the process runs now, or nothing
    if [ -n "$exe" ]; then
        powershell.exe -NoProfile -NonInteractive -Command "(Get-CimInstance Win32_Process -Filter 'ProcessId=$1').ExecutablePath" | tr -d '\r'
    else readlink "/proc/$1/exe" 2>/dev/null | sed 's/ (deleted)$//'; fi
}
end_process() { # PID and program: ends it, with the process its keeper started, if any (docs/upgrade.md)
    # On Windows, what the keeper started ends with it (libuv puts it in a job).
    if [ -n "$exe" ]; then taskkill //F //T //PID "$1" >/dev/null 2>&1; return; fi
    for child in $(awk -v p="$1" '$4 == p { print $1 }' /proc/[0-9]*/stat 2>/dev/null); do
        [ "$(program_of "$child")" = "$2" ] && kill -9 "$child"
    done
    kill -9 "$1"
}
leftovers() { # ends what the last run left running: only processes that still run the program they were started with, as a PID may have been given to another since
    [ -f "$pids" ] || return 0
    while read -r pid program; do
        [ -n "$program" ] && [ "$(program_of "$pid")" = "$program" ] && end_process "$pid" "$program"
    done <"$pids"
    rm -f "$pids"
}
cleanup() {
    for p in m1 m2 m3 w1 w2 services standby; do eval "kill -9 \${pid_$p:-}" 2>/dev/null; done
    kill $(jobs -p) 2>/dev/null
    leftovers
    sleep 1
    docker rm -f $(docker ps -aq --filter "$label") >/dev/null 2>&1
    cd /; [ $failures -gt 0 ] || rm -rf "$dir"
}
trap cleanup EXIT
check() { # description, command...
    what=$1; shift
    if "$@" >check.log 2>&1; then echo "ok    $what"
    else echo "FAIL  $what"; failures=$((failures + 1)); sed 's/^/      /' check.log; fi
}
within() { # seconds, pattern, command...
    n=$(($1 * 2)); pattern=$2; shift 2
    while [ $n -ge 0 ]; do
        out=$("$@" 2>&1); echo "$out" | grep -Eq -- "$pattern" && return 0
        n=$((n - 1)); sleep 0.5
    done
    echo "$out"
    return 1
}
start() { # m1, m2, m3, w1, w2, services or standby: each is a server of its own, with its own program
    case $1 in
    m1) part=master settings="\"name\": \"m1\", \"new_cluster\": true, \"listen\": \"127.0.0.1:17801\", \"api\": \"$api\", \"web\": \"127.0.0.1:17821\"" ;;
    m?) part=master settings="\"name\": \"$1\", \"listen\": \"127.0.0.1:1780${1#m}\", \"api\": \"127.0.0.1:1781${1#m}\", \"web\": \"127.0.0.1:1782${1#m}\"" ;; # each master its own web page
    w?) part=worker settings="\"name\": \"$1\", \"keep\": 600" ;;
    services | standby) part=supervisor settings="\"master\": \"$api\", \"standby\": true" ;;
    esac
    case $1 in
    m[23]) settings="$settings, \"master\": \"127.0.0.1:17801\"" ;; # the first master
    w?) settings="$settings, \"masters\": [\"127.0.0.1:17801\", \"127.0.0.1:17802\", \"127.0.0.1:17803\"]" ;;
    esac
    printf '{ "tls": ".", %s }\n' "$settings" >$1/config.json # in place of what --create-config wrote
    (cd $1 && exec ./atlas$exe $part . 2>>log) &
    eval "pid_$1=$!"
    note $! "$dir/$1/atlas$exe"
}
stop() { eval "kill \$pid_$1; wait \$pid_$1" 2>/dev/null; }
leader() { atlas masters | sed -n 's/^\(m[123]\) .* leader .*/\1/p'; }
unharmed() { containers >now; diff before now; }
# A supervisor process that a newer instance has replaced stops, as when the
# leader changes; systemd starts it again (Restart=always), and so does this,
# not from within a check, which runs in a subshell.
revive() { for p in services standby; do eval "kill -0 \$pid_$p" 2>/dev/null || start $p; done; }
all_have() { # version, state
    list=$(atlas upgrade); echo "$list"
    [ $(echo "$list" | grep -c " $1 .*${2:-up to date}") = 7 ] && echo "all seven"
}
# A task that a person runs, which keeps running; its ID is in run-NAME.log.
runs() { # name
    "$cli" execute --image=$image --command="sleep 900" >run-$1.log 2>&1 &
    note $! "$cli"
    within 10 "cli/x-[0-9a-f]+ on .*: running" run_said $1
}
run_said() { tr -d '\r' <run-$1.log 2>/dev/null; } # name: what atlas execute has said
ran() { run_said $1 | grep -o -m 1 'cli/x-[0-9a-f]*'; } # name: its task
processes() { [ $(numbers | wc -l) = $1 ]; } # how many are known
kept_numbers() { sed -n 's/^Upgraded manager services, process \([0-9a-f]*\)\./\1/p' upgrade.log | sort | diff numbers-before -; }
numbers() { atlas upgrade | sed -n 's/^manager .* \([0-9a-f]\{16\}\) at .*/\1/p' | sort; } # of the processes
fake() { # what it does: a program that claims to be Atlas
    printf '#!/bin/sh\n# atlas-program release=6.6.6 platform=%s protocol=%s oldest=%s state=%s state-oldest=%s \n[ $1 = version ] && exit 0\n%s\n' $platform ${2:-$protocol} ${2:-$protocol} ${3:-$state} ${3:-$state} "$1" >fake
}

platform=$(grep -ao 'atlas-program release=[^ ]* platform=[^ ]*' "$new" | head -n 1 | sed 's/.*=//')
protocol=$(grep -ao 'atlas-program release=[^ ]* platform=[^ ]* protocol=[0-9]*' "$new" | head -n 1 | sed 's/.*=//')
state=$(grep -ao 'atlas-program release=[^ ]* platform=[^ ]* protocol=[0-9]* oldest=[0-9]* state=[0-9]*' "$new" | head -n 1 | sed 's/.*=//')

# ---- a cluster

leftovers
"$new" init other >/dev/null
"$new" init $cluster >/dev/null
"$new" cluster $cluster --master 127.0.0.1:17801 >/dev/null # before the masters run
"$new" admin --create alice >/dev/null
"$new" master --create-config m1 --new-cluster >/dev/null
for m in m2 m3; do "$new" master --create-config $m >/dev/null; done # they join by themselves
for w in w1 w2; do "$new" worker --create-config $w >/dev/null; done
"$new" supervisor --create-config services >/dev/null
cp -r services standby # the same supervisor: one process of it stands by
for p in m1 m2 m3 w1 w2 services standby; do cp "$new" $p/atlas$exe; done
docker rm -f $(docker ps -aq --filter "$label") >/dev/null 2>&1

start m1; sleep 3
for m in m2 m3; do start $m; done
for p in w1 w2 services; do start $p; done
sleep 3; start standby
check "three masters" within 15 "^m3 .* up +yes" atlas masters
check "and two workers" within 15 "w2 +up" atlas nodes
cat >services.json <<END2
{ "services": { "web": { "image": "$image", "count": 2, "memory": "16m",
    "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] } } }
END2
check "run a service" atlas deploy services.json
check "and a task" runs before
containers >before

# ---- atlas upgrade

vnew=$("$new" version | sed 's/Atlas \(.*\),.*/\1/') vnext=$("$next" version | sed 's/Atlas \(.*\),.*/\1/')
check "all servers can be looked at" all_have $vnew
check "something else is not sent" within 1 "is not an Atlas program" atlas upgrade services.json
check "both supervisor processes are known" processes 2
numbers >numbers-before
check "a program needs a signature" within 1 "which cluster" env HOME=$dir/elsewhere USERPROFILE=$dir/elsewhere "$cli" upgrade "$next"
mv ca-$cluster ca-own && cp -r ca-other ca-$cluster # another cluster's CA signs, in place of this one's
check "from the right key" within 2 "not signed by this cluster" atlas upgrade "$next"
rm -rf ca-$cluster && mv ca-own ca-$cluster
fake 'exit 1' $((protocol + 1))
check "nor one that speaks another language" within 1 "cannot work together" atlas upgrade fake
fake 'exit 1' $protocol $((state + 1))
check "nor one that saves something else" within 1 "cannot read what the masters" atlas upgrade fake
check "which changes nothing" all_have $vnew

check "an upgrade" atlas upgrade "$next"
cat check.log; cp check.log upgrade.log
check "both supervisor processes, with the numbers they had" kept_numbers
sleep 5; revive # after the leader's own upgrade
check "of everything" within 20 "all seven" all_have $vnext
check "no container has noticed" unharmed
check "tasks run" runs after
atlas stop $(ran after) >/dev/null; sleep 3
check "the service runs" within 20 "web +2 of 2" atlas status
check "managers are listed" within 5 "services +connected +2" "$next" managers
check "once more is no trouble" within 1 "runs Atlas $vnext" atlas upgrade "$next"
check "it stops the normal way" sh -c "kill $pid_w1; sleep 2; ! kill -0 $pid_w1 2>/dev/null"
start w1
check "and starts as the new program" within 20 "w1 .* $vnext .*up to date" atlas upgrade
containers >before

# ---- programs that do not work: shell scripts, which Windows does not run

if [ -z "$exe" ]; then
fake 'exit 1'
check "a program that does not start stops the upgrade" within 1 "has stopped. .*did not work" atlas upgrade fake
cat check.log
check "and is replaced by the old one" within 20 "all seven" all_have $vnext "not upgraded"
check "which still knows how new it is" [ "$(ls */atlas$exe.upgrade | wc -l)" = 7 -a -f "$(echo */atlas$exe.refused)" ]
check "and works" runs fake1
fake 'sleep 1000'
check "so does one that does nothing" within 1 "has stopped. .*did not work" atlas upgrade fake
check "which is replaced too" within 20 "all seven" all_have $vnext "not upgraded"
check "by one that works" runs fake2
atlas stop $(ran fake1) >/dev/null; atlas stop $(ran fake2) >/dev/null; sleep 3
check "no container has noticed" unharmed
else
    echo "skip  programs that do not work: shell scripts do not run on Windows"
fi

# ---- a server that is away

stop w2; stop standby
atlas upgrade "$new" >away.log
check "a server that is away is left out" grep -Eq "w2 .*not connected" away.log
check "a process that was not there is not known" processes 1
cat away.log
start w2; start standby
sleep 5; revive
check "and upgraded when it returns" within 40 "w2 .* $vnew .*up to date" atlas upgrade
check "as is a process that registers" within 40 "all seven" all_have $vnew
check "so that all are the same again" within 20 "all seven" all_have $vnew
check "no container has noticed" unharmed

# ---- other changes of leader

first=$(leader)
stop $first
check "the leader can go" within 15 "^m. .* leader" atlas masters
start $first
check "and return" within 15 "^$first .* up +yes" atlas masters
sleep 5; revive
check "and everything is still the same" within 20 "all seven" all_have $vnew
check "no container has noticed" unharmed

for p in w1 w2 services standby m1 m2 m3; do stop $p; done
grep -hE 'ERROR|runtime error|Sanitizer' */log && failures=$((failures + 1))
if [ $failures -gt 0 ]; then echo "$failures failed"; tail -n 25 */log; exit 1; fi
echo "all passed"
