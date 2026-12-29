#!/bin/sh
# End-to-end test: masters and two workers running real containers.
# Usage: tools/e2e.sh BUILD_DIR   (needs Docker and Python; takes about 25 minutes;
# a Docker that is elsewhere must see the same files, in $TMPDIR)
# Touches only containers labelled atlas.cluster=atlas-e2e.
set -u
bin=$(cd "$1" && pwd)
script=$(cd "$(dirname "$0")" && pwd)/e2e.sh
dir=$(mktemp -d)
cluster=atlas-e2e
port=17700
api1=127.0.0.1:17711 api2=127.0.0.1:17712 api3=127.0.0.1:17713 # where managers reach each master
web1=127.0.0.1:17731 web2=127.0.0.1:17732 web3=127.0.0.1:17733 # where each master serves the web page
label="label=atlas.cluster=$cluster"
image=busybox:1.36.0-musl
failures=0
patience=5 # seconds until a node is lost
services=
xpids= # of atlas execute, in the background
MSYS_NO_PATHCONV=1
masters=127.0.0.1:$port # where commands find the masters; all three, once there are
export MSYS_NO_PATHCONV
cd "$dir" # certificates are in directories here, by their role or name
# The admin's computer, and a person's. Not the home directory of whoever runs
# this: they may use a real one.
mkdir "$dir/admin-home" "$dir/home"
admin_home=$(cygpath -w "$dir/admin-home" 2>/dev/null || echo "$dir/admin-home")
home=$(cygpath -w "$dir/home" 2>/dev/null || echo "$dir/home")
admin() { (HOME=$admin_home USERPROFILE=$admin_home "$bin/atlas" "$@" 2>&1 | tr -d '\r'); }
person() { (cd /; HOME=$home USERPROFILE=$home "$bin/atlas" "$@" 2>&1 | tr -d '\r'); }

# Writes the settings in a part's folder, in place of those that --create-config
# wrote. Paths in them are as seen from the folder.
settings() { # folder, the members of the JSON object
    mkdir -p "$dir/$1"
    printf '{ %s }\n' "$2" >"$dir/$1/config.json"
}
start_master() {
    settings m1 "\"tls\": \".\", \"new_cluster\": true, \"listen\": \"127.0.0.1:$port\", \"api\": \"0.0.0.0:${api1#*:}\", \"api_advertise\": \"$api1\", \"web\": \"$web1\",
        \"journal\": \"../atlas.journal\", \"lost_after\": $patience, \"compact\": \"4k\""
    "$bin/atlas" master "$host/m1" 2>>"$dir/master.log" &
    master=$!
}
# The second node has volumes. Docker for Windows wants Windows paths.
host=$(cygpath -m "$dir" 2>/dev/null || echo "$dir")
mkdir "$dir/data"
worker_masters="\"$masters\"" # those that the workers know, as JSON
start_worker() { # number, and how many seconds it keeps an ended container: 4 if not given
    settings e2e-$1 "\"name\": \"e2e-$1\", \"tls\": \".\", \"masters\": [$worker_masters],
        \"cpu\": 1, \"memory\": \"512m\", \"keep\": ${2:-4}, \"address\": \"10.9.0.$1\", \"attributes\": { \"rack\": \"r$1\" },
        \"volumes\": { $([ $1 = 1 ] || echo "\"e2e-data\": \"$host/data\", \"e2e-gone\": \"$host/gone\"") }"
    "$bin/atlas" worker e2e-$1 2>>"$dir/worker$1.log" &
    eval "worker$1=$!"
}
start_services() { # the API of the master it enters at; m1's if not given
    settings supervisor "\"tls\": \"../services\", \"master\": \"${1:-$api1}\", \"services\": \"../services.json\""
    "$bin/atlas" supervisor "$host/supervisor" 2>>"$dir/services.log" &
    services=$!
}
# Describes a service that stops quickly when asked to.
service() { # count, image, version, more JSON
    cat >"$dir/services.json" <<END
{ "services": { "web": { "image": "$2", "count": $1, "memory": "16m", "env": { "V": "$3" },
    "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] ${4:-} } } }
END
}
copies() { echo "copies: $(atlas tasks | grep "services/web.* running" | grep -c "${1:-}")"; }
versions() { docker inspect -f '{{.Config.Env}}' $(containers | grep T-web); }
# Each set of certificates is a person with a home directory of their own, in
# which atlas cluster was run once: "" has none. They enter the cluster at
# $entry, and from then on know where its masters are.
entry=$masters
winpath() { cygpath -w "$1" 2>/dev/null || echo "$1"; }
# A home is kept only once it is set up: one asked for before its certificates
# exist is tried again next time, so that the first failure does not spread.
home_of() { # certificates, and optionally another master to enter at: prints that home, made the first time
    _h="$dir/as-${1:-none}${2:+-at-${2##*:}}"
    if [ ! -d "$_h" ]; then
        rm -rf "$_h.new"; mkdir "$_h.new"
        case $1 in stranger) _c=other ;; *) _c=$cluster ;; esac # whose CA made them
        if HOME=$(winpath "$_h.new") USERPROFILE=$(winpath "$_h.new") "$bin/atlas" cluster $_c --master ${2:-$entry} >/dev/null &&
            { [ -z "$1" ] || HOME=$(winpath "$_h.new") USERPROFILE=$(winpath "$_h.new") "$bin/atlas" admin --use "$host/$1" >/dev/null; }; then
            mv "$_h.new" "$_h"
        fi
    fi
    if [ -d "$_h" ]; then winpath "$_h"; else winpath "$_h.new"; fi
}
as() { # certificates, command...
    _home=$(home_of "$1"); shift
    HOME=$_home USERPROFILE=$_home "$bin/atlas" "$@"
}
enters_at() { # a master, command...: the admin, who enters the cluster there
    _home=$(home_of admin "$1"); shift
    HOME=$_home USERPROFILE=$_home "$bin/atlas" "$@" 2>&1 | tr -d '\r'
}
atlas() { as admin "$@" 2>&1 | tr -d '\r'; }
containers() { docker ps "$@" --filter "$label" --format '{{.Names}}'; }
cleanup() {
    kill -9 $master ${m1:-} ${m2:-} ${m3:-} $worker1 $worker2 ${worker3:-} ${worker4:-} ${worker5:-} $services $xpids 2>/dev/null
    docker rm -f $(containers -a) atlas-e2e-registry >/dev/null 2>&1
    [ $failures -gt 0 ] || { sleep 1; cd /; rm -rf "$dir"; }
}
trap cleanup EXIT

check() { # description, command...
    what=$1; shift
    if "$@" >/dev/null 2>&1; then echo "ok    $what"
    else echo "FAIL  $what"; failures=$((failures + 1)); atlas tasks --all | sed 's/^/      /'; fi
}
# The command's output must contain the pattern, within a number of seconds.
within() { # seconds, pattern, command...
    n=$(($1 * 2)); pattern=$2; shift 2
    while [ $n -ge 0 ]; do
        "$@" 2>&1 | grep -Eq -- "$pattern" && return 0
        n=$((n - 1)); sleep 0.5
    done
    return 1
}
absent() { # seconds, pattern, command...
    n=$(($1 * 2)); pattern=$2; shift 2
    while [ $n -ge 0 ]; do
        "$@" 2>&1 | grep -Eq -- "$pattern" || return 0
        n=$((n - 1)); sleep 0.5
    done
    return 1
}
# A task is named as the test calls it. People run tasks with atlas execute,
# and Atlas chooses their IDs: execute remembers one as x_NAME. The test's own
# manager, tester, claims tasks through the API, with their names as IDs.
owned() { eval "_id=\${x_$1:-}"; if [ "$_id" ]; then echo "cli/$_id"; else echo "tester/$1"; fi; }
xid() { eval "echo \${x_$1:-}"; }
task() { within "$1" "$(owned $2) .* $3" atlas tasks --all; }
# atlas execute, in the background, until its task has an ID; what it says is
# in x-NAME.log, and its process is xpid_NAME.
execute() { # name, options...
    _name=$1; shift
    as admin execute "$@" >"$dir/x-$_name.log" 2>&1 &
    eval "xpid_$_name=$!"
    xpids="$xpids $!"
    _tries=60
    while [ $_tries -gt 0 ] && ! grep -q "^cli/x-" "$dir/x-$_name.log"; do
        eval "kill -0 \$xpid_$_name" 2>/dev/null || break
        sleep 0.25; _tries=$((_tries - 1))
    done
    eval "x_$_name=$(grep -o -m 1 'cli/x-[0-9a-f]*' "$dir/x-$_name.log" | cut -d/ -f2)"
}
# The same, until it has ended: its exit status is xcode_NAME.
execute_wait() { # name, options...
    execute "$@"
    eval "wait \$xpid_$1; xcode_$1=\$?"
}
said() { tr -d '\r' <"$dir/x-$1.log"; } # what atlas execute NAME has said
exit_was() { eval "[ \"\${xcode_$1:-}\" = $2 ]"; } # name, exit status

docker rm -f $(containers -a) >/dev/null 2>&1
docker rmi $image >/dev/null 2>&1
# Set up as docs/setup.md says, before any master runs.
admin init $cluster >/dev/null
check "atlas cluster needs no master yet" within 0 "$cluster is now the current cluster" admin cluster $cluster --master $masters
check "atlas admin --create makes the first identity yours" within 0 "It is yours" admin admin --create me
cp -r me-$cluster admin
check "atlas cluster lists the clusters" within 0 "^\* $cluster +$masters" admin cluster
admin master --create-config m1 --new-cluster >/dev/null
check "a master's folder says where it is" grep -q "\"address\": \"$masters\"" m1/config.json
check "and that it starts the cluster" grep -q '"new_cluster": true' m1/config.json
for m in 2 3; do admin master --create-config m$m >/dev/null; done
check "only one starts it" [ -z "$(grep new_cluster m2/config.json)" ]
check "the others need no address: it is where they connect from" [ -z "$(grep address m2/config.json)" ]
check "they know where to ask to join: the first master" grep -q "\"master\": \"$masters\"" m2/config.json
check "and only that one" [ -z "$(grep '"masters"' m2/config.json)" ]
check "the first one asks no master" [ -z "$(grep '"master"' m1/config.json)" ]
admin worker --create-config e2e-1 >/dev/null
admin worker --create-config e2e-2 >/dev/null
check "the others know where the masters are" grep -q "$masters" e2e-1/config.json
admin supervisor --create-config services >/dev/null
check "atlas admin --create replaces nothing" within 0 "me-$cluster is here already" admin admin --create me
check "and makes another to give away" within 0 "Give it to bob" admin admin --create bob
check "and keeps the CA it has" within 0 "remembers the cluster $cluster" admin init $cluster
cp -r ca-$cluster ca-third
check "but refuses the CA of another cluster" within 0 "not the CA of the cluster third" admin init third
admin init other >/dev/null
check "another cluster does not become the current one" within 0 "^\* $cluster" admin cluster
admin cluster other >/dev/null
check "without a master known, a new cluster's master has its address to fill in" within 0 'First fill in "address"' admin master --create-config m0 --new-cluster
check "and it is commented out" grep -q '// "address"' m0/config.json
rm -rf m0
# A person of the other cluster, which never runs: its CA makes them.
admin cluster other --master 127.0.0.1:1 >/dev/null
admin admin --create me >/dev/null
admin cluster $cluster >/dev/null
cp -r me-other stranger

start_master; start_worker 1; start_worker 2

check "both nodes connect" within 15 "e2e-1 +up" atlas nodes
check "both nodes connect (2)" within 15 "e2e-2 +up" atlas nodes

# The manager API, over TLS. The test's manager checks a master's certificate
# as every manager does: by the cluster's CA and the name atlas-master.
python=$(command -v python >/dev/null && echo python || echo python3)
cp "${script%/*}/e2e-api.py" .
api_call() { $python e2e-api.py "$@" 2>&1 | tr -d '\r'; }
# The test's own manager claims a task, given as JSON, at whichever master lets it in.
tester() { $python e2e-api.py run $api1,$api2,$api3 tester "$@" 2>&1 | tr -d '\r'; }
admin manager --create-config apitest >/dev/null
api_call tls $api1 apitest e2e-1 >api.out
check "the manager API takes no plain HTTP" grep -q "^plain: refused" api.out
check "nor a manager without a certificate" grep -q "^nocert: refused" api.out
check "a master's certificate is not checked by its address" grep -q "^address-name: refused" api.out
check "a manager subscribes, as its certificate says" grep -q "^subscribe: 200 apitest" api.out
check "it is told no list of masters" grep -q "^masters: none" api.out
check "but the instances that the cluster has been, up to this one" grep -q "^history: whole 1" api.out
check "and then that it has been told everything" grep -q "^ready: True" api.out
check "including which managers are connected, itself too" grep -q "^managers: apitest=connected$" api.out
check "it cannot say that it is another" grep -q "^other-id: 403" api.out
check "a call names its stream" grep -q "^call: 202" api.out
check "a worker's certificate does not make a manager" grep -q "^worker: 403" api.out
check "the same instance subscribing again replaces its old stream" grep -q "^again: 200 replaced$" api.out
check "a new instance fences the old one" grep -q "^newer: 200 fenced$" api.out

# A manager of one's own: the example, which runs jobs. It reads its folder's
# config.json, and uses the API as any manager does; Atlas does not start it.
examples=${script%/*}/../examples
admin manager --create-config batch >/dev/null
check "its folder says who it is and where the master is" grep -q '"master": "127.0.0.1:7401"' batch/config.json
sed -i "s/127.0.0.1:7401/$api1/" batch/config.json
cp "$examples/batch.py" batch/
job() { echo "{ \"id\": \"$1\", \"image\": \"$image\", \"cpu\": 0.5, \"memory\": 16777216, \"args\": [\"sh\", \"-c\", \"sleep $2; exit $3\"] }"; }
echo "[$(job j1 1 0), $(job j2 1 0), $(job j3 1 0), $(job j4 1 0), $(job j5 1 0), $(job j6 1 3)]" >batch/jobs.json
batch_args="batch/batch.py batch batch/jobs.json batch/results.txt"
run_batch() { timeout 120 $python $batch_args 2>>batch.log; }
ran() { grep -v ' started ' "batch/results.txt" | sort | tr -d '\r' | sed 's/ *$//' | tr '\n' ','; }
check "a manager of one's own runs" run_batch
check "it has run every job once" [ "$(ran)" = "j1 exited 0,j2 exited 0,j3 exited 0,j4 exited 0,j5 exited 0,j6 exited 3," ]
check "and knows the results after a restart" run_batch
check "without running anything again" [ "$(ran | tr ',' '\n' | wc -l)" = 6 ]

# It is killed, and later the master, while jobs run.
rm batch/results.txt
echo "[$(job k1 6 0), $(job k2 6 0), $(job k3 1 0), $(job k4 12 0), $(job k5 1 0), $(job k6 1 0)]" >batch/jobs.json
$python $batch_args 2>>batch.log &
batch=$!
check "it runs other jobs" within 15 "batch/k4 .* running" atlas tasks
kill -9 $batch; wait $batch 2>/dev/null
check "which keep running when it is gone" within 1 "batch/k4 .* running" atlas tasks
run_batch & batch=$!
check "it starts again" within 10 "batch/k6 .* (running|starting|exited)" atlas tasks --all
kill -9 $master; wait $master 2>/dev/null
sleep 2
start_master
wait $batch; code=$?
check "it goes on when the master returns" [ $code = 0 ]
check "every job has run once" [ "$(ran)" = "k1 exited 0,k2 exited 0,k3 exited 0,k4 exited 0,k5 exited 0,k6 exited 0," ]

# Mistakes are refused at once, or answered on the stream.
api_call wrong $api1 apitest >wrong.out
check "a manager is told what it did wrong" grep -q '^notjson: 400 .*"invalid"' wrong.out
check "also with a claim" grep -q '^noimage: 400 .*"invalid".*has no ."image' wrong.out
check "or if the master refuses one" grep -q '^event: .*"claim".*"id":8.*no_node.*"task":"x"' wrong.out
check "or if there is no such task" grep -q '^event: .*"log".*"task":"nothing","error"' wrong.out
check "what people run is not for a manager" grep -q '^execute: 400 .*"invalid".*there is claim, stop' wrong.out

# Two with the same ID: the second stands by until the first is gone.
rm batch/results.txt
echo "[$(job w1 20 0)]" >batch/jobs.json
$python $batch_args 2>>batch.log &
batch=$!
check "one runs a job" within 15 "batch/w1 .* running" atlas tasks
run_batch & second=$!
check "a second one waits" within 10 "standing by" tail -n 3 batch.log
kill -9 $batch; wait $batch 2>/dev/null
wait $second; code=$?
check "until the first is gone, and then takes over" [ $code = 0 ]
check "and the job" [ "$(ran)" = "w1 exited 0," ]

# Managers are listed, and one that is gone can be removed.
echo "[$(job r1 600 0)]" >batch/jobs.json
$python $batch_args 2>>batch.log &
batch=$!
check "a manager is listed" within 15 "batch +connected +1 +0.50 +16" atlas managers
check "it is not removed while it runs" within 1 "cannot remove batch: it is running, at 127.0.0.1" atlas remove manager batch
kill -9 $batch; wait $batch 2>/dev/null
check "nor does it vanish by itself" within 10 "batch +away +1 " atlas managers
check "its task runs" within 10 "batch/r1 .* running" atlas tasks
check "it can be removed" within 1 "batch removed; its task is being stopped" atlas remove manager batch
check "which stops its task" absent 20 "batch/r1" atlas tasks
check "and then it is gone" absent 2 "batch" atlas managers
check "so it cannot be removed again" within 1 "no such manager" atlas remove manager batch
check "nor what people run" within 1 "no such manager" atlas remove manager cli

with() { # certificates, command...
    _home=$(home_of "$1"); shift
    HOME=$_home USERPROFILE=$_home timeout 5 "$bin/atlas" "$@" 2>&1
}
faraway() { # a person without a certificate, whose cluster is on another machine
    _home=$(home_of "" 192.0.2.1:7700)
    HOME=$_home USERPROFILE=$_home timeout 5 "$bin/atlas" "$@" 2>&1
}
people() { atlas tasks --all | grep -c "^cli/"; }
refuses() { # certificates: they must not be able to run anything
    before=$(people)
    with "$1" execute --image=$image --command=true >evil.log
    [ "$(people)" = "$before" ]
}
check "a worker's certificate is refused" within 1 "another role" with e2e-1 nodes
check "a worker cannot run tasks" refuses e2e-1
check "another cluster's certificate cannot run tasks" refuses stranger
check "without a certificate one cannot run tasks" refuses ""
check "without a certificate one cannot connect elsewhere" within 1 "takes your certificate" faraway nodes

# A person runs a task, as an admin: atlas execute. Atlas names it, picks the
# node with the most free memory, and gives it 0.1 CPU and 64 MiB. The master
# checks that claim as it checks those of managers.
execute first --image=$image --command="sleep 600"
check "atlas execute runs a task" within 15 "^cli/x-[0-9a-f]{16} on e2e-[12]: running" said first
check "which Atlas named" [ "$(xid first | wc -c)" = 19 ]
check "in a labelled container, with its limits and the command for the shell" within 1 "^100000000 67108864 \[/bin/sh -c sleep 600\] cli$" \
    docker inspect -f '{{.HostConfig.NanoCpus}} {{.HostConfig.Memory}} {{.Config.Cmd}} {{index .Config.Labels "atlas.owner"}}' atlas-$cluster-cli-T-$(xid first)
check "its node shows the usage" within 1 "e2e-[12] .* 0.10 / 1.00 +64 / 512" atlas nodes
check "the pool adds up the CPUs of both nodes" within 1 "^CPU +[0-9.]+ +2\.00 +[0-9.]+$" atlas pool
check "and their memory" within 1 "^MEMORY \(MiB\) +[0-9]+ +1024 +[0-9]+$" atlas pool
check "and counts the running tasks" within 1 "^[1-9][0-9]* running tasks?$" atlas pool
check "and the nodes" within 1 "^2 nodes, all up$" atlas pool
check "the command waits while it runs" kill -0 $xpid_first
kill -9 $xpid_first; wait $xpid_first 2>/dev/null
sleep 2
check "the task does not depend on the command" task 1 first running
check "nor does its container" within 1 "T-$(xid first)$" containers
check "and nobody became a manager" absent 0 "^cli " atlas managers
check "a person stops it" within 15 "$(owned first) on .*: exited" atlas stop $(owned first)

execute_wait code --image=$image --command='exit 3'
check "the command exits with the task's code" exit_was code 3
check "which the cluster has too" task 1 code "exited .*code 3"
execute_wait shell --image=$image --command='echo "a b" | grep -q "a b" && exit 4'
check "the command goes to the shell as it is" exit_was shell 4
execute_wait own --image=$image
check "without one the image's own runs" exit_was own 0
execute_wait noimage --image=atlas-e2e-no-such-image:1
check "a missing image fails with a reason" within 1 "failed \(.+\)" said noimage
check "and the command with it" exit_was noimage 1
execute_wait nocmd --image=$image --command=/no/such/command
check "a command that is not there is the shell's to tell" exit_was nocmd 127
execute stopped --image=$image --command="sleep 600"
check "a task that a person waits for" within 15 "running" said stopped
atlas stop $(owned stopped) >/dev/null
wait $xpid_stopped; xcode_stopped=$?
check "ends the command when it is stopped" within 1 "$(owned stopped) .* exited .*code $xcode_stopped" atlas tasks --all
check "with the code that it had" [ $xcode_stopped != 0 ]

# What people run and what managers claim are different messages, and each
# role may send only its own. A peer of the test sends the same task as either.
admin manager --create-config tester >/dev/null
session() { "$bin/e2e-session" $masters "$1" "$2" "$3" "$4" e2e-1 $image "$5" 2>/dev/null | tr -d '\r'; } # TLS role ID kind task
check "an admin may run a task" within 1 "^answer: accepted$" session admin admin cli-e2e execute role-execute
check "which is a person's" within 15 "^cli/role-execute .* exited" atlas tasks --all
check "but not claim it as a manager does" within 1 "^refused: unacceptable message$" session admin admin cli-e2e claim role-claim
check "the master says so" grep -q "unacceptable message 0x0300 from cli-e2e" "$dir/master.log"
check "and nothing was claimed" absent 0 "role-claim" atlas tasks --all
check "a manager has no session in which to run one" within 1 "^refused: managers use the master's API, not a session$" session tester manager tester execute role-manager
check "and nothing ran" absent 0 "role-manager" atlas tasks --all

# What only a manager does, such as choosing a node, ports, volumes and limits,
# the test's manager does through the API, as any manager would.
check "a task pulls its image and runs" within 1 "tester/a on e2e-1: running" tester '{"id": "a", "node": "e2e-1", "image": "'$image'", "args": ["sleep", "600"], "cpu": 0.25, "memory": "32m", "env": {"X": "1"}}'
check "in a labelled container with limits" within 1 "^250000000 33554432 .*X=1" \
    docker inspect -f '{{.HostConfig.NanoCpus}} {{.HostConfig.Memory}} {{.Config.Env}}' atlas-$cluster-tester-T-a
check "the node shows the usage" within 1 "e2e-1 .* 0.25 / 1.00 +32 / 512" atlas nodes
check "a bad command fails with a reason" within 1 "failed \(.+\)" tester '{"id": "nocmd", "image": "'$image'", "args": ["/no/such/command"]}'
check "a claim that does not fit is rejected" within 1 "claim rejected: not enough" tester '{"id": "big", "node": "e2e-1", "image": "'$image'", "cpu": 0.9}'
check "a claim on an unknown node is rejected" within 1 "claim rejected: no such node" tester '{"id": "nowhere", "node": "nope", "image": "'$image'"}'
check "a task ID cannot be reused" within 1 "claim rejected: the task ID" tester '{"id": "a", "image": "'$image'"}'

httpd() { echo '"args": ["sh", "-c", "mkdir /www; echo '$1' >/www/index.html; exec httpd -f -p 80 -h /www"]'; }
tester '{"id": "web", "node": "e2e-2", "image": "'$image'", "ports": ["18080:80"], '"$(httpd hello-atlas)"'}' >/dev/null
check "a published port works" within 5 hello-atlas curl -s http://127.0.0.1:18080/
check "a node shows its taken ports" within 1 "e2e-2 .* 18080 .*e2e-data" atlas nodes
check "a taken port is rejected" within 1 "claim rejected: a port is taken" tester '{"id": "taken", "node": "e2e-2", "image": "'$image'", "ports": ["18080:81"]}'
check "and avoided if there is a choice" within 1 "on e2e-1: claimed" tester '{"id": "avoided", "image": "'$image'", "ports": ["18080:81"], "args": ["true"]}'
check "stopping a task works" within 1 "tester/web on e2e-2: exited" atlas stop tester/web
check "and frees its port" absent 1 "e2e-2 .* 18080 " atlas nodes
check "which another task can then have" within 1 "on e2e-2: running" tester '{"id": "again", "node": "e2e-2", "image": "'$image'", "ports": ["18080:80"], "args": ["sleep", "600"]}'
atlas stop tester/again >/dev/null
check "ended containers are cleaned up" absent 20 "T-(web|$(xid code))" containers -a

check "a node shows its volumes" within 1 "e2e-2 .* e2e-data e2e-gone" atlas nodes
wait_for() { # exit code, task
    want=$1; shift
    $python e2e-api.py run $api1,$api2,$api3 tester "$1" wait >"$dir/wait.log" 2>&1 # not through tr: its exit status counts
    got=$?
    [ $got = $want ] || { echo "got $got, not $want:"; cat "$dir/wait.log"; return 1; }
}
sh_args() { echo '"args": ["sh", "-c", "'"$1"'"]'; }
check "a task writes to a volume" wait_for 0 '{"id": "write", "image": "'$image'", "memory": "16m", "mounts": ["e2e-data:/data"], '"$(sh_args 'echo kept >/data/file')"'}'
check "and another one finds that" wait_for 0 '{"id": "read", "image": "'$image'", "memory": "16m", "mounts": ["e2e-data:/data"], "args": ["grep", "-q", "kept", "/data/file"]}'
check "it is on the node" grep -q kept "$dir/data/file"
check "a read-only mount cannot be changed" wait_for 1 '{"id": "change", "image": "'$image'", "memory": "16m", "mounts": ["e2e-data:/data:ro"], '"$(sh_args 'echo changed >/data/file')"'}'
check "and is not" grep -q kept "$dir/data/file"
check "without the volume there is no place" within 1 "no connected node has room .* volumes" tester '{"id": "novolume", "image": "'$image'", "mounts": ["e2e-none:/data"]}'
check "the master checks that too" within 1 "claim rejected: .* volume" tester '{"id": "novolume", "node": "e2e-1", "image": "'$image'", "mounts": ["e2e-data:/data"]}'
check "a volume that is not there fails with a reason" within 1 "failed \(.*(exist|no such)" tester '{"id": "gone", "image": "'$image'", "memory": "16m", "mounts": ["e2e-gone:/data"]}'
check "and is not created" [ ! -e "$dir/gone" ]
# A person mounts volumes too, and the task runs where they are.
execute_wait xwrite --image=$image --mount=e2e-data:/data --command='echo executed >/data/x'
check "atlas execute mounts a volume" exit_was xwrite 0
check "on the node that offers it" within 1 " on e2e-2: " said xwrite
check "which has what it wrote" grep -q executed "$dir/data/x"
execute_wait xread --image=$image --mount e2e-data:/data:ro --command='grep -q executed /data/x && ! echo changed >/data/x'
check "and only reads it with :ro" exit_was xread 0
execute_wait xnone --image=$image --mount=e2e-none:/data
check "without the volume it starts nothing" exit_was xnone 1
check "and says which one is missing" within 1 "^no connected node has the volume e2e-none$" said xnone
check "what is not a mount is refused" within 1 "\"nope\" is not a mount" atlas execute --image=$image --mount=nope

tester '{"id": "local", "node": "e2e-2", "image": "'$image'", "memory": "16m", "ports": ["18081:80/local"], '"$(httpd hello-local)"'}' >/dev/null
check "a local port works" within 5 hello-local curl -s http://127.0.0.1:18081/
check "and is local" within 1 "^127.0.0.1$" docker inspect -f '{{range .HostConfig.PortBindings}}{{range .}}{{.HostIp}}{{end}}{{end}}' atlas-$cluster-tester-T-local
atlas stop tester/local >/dev/null

tester '{"id": "stubborn", "node": "e2e-2", "image": "'$image'", "memory": "16m", "stop_timeout": 4, '"$(sh_args 'trap \"\" TERM; while :; do sleep 1; done')"'}' >/dev/null
began=$(date +%s)
check "a task that does not want to stop is killed" within 1 "stubborn on e2e-2: exited with code 137" atlas stop tester/stubborn
took=$(($(date +%s) - began))
check "when its time is up" [ $took -ge 3 -a $took -le 9 ]

execute talk --image=$image --command='echo first; echo second >&2; sleep 600'
check "a task's output can be read" within 5 "^first" atlas logs $(owned talk)
check "both kinds" within 1 "^second" atlas logs $(xid talk)
check "or only the end" [ "$(atlas logs --lines 1 $(xid talk) | wc -l)" = 1 ]
check "a task that is not there has none" within 1 "no task or service nothing" atlas logs nothing
check "that of one that ended too" within 1 "pull access|removed|No such container" atlas logs $(xid noimage)
check "ended tasks are hidden" [ -z "$(atlas tasks | grep exited)" ]
check "unless asked for" within 1 exited atlas tasks --all
atlas stop $(owned talk) >/dev/null
wait $xpid_talk
check "a mistake in an option is named" within 1 "there is no option --prot" atlas execute --prot=1 --image=x
check "and a missing one" within 1 "needs --image" atlas execute --command=true
check "and in a command" within 1 "there is no command frob" atlas frob
check "the parts take no options for settings" within 1 "there is no option --cpu" "$bin/atlas" worker --cpu x
echo '{ "nmae": "x" }' >"$dir/data/config.json"
check "and in a file with settings" within 1 'data/config.json: there is no setting "nmae"' "$bin/atlas" worker data
echo '{ "runtime": "podman" }' >"$dir/data/config.json"
check "a worker knows which container systems it can use" within 1 '"runtime" is not a container system that Atlas knows: docker' "$bin/atlas" worker data
check "a folder without settings is of no use" within 1 "there is no ca/config.json" "$bin/atlas" worker ca
check "a new one needs a cluster" within 1 "which cluster" person worker --create-config new
check "and a name" within 1 "needs a name" admin worker --create-config
check "it is never replaced" within 1 "e2e-1 here already" admin worker --create-config e2e-1
check "nor does making a folder" within 1 "there is no option --cpu" admin worker --create-config lim --cpu 2
admin worker --create-config plain >/dev/null
check "a worker's folder offers the whole machine" [ -z "$(grep -E '^ *"(cpu|memory)":' plain/config.json)" ]
check "and shows how to offer less" grep -q '^ *// "cpu": ' plain/config.json
# A master's addresses for managers are only what is given, and have to go together.
admin master --create-config api-1 >/dev/null
check "a master's folder has no API address unless one is given" [ -z "$(grep -E '^ *"api(_advertise)?":' api-1/config.json)" ]
settings api-2 "\"tls\": \"../m3\", \"listen\": \"127.0.0.1:17719\", \"api_advertise\": \"10.0.0.5:7401\", \"journal\": \"../none.journal\""
check "advertising does not make it listen elsewhere" within 0 "it listens on this machine only" timeout 3 "$bin/atlas" master api-2
rm -rf api-1 api-2
# Every command explains itself, in the same layout, before it checks anything.
helped() { # command: its help is there, and the command exits 0
    _out=$("$bin/atlas" "$@" 2>&1) || return 1
    echo "$_out" | grep -q "^USAGE:" && echo "$_out" | grep -q "^   --help, -h"
}
for c in init cluster admin deploy status services logs execute stop tasks pool nodes masters managers remove cert upgrade recover version master worker supervisor manager dev; do
    check "atlas $c --help explains it" helped $c --help
done
check "so does -h, anywhere after the command" helped deploy services.json -h
check "and atlas --help lists them all" within 1 "^   supervisor +Run a supervisor" "$bin/atlas" --help
check "a command that does not exist has no help" within 1 "there is no command frob" "$bin/atlas" frob --help
check "nothing is deployed yet" within 1 "nothing has been deployed" atlas status

kill -9 $worker1
sleep 1
check "containers survive their worker" within 1 "T-a$" containers
start_worker 1
check "a restarted worker finds them" within 10 "1 existing containers" cat "$dir/worker1.log"
check "the node is back up" within 10 "e2e-1 +up" atlas nodes
sleep 3
check "and the task is still running" task 1 a running
check "in the same container" within 1 "T-a$" containers

kill -9 $master
sleep 1
docker kill atlas-$cluster-tester-T-a >/dev/null
start_master
check "a restarted master remembers" task 10 code "exited .*code 3"
check "and learns what it missed" task 10 a "exited .*code 137"
check "nodes reconnect to it" within 10 "e2e-1 +up" atlas nodes
execute b --image=$image --command="sleep 600"
check "and it accepts claims" within 15 "^cli/x-.* running" said b

docker rm -f atlas-$cluster-cli-T-$(xid b) >/dev/null
check "a removed container is noticed" task 10 b "lost .*removed"

tester '{"id": "c", "node": "e2e-1", "image": "'$image'", "args": ["sleep", "600"]}' >/dev/null
kill -9 $worker1
check "a dead node is declared lost" within 15 "e2e-1 +lost" atlas nodes
check "and so are its tasks" task 1 c "lost .*the node was lost"
check "its resources are free again" within 1 "e2e-1 .* 0.00 / 1.00" atlas nodes
execute d --image=$image --command="sleep 600"
check "new tasks go elsewhere" within 15 "^cli/x-.* on e2e-2: running" said d
start_worker 1
check "a returning node stops lost tasks" absent 30 "T-c$" containers
check "a lost task stays lost" task 1 c lost

tester '{"id": "e", "node": "e2e-1", "image": "'$image'", "args": ["sleep", "600"]}' >/dev/null
check "a connected node cannot be removed" within 1 "its worker is connected" atlas remove node e2e-1
kill -9 $worker1
check "a disconnected one can" within 5 "e2e-1 removed" atlas remove node e2e-1
check "it is no longer listed" [ -z "$(atlas nodes | grep e2e-1)" ]
check "its tasks are lost" task 1 e "lost .*the node was removed"
start_worker 1
check "if it comes back, it is up again" within 10 "e2e-1 +up" atlas nodes
check "and stops what was lost" absent 30 "T-e$" containers

for i in $(seq 25); do
    execute_wait many$i --image=$image --command=true
done
ended() { echo "ended: $(atlas tasks --all | grep -cE "cli/.* (exited|failed|lost) ")"; }
check "old tasks are forgotten" within 10 "ended: 20$" ended
check "but not the last ones" task 5 many25 exited
check "the journal is compacted" within 1 "compacted the journal" cat "$dir/master.log"
many=$(for i in $(seq 25); do printf '%s|' "$(xid many$i)"; done)
check "they were all named" [ "$(echo "$many" | grep -o 'x-' | wc -l)" = 25 ]
check "and their containers are gone" absent 20 "T-(${many%|})$" containers -a

service 2 $image one
start_services
check "a service gets its copies" within 15 "copies: 2" copies
check "on different nodes" within 1 "copies: 1" copies e2e-1
sleep 3
check "and no more than that" within 1 "copies: 2" copies
docker kill $(containers | grep T-web | head -n 1) >/dev/null
check "a copy that dies is noticed" within 5 "copies: 1" copies
check "and replaced" within 10 "copies: 2" copies
service 3 $image one
check "scaling up" within 15 "copies: 3" copies

kill -9 $services
docker kill $(containers | grep T-web | head -n 1) >/dev/null
check "copies survive their supervisor" within 5 "copies: 2" copies
start_services
check "a restarted supervisor picks up where it was" within 15 "copies: 3" copies

echo '{ "services": {' >"$dir/services.json"
check "an invalid file is reported" within 5 "services.json: line" cat "$dir/services.log"
check "and changes nothing" within 1 "copies: 3" copies

service 3 $image two
lowest=3
for i in $(seq 90); do
    n=$(copies); n=${n#copies: }
    [ "$n" -lt "$lowest" ] && lowest=$n
    versions 2>/dev/null | grep -q V=one || break
    sleep 0.5
done
check "an update reaches every copy" absent 1 V=one versions
check "one copy at a time" [ $lowest -ge 2 ]
check "and all run again" within 15 "copies: 3" copies

service 3 atlas-e2e-no-such-image:1 three
check "a bad update fails" within 15 "web.* failed" atlas tasks --all
sleep 15
check "but costs only one copy" within 1 "copies: 2" copies
check "and is not retried all the time" [ $(atlas tasks --all | grep -c "web.* failed") -le 5 ]
service 3 $image two
check "going back repairs it" within 20 "copies: 3" copies

kill -9 $worker1
check "a service moves off a dead node" within 25 "copies: 3" copies e2e-2
start_worker 1
check "its old copies are stopped" absent 30 "T-web" sh -c "docker ps --filter '$label' --filter label=atlas.node=e2e-1 --format '{{.Names}}'"

# A service that may only run on the nodes that pass its constraints.
service 2 $image one ', "constraints": [["node", "IS", "e2e-1"]]'
check "a service with nodes runs on those" within 40 "copies: 2" copies e2e-1
check "and nowhere else" within 30 "copies: 0" copies e2e-2
service 2 $image one ', "constraints": [["node", "IS", "e2e-2"]]'
check "changing its nodes moves it" within 40 "copies: 2" copies e2e-2
check "off the others" within 30 "copies: 0" copies e2e-1
kill -9 $worker2; wait $worker2 2>/dev/null
service 3 $image one ', "constraints": [["node", "IS", "e2e-2"]]'
check "it waits while its node is down, and says why" within 10 "web is waiting: no node that passes its constraints is connected" cat "$dir/services.log"
check "rather than run elsewhere" within 1 "copies: 0" copies e2e-1
start_worker 2
check "and runs there once it is back" within 30 "copies: 3" copies e2e-2

# Two racks, one per node: UNIQUE allows a copy in each, and no third.
check "a node shows its attributes" within 1 "^ +rack=r1$" atlas nodes
service 3 $image one ', "constraints": [["rack", "UNIQUE"]]'
check "a service with UNIQUE has one copy per rack" within 40 "copies: 1" copies e2e-1
check "in each rack" within 30 "copies: 1" copies e2e-2
check "and says why the third waits" within 10 "web is waiting: every value of rack has a copy \(UNIQUE\)" cat "$dir/services.log"
service 3 $image one ', "constraints": [["node", "IS", "e2e-2"]]'
check "dropping it brings the copies back" within 40 "copies: 3" copies e2e-2

kill -9 $master; wait $master 2>/dev/null # its port must be free
start_master
sleep 8
check "nothing changes when the master restarts" within 5 "copies: 3" copies
echo '{ "services": {} }' >"$dir/services.json"
check "removing a service stops it" absent 15 T-web containers

# A program in a container looks up where a service runs, as docs/lookup.md
# says: it waits for the file master, and asks the master in it. The masters
# here say that they are reached at 127.0.0.1, which in a container is the
# container itself; this master listens on every address, so the script goes to
# this machine's address on the network instead. Not Docker's gateway: Docker
# Desktop runs containers in a machine of its own. It writes what goes wrong too.
# Python, which this script needs anyway, finds it on every system: connecting
# a UDP socket sends nothing, but picks the address that the route would use.
reach=$($python -c "import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.connect(('1.1.1.1', 53)); print(s.getsockname()[0])" | tr -d '\r')
cat >"$dir/data/lookup.py" <<'END'
import json, os, socket, ssl, sys, time, traceback
folder, output, loopback = sys.argv[1:4] # loopback: where 127.0.0.1 is reached from here
for _ in range(120):
    if os.path.exists(os.path.join(folder, "master")):
        break
    time.sleep(0.5)
host, port = open(os.path.join(folder, "master")).read().strip().rsplit(":", 1)
host = loopback if host == "127.0.0.1" else host
tls = ssl.create_default_context(cafile=os.path.join(folder, "ca.pem"))
tls.load_cert_chain(os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem"))
def ask(request):
    method, path = request.split(" ") if " " in request else ("GET", request)
    with socket.create_connection((host, int(port))) as raw, tls.wrap_socket(raw, server_hostname="atlas-master") as s:
        s.sendall(("%s %s HTTP/1.1\r\nHost: atlas-master\r\nContent-Length: 0\r\nConnection: close\r\n\r\n" % (method, path)).encode())
        answer = b"".join(iter(lambda: s.recv(4096), b"")).decode()
        return answer.split(" ")[1] + " " + json.dumps(json.loads(answer.split("\r\n\r\n", 1)[1]), sort_keys=True)
with open(output, "w") as out:
    for path in sys.argv[4:]:
        try:
            print(ask(path), file=out)
        except Exception:
            traceback.print_exc(file=out)
END
db() { # node
    echo '{ "services": { "db": { "image": "'$image'", "memory": "16m", "ports": ["18095:5432", "18096:9000/local"], "constraints": [["node", "IS", "'$1'"]],
        "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] } } }' >"$dir/services.json"
}
look_command="python /data/lookup.py /run/atlas /data/lookup.out $reach /api/v1/lookup/db /api/v1/lookup/nothing /api/v1/masters 'POST /api/v1/manager'"
look_up() { # name
    rm -f "$dir/data/lookup.out"
    execute_wait $1 --image=python:3-alpine --mount atlas.lookup:/run/atlas:ro --mount e2e-data:/data --command="$look_command"
    cat "$dir/data/lookup.out"
}
check "a worker offers the certificate for lookups" within 1 "atlas.lookup" atlas nodes
check "and says where its master is reached" within 1 "^$api1$" cat "$dir/e2e-1/lookup/master"
check "in a file that is replaced whole" [ ! -e "$dir/e2e-1/lookup/master.new" ]
db e2e-1
check "a service to look up runs" within 20 "services/db.* e2e-1 +running" atlas tasks
look_up look1 >lookup1.txt
check "a container looks it up, and gets its address and the ports that others reach" \
    within 1 '^200 \{"copies": \[\{"address": "10.9.0.1", "ports": \["18095:5432"\]\}\]\}$' cat lookup1.txt
check "a name that nothing has is not found" within 1 "^404 .*not_found" cat lookup1.txt
check "it asks where the masters are" within 1 "^200 \{\"masters\": \[\"$api1\"\]\}$" cat lookup1.txt
check "and may do nothing else" within 1 "^403 .*the certificate of a manager" cat lookup1.txt
check "a manager may look it up too" within 1 '^200 .*"address":"10.9.0.1"' api_call get $api1 apitest /api/v1/lookup/db
check "and ask where the masters are" within 1 "^200 .*$api1" api_call get $api1 apitest /api/v1/masters
db e2e-2
check "when the service moves" within 30 "services/db.* e2e-2 +running" atlas tasks
look_up look2 >lookup2.txt
check "the answer moves with it" within 1 '"address": "10.9.0.2"' cat lookup2.txt

# A container that starts before the file is there waits for it. The worker
# writes it whenever a master takes it in: here when it is started again.
rm -f "$dir/e2e-2/lookup/master" "$dir/data/lookup.out"
execute look3 --image=python:3-alpine --mount atlas.lookup:/run/atlas:ro --mount e2e-data:/data \
    --command="python /data/lookup.py /run/atlas /data/lookup.out $reach /api/v1/masters"
check "a container that has no master to ask waits" task 20 look3 running
kill $worker2; wait $worker2 2>/dev/null
start_worker 2
check "until its worker has written where one is" within 20 "^200 .*$api1" cat "$dir/data/lookup.out"
wait $xpid_look3 2>/dev/null
settings reserved "\"volumes\": { \"atlas.lookup\": \"/tmp\" }"
check "a person cannot use the name lookup" within 1 "starts with atlas.: those are Atlas's own" timeout 5 "$bin/atlas" worker reserved
echo '{ "services": {} }' >"$dir/services.json"
check "and it stops" absent 15 T-db containers

# One copy, where the volume is, that takes three seconds to stop.
slow() { # version, volume
    cat >"$dir/services.json" <<END
{ "services": { "slow": { "image": "$image", "memory": "16m", "env": { "V": "$1" }, "mounts": ["$2:/data"], "stop_timeout": 20,
    "args": ["sh", "-c", "trap 'sleep 3; exit' TERM; while :; do sleep 0.2; done"] } } }
END
}
slow one e2e-none
check "a service waits for a node that has its volume" within 10 "slow is waiting: no connected node has the volume e2e-none" cat "$dir/services.log"
slow one e2e-data
check "it runs on the one that does" within 15 "slow.* e2e-2 +running" atlas tasks
sleep 6
slow two e2e-data
check "an update stops it" within 5 "slow.* stopping" atlas tasks
kill -9 $services
start_services
most=0
for i in $(seq 40); do
    n=$(containers | grep -c T-slow)
    [ "$n" -gt "$most" ] && most=$n
    docker inspect -f '{{.Config.Env}}' $(containers | grep T-slow) 2>/dev/null | grep -q V=two && break
    sleep 0.5
done
check "then starts the new one" within 1 V=two docker inspect -f '{{.Config.Env}}' $(containers | grep T-slow)
check "never two at once, even if the supervisor restarts" [ $most = 1 ]
echo '{ "services": {} }' >"$dir/services.json"
check "and it can be removed" absent 15 T-slow containers

settings twin "\"name\": \"e2e-2\", \"tls\": \"../e2e-2\", \"masters\": [\"$masters\"]"
"$bin/atlas" worker twin 2>>"$dir/twin.log" &
twin=$!
check "a worker whose name is taken over exits" within 10 "newer instance has taken over" cat "$dir/worker2.log"
kill -9 $twin 2>/dev/null
check "its containers keep running" within 1 "T-$(xid d)$" containers

# Three masters.
first=127.0.0.1:$port second=127.0.0.1:$((port + 1)) third=127.0.0.1:$((port + 2))
all=$first,$second,$third
m1=$master m2= m3=
start_m1() { start_master; m1=$master; }
start_m() { # number: 2 or 3
    settings m$1 "\"name\": \"m$1\", \"tls\": \".\", \"listen\": \"127.0.0.1:$((port + $1 - 1))\", \"api\": \"$(eval echo \$api$1)\", \"web\": \"$(eval echo \$web$1)\",
        \"master\": \"$first\", \"journal\": \"../m$1.journal\", \"lost_after\": $patience, \"compact\": \"4k\""
    "$bin/atlas" master "$host/m$1" 2>>"$dir/m$1.log" &
    eval "m$1=$!"
}
leader() { atlas masters | sed -n 's/^m\([123]\) .* leader .*/\1/p'; }
kill_master() { eval "kill -9 \$m$1; wait \$m$1" 2>/dev/null; }
restart_master() { if [ $1 = 1 ]; then start_m1; else start_m $1; fi; }
log_of() { if [ $1 = 1 ]; then echo "$dir/master.log"; else echo "$dir/m$1.log"; fi; } # number
api_of() { atlas masters | awk -v m=m$1 '$1 == m { print $3 }'; } # number
master_file() { cat "$dir/e2e-1/lookup/master"; } # where the worker says that programs start

settings blank "\"name\": \"m3\", \"tls\": \"../m3\", \"listen\": \"$third\", \"journal\": \"../none.journal\""
timeout 3 "$bin/atlas" master "$host/blank" 2>"$dir/blank.log"
check "a master does not start a new cluster by accident" grep -q "no master to ask to join" "$dir/blank.log"
settings blank "\"name\": \"m3\", \"tls\": \"../m3\", \"listen\": \"$third\", \"api\": \"0.0.0.0:17719\", \"journal\": \"../none.journal\""
timeout 3 "$bin/atlas" master "$host/blank" 2>"$dir/blank.log"
check "a master says where managers reach it" grep -q 'managers could not reach this master ("api" 0.0.0.0:17719, "api_advertise" not given): it listens on every address' "$dir/blank.log"
# One whose bootstrap address does not answer has not joined: it knows neither
# the masters nor which one leads.
settings joining "\"name\": \"m3\", \"tls\": \"../m3\", \"listen\": \"$third\", \"api\": \"127.0.0.1:17719\", \"master\": \"127.0.0.1:17798\", \"journal\": \"../joining.journal\""
"$bin/atlas" master "$host/joining" 2>"$dir/joining.log" &
joining=$!
check "a master that has not joined does not list the masters" within 5 '^503 .*joining' api_call get 127.0.0.1:17719 apitest /api/v1/masters
kill $joining; wait $joining 2>/dev/null

# From here on, the workers and the supervisor know all three. Finding the next
# leader can take them more than five seconds.
patience=15
kill_master 1; start_m1
kill $worker1 $services; wait $worker1 $services 2>/dev/null
worker_masters="\"$first\", \"$second\", \"$third\""
service 2 $image one
start_worker 1; start_worker 2; start_services
check "a service runs" within 20 "copies: 2" copies


check "one master, to begin with" within 5 "^m1 .* leader +yes" atlas masters
check "there is no masters add" within 0 "not how to use atlas masters" atlas masters add m2 $second
start_m 2
check "a master joins by itself" within 10 "^m2 .* up +yes" atlas masters
check "at the address it connects from" grep -q "master m2 joins at $second" "$dir/master.log"
start_m 3
check "a third too" within 10 "^m3 .* up +yes" atlas masters
check "each master has an API address of its own" within 0 "^m1 +$first +$api1 " atlas masters
check "the second" within 0 "^m2 +$second +$api2 " atlas masters
check "the third" within 0 "^m3 +$third +$api3 " atlas masters
lead=$(leader); eval "lead_api=\$api$lead"
check "the leader takes managers itself" within 5 "^leads" api_call probe $lead_api apitest
for i in 1 2 3; do
    [ $i = $lead ] && continue
    eval "addr=\$api$i"
    check "master $i sends managers to the leader" within 5 "^307 https://$lead_api/api/v1/manager" api_call probe $addr apitest
done
follower=$(for i in 1 2 3; do [ $i = "$(leader)" ] || echo $i; done | head -n 1)
kill_master $follower
eval "api$follower=127.0.0.1:1772$follower"
restart_master $follower
check "a master that comes back with another API address says so" within 10 "^m$follower .* 127.0.0.1:1772$follower +up +yes" atlas masters
check "the leader writes it down" grep -q "managers reach master m$follower at 127.0.0.1:1772$follower now" "$(log_of $(leader))"
old=$(leader)
kill_master $old
eval "api$old=127.0.0.1:1772$old"
restart_master $old
# What each try saw is kept, and shown if it fails. It may win the election again.
masters_seen() { out=$(atlas masters); printf '%s\n%s\n' "$(date '+%T')" "$out" >>"$dir/masters-led.out"; echo "$out"; }
failed=$failures
check "so does one that led" within 15 "^m$old .* 127.0.0.1:1772$old +(up|leader) +yes" masters_seen
[ $failures = $failed ] || sed 's/^/      /' "$dir/masters-led.out"

# Each master keeps one master to ask, should it lose its journal: the one that
# leads now; the leader, one of the others.
addr_of() { case $1 in 1) echo $first ;; 2) echo $second ;; 3) echo $third ;; esac; }
lead=$(leader)
for i in 1 2 3; do
    [ $i = "$lead" ] && continue
    check "master $i keeps the leader as the master to ask" within 5 "\"master\": \"$(addr_of $lead)\"" cat "$dir/m$i/cluster.json"
done
check "the leader keeps another one" within 5 '"master": "127' cat "$dir/m$lead/cluster.json"
check "not itself" [ -z "$(grep "\"master\": \"$(addr_of $lead)\"" "$dir/m$lead/cluster.json")" ]
check "and no master keeps a list" [ -z "$(grep -l '"masters"' "$dir"/m[123]/cluster.json)" ]
check "a master that does not lead knows who does" within 1 "e2e-1 +up" enters_at $third nodes
check "a certificate of a worker does not make a master" [ -z "$(atlas masters | grep e2e)" ]

check "an address needs the name of its cluster" within 0 "Say its name" person cluster --master $first
check "atlas cluster sends nothing" within 0 "is now the current cluster" person cluster $cluster --master $first
check "without a certificate it says how to take one" within 0 "atlas admin --use DIR" person cluster $cluster --master $first
check "certificates of another cluster are refused" within 0 "no certificates of the cluster $cluster" person admin --use "$host/stranger"
check "any of its own cluster is taken" within 0 "from now on" person admin --use "$host/e2e-1"
check "a wrong certificate shows at the first command" within 12 "refused" person nodes
check "it is kept for its cluster" within 0 "from now on" person admin --use "$host/admin"
check "the right one replaces it" [ -f "$dir/home/.atlas/clusters/$cluster/key.pem" ]
check "nothing else is needed then" within 1 "e2e-1 +up" person nodes
check "a command learns where all masters are" [ "$(grep -c 127.0.0.1: "$dir/home/.atlas/clusters/$cluster/cluster.json")" = 3 ]
check "and keeps where to start" [ "$(grep -c 127.0.0.1: "$dir/home/.atlas/config.json")" = 1 ]
check "without the CA no folders are made" within 1 "does not have the CA of the cluster $cluster" person worker --create-config new
check "a cluster that is not known cannot be made current" within 0 "does not know the cluster staging" person cluster staging
check "a command takes no master: the current cluster says where" within 1 "does not belong before the command" person --master 192.0.2.1:7700 nodes

# A manager enters the cluster at the one master it was given: here the leader.
# When that one is gone, the other masters elect a leader, and the workers,
# people and managers find it: a manager through the masters it was told of.
old=$(leader); eval "boot=\$api$old"
kill $services; wait $services 2>/dev/null
start_services $boot
check "a supervisor enters at the leader" within 10 "connected to the master" sh -c "tail -n 1 '$dir/services.log'"
kill_master $old
check "another one takes over" within 10 "^m[^$old] .* leader" atlas masters
check "the workers find it" within 12 "e2e-1 +up" atlas nodes
check "both of them" within 12 "e2e-2 +up" atlas nodes
check "a worker that moves to another master says where that one is" within 5 "^$(api_of $(leader))$" master_file
check "so does a person" within 1 "e2e-1 +up" person nodes
masters=$all
case $(leader) in 1) entry=$first ;; 2) entry=$second ;; *) entry=$third ;; esac # people who come later enter where it leads
check "and nothing has happened to the service" within 2 "copies: 2" copies
execute f --image=$image --command="sleep 600"
check "it accepts claims" within 15 "^cli/x-.* running" said f
docker kill $(containers | grep T-web | head -n 1) >/dev/null
check "the supervisor knows it has lost its master" within 5 "lost the master at $boot" cat "$dir/services.log"
check "it finds the new leader through the others: a copy that died is replaced" within 25 "copies: 2" copies
check "while its own master is still away" [ -z "$(atlas masters | grep "^m$old .* up +yes")" ]
restart_master $old
check "the old one returns" within 10 "^m$old .* up +yes" atlas masters
check "and the supervisor stays connected" within 1 "^services +connected" atlas managers
sleep 12
check "no node was lost in between" [ -z "$(atlas nodes | grep -E "lost|down")" ]
old=$(leader)
kill_master $old
check "and can be needed at once" task 15 f running
check "the service is still there" within 15 "copies: 2" copies

left=$(for i in 1 2 3; do [ $i = $old ] || echo $i; done | head -n 1)
before=$(people)
kill_master $left
# At first it still leads, and what it is asked then may happen later. Wait.
check "a leader that is alone steps down" within 5 "cannot reach a master" atlas masters
check "one of three masters does nothing" within 1 "cannot reach a master" atlas execute --image=$image --command=true
check "but the containers run on" within 1 "T-$(xid f)$" containers
restart_master $left
check "until there are two again" task 15 f running
check "what was refused did not happen" [ "$(people)" = "$before" ]
restart_master $old
check "three again" within 15 "^m$old .* up +yes" atlas masters

# The services move into the cluster.
kill -9 $services
standby() { # number, the master's API: m1's if not given
    settings standby$1 "\"tls\": \"../services\", \"master\": \"${2:-$api1}\", \"standby\": true"
    "$bin/atlas" supervisor "$host/standby$1" 2>>"$dir/standby$1.log" &
    eval "s$1=$!"
    services="${s1:-} ${s2:-}" # for cleanup, and the end
}
standby 1
check "a supervisor without services says so" within 25 "no services have been deployed" cat "$dir/standby1.log"
standby 2
check "a second one stands by" within 10 "standing by" cat "$dir/standby2.log"
check "nothing has been stopped" within 1 "copies: 2" copies
before=$(containers | grep T-web | sort)
check "deploying what runs already" within 1 "deployed 1 services" atlas deploy services.json
check "is noticed" within 5 "deployed: 1 services" cat "$dir/standby1.log"
sleep 2
check "and changes nothing" [ "$(containers | grep T-web | sort)" = "$before" ]
echo '{ "services": { "web": { "count": 1 } } }' >"$dir/bad.json"
check "a file with a mistake is not deployed" within 1 "bad.json: .*image" atlas deploy bad.json
# web as it is, and pair, which the nodes cannot all run: the deploy says so
# once it knows the nodes.
sed 's/} } }$/}, "pair": { "image": "'$image'", "count": 2, "memory": "16m", "ports": ["18090:80"], "constraints": [["node", "IS", "e2e-1"]] } } }/' "$dir/services.json" >"$dir/pair.json"
check "a deploy warns about copies that can never run" within 1 "warning: pair has ports and 2 copies, but only 1 nodes that it may run on" atlas deploy pair.json
service 2 $image deployed
atlas deploy --prune services.json >/dev/null
deployed() { echo "deployed: $(versions | grep -c V=deployed)"; }
check "a change is carried out" within 40 "deployed: 2" deployed
check "deploying it again has nothing to wait for" within 1 "all is well" atlas deploy services.json
check "the status shows it" within 1 "^web +2 of 2 +running" atlas status
check "a service's output can be read" within 1 "==> services/web" atlas logs web
# Services on the web page, which the masters serve to admins, who log in with
# an account. A change is a change of the supervisor's document, stored only
# over the one that it was made from; the supervisor publishes how it is
# doing, and the page reads that (docs/web.md).
cp "${script%/*}/e2e-admin.py" .
web() { $python e2e-admin.py "$@" 2>&1 | tr -d '\r'; }
add_account() { echo "$2" | atlas account add "$1"; } # name, password
who="page:a password for the page" # the account that the page logs in with
check "an admin adds an account for the page" within 0 "^page can log in to the web page" add_account page "a password for the page"
state() { web get $web1 "$who" /admin/state; }
change() { web change $web1 "$who" services "$@"; } # service, JSON, base
check "the supervisor publishes how its services are doing" within 10 'atlas.services/1.*\\"name\\":\\"web\\".*\\"running\\":2' state
check "and which description it uses: the one there is" within 0 '"document":"([0-9a-f]{16})","published":".*\\"applied\\":\\"\1\\"' state
paged='{"image":"'$image'","memory":"16m","args":["sh","-c","echo hello-page; trap exit TERM; while :; do sleep 0.2; done"]}'
check "a service can be added on the page" within 0 '^status 200' change paged "$paged"
check "it runs" within 20 "^paged +1 of 1" atlas status
check "not over a change that the page has not seen" within 0 '^status 409' change paged "$paged" 0000000000000000
check "nor by someone who has not logged in" within 0 '^status 401' web change $web1 - services paged "$paged"
check "a description that is not valid is stored" within 0 '^status 200' change wrong '{"count":1}'
check "but refused by the supervisor, which says why" within 10 '\\"refused\\":\\".*wrong.*image' state
check "atlas status says so too" within 1 "what was deployed is not valid" atlas status
check "and the services stay as they were" within 1 "T-paged" containers
check "a good one is taken up again" within 0 '^status 200' change wrong null
check "and says so" within 10 '\\"refused\\":\\"\\"' state
paged_id() { atlas tasks | grep -o -m 1 'paged\.[0-9a-f]*\.[0-9a-f]*'; }
check "its logs can be read on the page" within 5 "hello-page" web get $web1 "$who" "/admin/logs?task=services/$(paged_id)"
old=$(containers | grep T-paged)
check "it can be restarted" within 0 '^status 200' change paged restart
check "that makes a new container" absent 25 "$old" containers
check "which runs" within 20 "^paged +1 of 1" atlas status
check "deploying a file does not undo that" within 1 "paged: it is not in the file" atlas deploy services.json
check "and says that it would take --prune as well" within 1 "atlas deploy --replace --prune FILE$" atlas deploy services.json
check "by accident" within 1 "^paged +1 of 1" atlas status
as admin services >page.json
check "but one made from it can be deployed" within 1 "all is well" atlas deploy page.json
check "--replace does not remove what is not in it" within 1 "^  paged$" atlas deploy --replace services.json
check "but says how to" within 1 "^Nothing has been deployed. To remove them: atlas deploy --prune FILE$" atlas deploy --replace services.json
check "and leaves it" within 1 "^paged +1 of 1" atlas status
check "with --prune as well it does" within 1 "all is well" atlas deploy --replace --prune services.json
check "and the service goes" absent 15 T-paged containers

# A private registry, which wants a login. Docker's own settings stay as they are.
registry=127.0.0.1:17790
private=$registry/private:1
settings="$dir/home/.atlas/config.json"
cp "$settings" plain.json
remember() { sed "0,/{/s//{ \"registries\": { \"$registry\": $1 },/" plain.json >"$settings"; }
forget_image() { docker rmi -f $private; true; }
# The containers made from the private image. Not by Docker's ancestor filter:
# $private is busybox under another name, and Docker Engine would match the
# containers of every busybox task with it.
private_containers() { docker ps -a --filter "$label" --format '{{.ID}} {{.Image}}' | awk -v i="$private" '$2 == i { print $1 }'; }
# The file has alice and registry-secret, as htpasswd -B makes it.
docker rm -f atlas-e2e-registry >/dev/null 2>&1
docker run -d --name atlas-e2e-registry -p $registry:5000 -e REGISTRY_AUTH=htpasswd -e REGISTRY_AUTH_HTPASSWD_REALM=e2e \
    -e REGISTRY_AUTH_HTPASSWD_PATH=/htpasswd --entrypoint sh registry:2 -c \
    'echo "alice:\$2y\$05\$Ki3ymDbdcFxXgv0ICtrLOuXBEuvdG.AVtAk/YnwLWk3kt4bvqRfEO" >/htpasswd; exec registry serve /etc/docker/registry/config.yml' >/dev/null
check "there is a private registry" within 20 "401" curl -s -o /dev/null -w '%{http_code}' http://$registry/v2/
docker tag $image $private
mkdir docker
echo registry-secret | docker --config "$host/docker" login -u alice --password-stdin $registry >/dev/null 2>&1
check "with an image" docker --config "$host/docker" push $private
forget_image >/dev/null 2>&1
execute_wait private1 --image=$private --command=true
check "without a login it cannot be used" within 1 "no basic auth" said private1
service 2 $private private
remember '{ "username": "alice", "password": "wrong" }'
check "a wrong login is not accepted" within 1 "cannot log in to $registry" person deploy "$host/services.json"
check "and stops the deploy" within 1 "V.*deployed" atlas services
remember '{ "username": "alice" }'
check "one that is not complete neither" within 1 "needs a .*password" person nodes
remember '{ "username": "alice", "password": "registry-secret" }'
person deploy "$host/services.json" >private.log
check "the right one is" within 1 "Logged in to $registry" cat private.log
check "and the service runs" within 1 "all is well" cat private.log
check "deploying again does not log in again" [ "$(person deploy --no-wait "$host/services.json")" = "deployed 1 services" ]
check "the journals do not have the password" [ -z "$(grep -l registry-secret *.journal)" ]
check "nor do the logs" [ -z "$(grep -l registry-secret *.log)" ]
check "all masters have the key" [ "$(cat *.journal.key | wc -c)" = 96 ]
check "a person keeps the login" within 1 "logs the cluster in to $registry" person cluster $cluster --master $first
check "really" within 1 "registry-secret" cat "$settings"
atlas deploy --replace page.json >/dev/null
atlas stop $(owned private1) >/dev/null 2>&1
check "the copies end" absent 30 "$private" docker ps --format '{{.Image}}'
docker rm -f $(private_containers) >/dev/null 2>&1
forget_image >/dev/null 2>&1
old=$(leader)
kill_master $old
# atlas execute picks from the nodes that are up: wait until they are with the new leader.
check "the workers follow the new leader" within 15 "e2e-1 +up" atlas nodes
check "both" within 15 "e2e-2 +up" atlas nodes
execute private2 --image=$private --command="sleep 600"
check "another master can use it" within 15 "running" said private2
restart_master $old
check "all masters are there" within 15 "^m$old .* up +yes" atlas masters
atlas stop $(owned private2) >/dev/null
check "its task ends" task 15 private2 exited
service 2 $image deployed
remember false
check "a login can be removed" within 1 "Logged out of $registry" person deploy --replace --prune "$host/services.json"
docker rm -f $(private_containers) >/dev/null 2>&1
forget_image >/dev/null 2>&1
execute_wait private3 --image=$private --command=true
check "then the image cannot be used any more" within 1 "no basic auth" said private3
cp plain.json "$settings"
docker rm -f atlas-e2e-registry >/dev/null

service 2 atlas-e2e-no-such-image:1 bad
check "deploying a bad version says so" within 1 "not all is well" atlas deploy services.json
check "and so does the status" within 1 "^web +0 of 2 +failing: .*pull access denied.*old version: 1" atlas status
service 2 $image deployed
check "going back repairs it" within 1 "all is well" atlas deploy services.json

# Health checks. The copies are healthy as long as they have their file.
healthy=', "health": { "command": "test -e /tmp/sick && exit 1 || exit 0", "every": 1, "grace": 2 }'
service 2 $image healthy "$healthy"
check "copies can have a health check" within 1 "all is well" atlas deploy services.json
check "and be healthy" [ "$(atlas tasks | grep -c "web.* healthy")" = 2 ]
sick=$(containers | grep T-web | head -n 1)
docker exec $sick sh -c 'touch /tmp/sick'
check "one that fails its check is replaced" absent 25 $sick containers
check "the other is not" [ "$(containers | grep -c T-web)" -ge 1 ]
check "both are healthy again" within 25 "^web +2 of 2 +running" atlas status
service 2 $image sick ', "health": { "command": ["false"], "every": 1, "grace": 1 }'
check "deploying what never gets healthy says so" within 1 "failing: the last copy failed its health check" atlas deploy services.json
check "and leaves a copy of the old version" within 1 "V=healthy" versions
service 2 $image deployed
check "going back repairs that too" within 1 "all is well" atlas deploy services.json
check "without waiting is possible too" [ "$(atlas deploy --no-wait services.json)" = "deployed 1 services" ]
check "what was deployed can be seen" within 1 "V.*deployed" atlas services
kill -9 $s1
docker kill $(containers | grep T-web | head -n 1) >/dev/null
check "the status shows that no supervisor is there" within 1 "The supervisor is not connected|^web +. of 2" atlas status
check "the second takes over" within 40 "connected to the master" cat "$dir/standby2.log"
check "and replaces a copy" within 25 "copies: 2" copies
standby 1
check "the first now stands by" within 10 "standing by" sh -c "tail -n 1 '$dir/standby1.log'"
old=$(leader)
kill_master $old
check "another leader has it too" within 15 "V.*deployed" atlas services
restart_master $old
check "and three masters" within 15 "^m$old .* up +yes" atlas masters
check "the services run" within 25 "copies: 2" copies

# Waiting for a task survives the loss of a leader.
check "a node is back" within 12 "e2e-1 +up" atlas nodes
check "so is the other" within 12 "e2e-2 +up" atlas nodes
execute w --image=$image --command='sleep 12; exit 5'
check "a task that takes a while" within 5 "^cli/x-.* running" said w
old=$(leader)
kill_master $old
wait $xpid_w; code=$?
check "one can wait for it without that leader" [ $code = 5 ]
restart_master $old
check "which returns" within 15 "^m$old .* up +yes" atlas masters

# A certificate is blocked: that of a person, while they are connected.
admin admin --create eve >/dev/null
cp -r eve-$cluster eve
(as eve execute --image=$image --command="sleep 600") >"$dir/eve.log" 2>&1 &
eve=$!
check "an admin is connected" within 8 "^cli/x-.* running" cat "$dir/eve.log"
x_v=$(grep -o -m 1 'cli/x-[0-9a-f]*' "$dir/eve.log" | cut -d/ -f2)
check "their certificate is blocked" within 0 "eve is blocked.* 1 disconnected" atlas cert block eve
wait $eve; code=$?
check "which disconnects them" [ $code = 1 ]
check "with the reason" grep -q "this certificate has been blocked" "$dir/eve.log"
check "and keeps them out" within 0 "this certificate has been blocked" as eve nodes
check "what they started runs" task 0 v running
check "it shows who did that" within 0 "^eve +blocked +20.* me +20" atlas cert blocked
check "one can block oneself, except for what one uses" within 0 "me is blocked, except for" atlas cert block me
check "and go on" within 0 "^me +blocked" atlas cert blocked
check "then unblock oneself" within 0 "me is not blocked any more" atlas cert unblock me
check "and block oneself again" within 0 "me is blocked, except for" atlas cert block me
check "what is not blocked stays so" within 0 "it was not blocked" atlas cert unblock e2e-2

# That of a manager that uses the API, while its stream is open.
$python e2e-api.py hold $api1 apitest 30 >api-hold.out 2>&1 & # not through tr, which would hold the lines back
check "a manager subscribes" within 10 '"subscribed"' cat api-hold.out
check "its certificate is blocked" within 0 "apitest is blocked.* 1 disconnected" atlas cert block apitest
check "which ends its stream, saying why" within 5 "this certificate has been blocked" cat api-hold.out
check "and keeps it out" within 0 "^status: 403" api_call hold $api1 apitest 1

# The web page, which every master serves at its own address. A browser logs
# in with an account, and that master keeps the session. A follower passes
# what the page asks on to the leader's manager API, with its own certificate
# and the account, and the leader checks the account again (docs/web.md).
lead=$(leader); eval "lead_api=\$api$lead lead_web=\$web$lead"
follower=$(for i in 1 2 3; do [ $i = $lead ] || echo $i; done | head -n 1); eval "follower_api=\$api$follower follower_web=\$web$follower"
check "a master sends a browser to the page" within 0 "^status 302 /admin/" web get $follower_web - /
check "and serves it to anyone, also when it does not lead" within 0 "^<!doctype html>" web get $follower_web - /admin/
check "its certificate is for the master's address, once a browser trusts it" within 0 "^trusted" web trust $follower_web m$follower
check "the leader says what the cluster has and runs" within 0 '"name":"e2e-1"' web get $lead_web "$who" /admin/state
check "so does a follower: what the leader says" within 5 '"id":"services","status":"connected"' web get $follower_web "$who" /admin/state
check "with what the supervisor publishes, also at a follower" within 5 'atlas.services/1' web get $follower_web "$who" /admin/state
check "only to someone who has logged in" within 0 "^status 401" web get $follower_web - /admin/state
check "not with a wrong password" within 0 "^status 401" web login $lead_web page wrong
check "nor with a name that has no account" within 0 "^status 401" web login $lead_web nobody "a password for the page"
# Tries count when they come in, so that sending them at once gains nothing:
# after 3, the next has to wait. Another master, which has seen no wrong ones.
check "logins sent at once from one address count before they are checked" within 0 "^status 429" web logins $follower_web page wrong 5
check "a right password ends the wait" within 5 '"account":"page"' web login $follower_web page "a password for the page"
check "only the page itself asks" within 0 "^status 403" web get $lead_web "$who" /admin/state bare
check "not another site" within 0 "^status 403" web get $follower_web "$who" /admin/state Origin=https://evil.example
check "a master of the cluster may pass on what the page asks" within 0 '"name":"e2e-1"' web pass $lead_api m$follower page /admin/state
check "but the leader checks the account itself: only one that is there" within 0 "there is no such account" web pass $lead_api m$follower nobody /admin/state
check "a manager cannot pass anything on" within 0 "only a master of this cluster" web pass $lead_api services page /admin/state
check "nor an admin" within 0 "only a master of this cluster" web pass $lead_api admin page /admin/state
admin master --create-config m9 >/dev/null
check "nor a master that is not of the cluster" within 0 "only a master of this cluster" web pass $lead_api m9 page /admin/state
check "nor one of another cluster" within 0 "^status refused" web pass $lead_api stranger page /admin/state
check "only what the leader answers is passed on" within 0 "^status 403" web pass $lead_api m$follower page /admin/
check "one that does not lead sends it to the leader, and no further" within 0 "^status 307 https://$lead_api/admin/state" web pass $follower_api m$lead page /admin/state
check "another account is added" within 0 "^gone can log in" add_account gone "another password for the page"
check "atlas accounts lists them" within 0 "^gone$" atlas accounts
cookie=$(web cookie $lead_web gone "another password for the page")
check "it logs in, and its session works" within 0 '"name":"e2e-1"' web get $lead_web "$cookie" /admin/state
check "it gets a new password" within 0 "^gone can log in" add_account gone "a new password for gone"
check "which ends the session that logged in with the old one" within 0 "^status 401" web get $lead_web "$cookie" /admin/state
check "the new password logs in" within 0 '"account":"gone"' web login $lead_web gone "a new password for gone"
check "one that is removed" within 0 "^gone removed" atlas account remove gone
check "cannot log in any more" within 0 "^status 401" web login $lead_web gone "a new password for gone"

# Accounts added at the same time: each is either stored, or refused and told
# to try again; none is lost because another was stored at that moment.
accounts_kept() { # names
    list=$(atlas accounts)
    for n in "$@"; do
        if grep -q "^$n can log in" add-$n.out; then
            echo "$list" | grep -qx "$n" || { echo "lost $n"; return; }
        else
            grep -q "try again" add-$n.out || { echo "neither $n"; return; }
        fi
    done
    echo kept
}
pids=
for n in c1 c2 c3 c4; do add_account $n "a password for $n" >add-$n.out 2>&1 & pids="$pids $!"; done
wait $pids
check "accounts added at the same time: none is lost" within 0 "^kept$" accounts_kept c1 c2 c3 c4
for n in $(atlas accounts | grep -x 'c[1-4]'); do atlas account remove $n >/dev/null; done
check "the page cannot read the accounts" within 0 "^status 404" web get $lead_web "$who" "/admin/document?manager=atlas.accounts"

# Stopping a task, at a follower: any task, as atlas stop does.
execute w --image=$image --command="echo output-for-the-page; sleep 600"
check "an admin's task runs" task 15 w running
check "its output can be read on the page, at a follower too" within 10 "output-for-the-page" web get $follower_web "$who" "/admin/logs?task=cli/$(xid w)"
check "but only of a task that exists" within 0 "^status 404" web get $lead_web "$who" "/admin/logs?task=cli/x-nothing"
check "named as owner/id" within 0 "^status 400" web get $lead_web "$who" "/admin/logs?task=nothing"
check "and only by someone who has logged in" within 0 "^status 401" web get $lead_web - "/admin/logs?task=cli/$(xid w)"
stop_w() { web post $follower_web "$who" /admin/stop "{\"owner\": \"cli\", \"id\": \"$(xid w)\"}"; }
check "it is stopped on the page" within 0 "^status 202" stop_w
check "as atlas stop does" task 15 w exited
check "stopping it again changes nothing" within 0 "already ended" stop_w
check "nor what does not exist" within 0 "^status 404" web post $follower_web "$who" /admin/stop '{"owner": "cli", "id": "x-nothing"}'
copy=$(atlas tasks | grep -o -m 1 'services/web[^ ]*' | cut -d/ -f2)
check "a copy of a service runs" [ -n "$copy" ]
check "a manager's task too" within 0 "^status 202" web post $lead_web "$who" /admin/stop "{\"owner\": \"services\", \"id\": \"$copy\"}"
others() { echo "copies: $(atlas tasks | grep -v "$copy" | grep -c 'services/web.* running')"; } # without the one that was stopped
check "which decides what comes next: the supervisor replaces it" within 25 "copies: 2" others

# When the leader is gone, the follower asks the next one. Meanwhile it says
# why it cannot, and nothing else.
old=$(leader)
page_at=$(for i in 1 2 3; do [ $i = $old ] || echo $i; done | head -n 1); eval "page_web=\$web$page_at"
kill_master $old
: >"$dir/during.out"
asks() { web get $page_web "$who" /admin/state | tee -a "$dir/during.out"; }
check "a follower answers again once another leads" within 20 '"name":"e2e-1"' asks
check "and until then only says why not" [ -z "$(grep '^status' "$dir/during.out" | grep -Ev '^status (200|502|503|504) ')" ]
restart_master $old
check "three masters again" within 15 "^m$old .* up +yes" atlas masters
check "and the workers are with the leader again" within 15 "e2e-1 +up" atlas nodes
check "both of them" within 15 "e2e-2 +up" atlas nodes

# That of a worker.
before=$(containers | sort)
check "a worker is blocked" within 0 "e2e-2 is blocked.* 1 disconnected" atlas cert block e2e-2
wait $worker2 2>/dev/null
check "it stops" within 1 "refused this worker: this certificate has been blocked" cat "$dir/worker2.log"
check "its containers do not" [ "$(containers | sort)" = "$before" ]
old=$(leader)
kill_master $old
check "another leader" within 15 "^m[^$old] .* leader" atlas masters
start_worker 2; wait $worker2 2>/dev/null
check "refuses it as well" [ "$(grep -c "this certificate has been blocked" "$dir/worker2.log")" = 2 ]
restart_master $old
check "and the first one is back" within 15 "^m$old .* up +yes" atlas masters
check "once more" within 0 "e2e-2 is blocked" atlas cert block e2e-2
(mkdir again && cd again && admin worker --create-config e2e-2 >/dev/null) # in no time, but it counts as a new one
mv again/e2e-2 e2e-2-new
cp e2e-2-new/*.pem e2e-2/
start_worker 2
check "with a new certificate the worker connects" within 15 "e2e-2 +up" atlas nodes
check "it is unblocked" within 0 "e2e-2 is not blocked any more" atlas cert unblock e2e-2
check "workers keep the blocks, in case all masters are lost" within 10 '"blocks"' cat "$dir/e2e-1/cluster.json"
check "and not in the list" absent 0 "^e2e-2" atlas cert blocked
check "but everything that was done is" within 0 "^e2e-2 +unblocked .* me " atlas cert blocked --all

# That of a master.
lead=$(leader)
check "a leader cannot be blocked" within 0 "that is the master that leads" atlas cert block m$lead
other=$((lead % 3 + 1)); third_one=$((other % 3 + 1))
kill_master $third_one
check "a master is away" within 10 "^m$third_one .* down" atlas masters
check "a master that cannot be missed is not blocked" within 0 "too few of the other masters" atlas cert block m$other
restart_master $third_one
check "it is back" within 15 "^m$third_one .* up +yes" atlas masters
check "now it can be" within 0 "m$other is blocked" atlas cert block m$other
check "but not another right after it" within 0 "too few of the other masters" atlas cert block m$third_one
check "nor removed" within 0 "too few of the other masters" atlas remove master m$third_one
check "that master takes no part any more" within 10 "^m$other .* down" atlas masters
check "the others do not talk to it" grep -q "the certificate of master m$other has been blocked" "$(log_of $lead)" "$(log_of $third_one)"
check "nor it to them" within 10 "refused us: this certificate has been blocked" cat "$(log_of $other)"
# A worker that knows only that master, with the blocks that e2e-1 keeps.
check "workers have the block" within 10 "00026d3$other" cat "$dir/e2e-1/cluster.json"
mkdir "$dir/wary"
cp "$dir"/e2e-1/*.pem "$dir/wary/"
$python -c 'import json, sys; d = json.load(open(sys.argv[1])); d.pop("masters", None); json.dump(d, open(sys.argv[2], "w"))' e2e-1/cluster.json wary/cluster.json
settings wary "\"name\": \"e2e-1\", \"tls\": \".\", \"masters\": [\"127.0.0.1:$((port + other - 1))\"], \"keep\": 600"
timeout 5 "$bin/atlas" worker wary 2>"$dir/wary.log"
check "nor does a worker" grep -q "refusing the master at .*: the certificate of master m$other has been blocked" "$dir/wary.log"
kill_master $other
(cd again && admin master --create-config m$other >/dev/null)
cp again/m$other/*.pem m$other/
restart_master $other
check "with a new certificate it does" within 20 "^m$other .* up +yes" atlas masters
atlas stop $(owned v) >/dev/null

# One loses its disk. Not the first: that one starts the cluster.
lost=2; [ "$(leader)" = 2 ] && lost=3
kill_master $lost
rm "$dir/m$lost.journal"
start_m $lost
check "a master without its journal asks to take part again" within 10 "master m$lost has lost its journal; it takes part again" cat "$(log_of $(leader))"
check "it gets the whole state, and its vote back" within 15 "^m$lost .* up +yes" atlas masters

# Removing masters. A manager enters the cluster at one master, which sends it
# on to the leader: removing another master, even the leader, changes nothing
# for it. The supervisors enter at m1, so m1 is not the one removed.
if [ "$(leader)" = 1 ]; then
    kill_master 1
    check "another leads while m1 is away" within 15 "^m[23] .* leader" atlas masters
    restart_master 1
    check "m1 is back" within 15 "^m1 .* up +yes" atlas masters
    check "and the supervisors with it" within 20 "^services +connected" atlas managers
fi
mark() { mark1=$(wc -l <"$dir/standby1.log"); mark2=$(wc -l <"$dir/standby2.log"); }
since() { tail -n +$((mark1 + 1)) "$dir/standby1.log"; tail -n +$((mark2 + 1)) "$dir/standby2.log"; } # what the supervisors said since mark
admin manager --create-config prober >/dev/null # apitest is blocked by now
mark
old=$(leader)
removed_api=$(api_of $old)
check "a leader can be removed" within 5 "m$old removed" atlas remove master m$old
check "another takes its place" within 15 "^m[^$old] .* leader" atlas masters
check "and it is not in the list" [ -z "$(atlas masters | grep "^m$old ")" ]
check "the workers say where the new one is" within 15 "^$(api_of $(leader))$" master_file
$python data/lookup.py e2e-1/lookup fresh.txt 127.0.0.1 /api/v1/masters # relative: a Windows Python cannot read /tmp/...
check "a program that starts now finds the masters from it" within 0 "^200 .*$(api_of $(leader))" cat fresh.txt
check "without the one that was removed" absent 0 "$removed_api" cat fresh.txt
check "a leader that was removed knows it" within 5 "this master was removed from the cluster" cat "$(log_of $old)"
check "and tells managers so, and sends them nowhere" within 5 "^410 $" api_call probe "$(eval echo \$api$old)" prober
check "and admins on its page" within 0 "^status 410" web get "$(eval echo \$web$old)" "$who" /admin/state
check "nor may it pass on what the page asks" within 5 "only a master of this cluster" web pass "$(eval echo \$api$(leader))" m$old page /admin/state
check "it ends the supervisor's stream, saying why" within 10 "the master ended the stream: this master was removed from the cluster" since
check "the supervisors carry on through m1" within 15 "^services +connected" atlas managers
check "the service has not noticed" within 15 "copies: 2" copies

# Without its journal and its cluster.json, a master that was removed can join
# again, as docs/raft.md says.
kill_master $old
rm "$dir/m$old.journal" "$dir/m$old/cluster.json"
start_m $old
check "a master that was removed joins again without its journal" within 30 "^m$old .* up +yes" atlas masters

# A manager whose own master is removed finds the others in the list that it
# keeps in cluster.json. That master is a follower, which Raft does not send the
# list without it: the leader tells it, and again when it connects after a
# restart. These supervisors run from their folder, which keeps the list.
lead=$(leader)
gone=2; [ "$lead" = 2 ] && gone=3 # neither m1 nor the leader
api_gone=$(eval echo \$api$gone)
told() { echo "told: $(grep -c "master m$gone was removed from the cluster, and is told so" "$(log_of $lead)")"; }
kill -9 $s1 $s2; wait $s1 $s2 2>/dev/null
kept() { # number, the master's API: a supervisor that runs from its folder
    settings services "\"tls\": \".\", \"master\": \"$2\", \"standby\": true"
    "$bin/atlas" supervisor "$host/services" 2>>"$dir/standby$1.log" &
    eval "s$1=$!"
    services="${s1:-} ${s2:-}"
}
check "the supervisors are away" within 20 "^services +away" atlas managers
check "the page shows that" within 0 '"id":"services","status":"away"' state
check "a change on the page is stored all the same" within 0 '^status 200' change web same
check "and waits for them" absent 0 '"document":"([0-9a-f]{16})","published":".*\\"applied\\":\\"\1\\"' state
mark
kept 1 $api_gone; kept 2 $api_gone
check "they can enter at another master" within 20 "^services +connected" atlas managers
check "and keep where all masters are" within 10 "$api1" cat services/cluster.json
check "and take up what was stored while they were away" within 20 '"document":"([0-9a-f]{16})","published":".*\\"applied\\":\\"\1\\"' state
check "a follower can be removed" within 5 "m$gone removed" atlas remove master m$gone
check "the leader tells it" within 10 "^told: 1$" told
check "so it knows" within 10 "this master was removed from the cluster" cat "$(log_of $gone)"
check "and does not lead managers astray" within 5 "^410 $" api_call probe $api_gone prober
check "a stream that the leader has stays" within 0 "^services +connected" atlas managers
kill -9 $s1 $s2; wait $s1 $s2 2>/dev/null
check "the supervisors are away again" within 20 "^services +away" atlas managers
mark
kept 1 $api_gone; kept 2 $api_gone
check "restarted, they hear that their master was removed" within 20 "the master at $api_gone was removed from the cluster" since
check "and enter at another one that they kept" within 20 "^services +connected" atlas managers
check "their containers keep running" [ "$(containers | grep -c T-web)" = 2 ]
n=$(told | cut -d' ' -f2)
kill_master $gone; restart_master $gone
check "restarted with its journal, it is told when it connects" within 20 "^told: $((n + 1))$" told
check "and knows it again" within 10 "^410 $" api_call probe $api_gone prober
kill -9 $s1 $s2; wait $s1 $s2 2>/dev/null
standby 1; standby 2
check "given another master, they enter again" within 20 "^services +connected" atlas managers
check "the service has not noticed" within 15 "copies: 2" copies
sleep 2
check "the masters' state is the same" task 1 f running
atlas stop $(owned f) >/dev/null # if a master that is blocked now signed them, a recovery would not take them over
atlas stop $(owned d) >/dev/null

# A task whose end the masters have on record, and whose container its worker
# still keeps when they lose everything: the second worker keeps it long.
kill $worker2; wait $worker2 2>/dev/null
start_worker 2 600
check "once its node is up again" within 20 "tester/done on e2e-2" tester '{"id": "done", "node": "e2e-2", "image": "'$image'", "memory": "16m", "args": ["sh", "-c", "exit 4"]}' wait
check "a task ends while the masters are there" task 30 done "exited .*code 4"
# The record of a task that is gone when they lose everything: no master of
# the next instance knows it.
tester '{"id": "proof", "node": "e2e-1", "image": "'$image'", "memory": "16m", "args": ["sleep", "900"]}' >/dev/null
check "a task whose record outlives it" task 30 proof running
record=$(docker inspect -f '{{index .Config.Labels "atlas.record"}}' $(docker ps -q --filter name=T-proof --filter "$label"))
atlas stop tester/proof >/dev/null
check "its container goes" absent 30 T-proof containers -a

# All masters lose everything. What runs is still there, and is taken over.
# A new version replaces every copy, so that none was started while the
# master that is blocked now led: a recovery would not take that over.
echo '{ "services": { "web": { "image": "'$image'", "count": 2, "memory": "16m", "env": { "V": "before-loss" },
    "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] } } }' >"$dir/services.json"
atlas deploy --replace services.json >/dev/null
execute early --image=$image --command="sleep 900"
fresh() { echo "fresh: $(versions | grep -c V=before-loss) of $(containers | grep -c T-web)"; }
check "two copies, before everything is lost" within 40 "fresh: 2 of 2" fresh
tester '{"id": "late", "node": "e2e-1", "image": "'$image'", "memory": "16m", "args": ["sh", "-c", "sleep 15; exit 3"]}' >/dev/null
check "and a task that will end" task 10 late running
sleep 5 # what has been replaced is cleaned up
before=$(containers | grep -v T-late | sort); ids=$(docker ps -q --filter "name=services-T-web" --filter "$label" | sort)
kill_master 1; kill_master 2; kill_master 3
kill -9 $worker1; wait $worker1 2>/dev/null # this one has to learn it from the containers
rm -f "$dir"/*.journal "$dir"/*.journal.key
check "a task ends with no master there" absent 25 T-late containers
# m1 starts again with an empty journal, and asks m2 to let it join: it does not answer.
settings m1 "\"tls\": \".\", \"listen\": \"$first\", \"api\": \"$api1\", \"master\": \"$second\", \"journal\": \"../atlas.journal\",
    \"lost_after\": $patience, \"compact\": \"4k\""
"$bin/atlas" master "$host/m1" 2>>"$dir/master.log" &
m1=$!
start_worker 1
check "a master that no master leads hears the workers" within 30 "e2e-2 +instance" admin recover --master $first </dev/null
check "all of them" within 10 "e2e-1 +instance" admin recover --master $first </dev/null
check "and nothing is done without an answer" within 0 "Nothing was done" admin recover --master $first </dev/null
admin recover --master $first </dev/null >recover.out # kept, to see what it was if this fails
failed=$failures
check "the blocks that workers kept are not lost" grep -q "Blocked:.* eve" recover.out
[ $failures = $failed ] || sed 's/^/      /' recover.out
check "the CA's key makes it lead a new instance" within 0 "leads instance .* generation 1" admin recover --master $first --yes </dev/null
check "a new master finds the nodes" within 30 "e2e-1 +up" atlas nodes
check "and a person follows it" within 1 "e2e-1 +up" person nodes
check "both" within 30 "e2e-2 +up" atlas nodes
check "claims wait while it recovers" within 0 "being recovered" atlas execute --image=$image --command=true
check "the supervisor follows the instance that the recovery made" within 15 "the masters lead instance .* which a recovery made from" cat "$dir/standby1.log" "$dir/standby2.log"
check "until the admin says it is done" within 0 "claims are accepted again" admin recover --done
check "the supervisor waited for that, and was told" within 5 "the cluster is recovered: claims are accepted again" cat "$dir/standby1.log" "$dir/standby2.log"
check "without claiming meanwhile" [ "$(cat "$dir/standby1.log" "$dir/standby2.log" | grep -c 'starting web')" -lt 100 ] # in all, also before
check "the new masters have the blocks" within 0 "^eve +blocked" atlas cert blocked
check "it takes over the services" within 5 "copies: 2" copies
check "and other tasks" task 1 early running
check "also the end of one" task 5 late "exited .*code 3"
check "and of one whose end was on record before" task 5 done "exited .*code 4"
check "after which its container goes" absent 20 T-late containers -a
check "deploying again has nothing to do" within 1 "all is well" atlas deploy services.json
sleep 5
check "no container was started or stopped" [ "$(containers | sort)" = "$before" ]
check "they are the same ones" [ "$(docker ps -q --filter "name=services-T-web" --filter "$label" | sort)" = "$ids" ]
check "what may be secret is not in their labels" absent 0 "trap" docker inspect -f '{{json .Config.Labels}}' $ids
docker rm -f $(docker ps -q --filter "name=services-T-web" --filter "$label" | head -1) >/dev/null
check "a copy that fails is replaced" within 20 "copies: 2" copies

# A new machine cannot show where it comes from, so no record of it is taken
# over. Only a container that still runs makes it wait for an admin. Its
# container has Atlas's labels, but not the name that Atlas would give it: the
# worker finds out how it is all the same.
newcomer() { # number, and how to run its container: as a task whose record it has
    n=$1; shift
    admin worker --create-config e2e-$n >/dev/null
    docker run --name e2e-proof$n --label "$label_value" --label atlas.node=e2e-$n --label atlas.owner=tester --label atlas.task=proof --label "atlas.record=$record" "$@" >/dev/null
    settings e2e-$n "\"name\": \"e2e-$n\", \"tls\": \".\", \"masters\": [\"$first\"], \"cpu\": 1, \"memory\": \"512m\""
    "$bin/atlas" worker "$host/e2e-$n" 2>>"$dir/worker$n.log" &
    eval "worker$n=$!"
}
label_value=${label#label=}
newcomer 4 $image true
check "a machine whose container it cannot prove has ended is up" within 20 "e2e-4 +up" atlas nodes
check "without that task being taken over" absent 0 "tester/proof" atlas tasks --all
kill $worker4; wait $worker4 2>/dev/null
docker rm -f e2e-proof4 >/dev/null
newcomer 5 -d $image sleep 900
check "one whose container still runs is unverified" within 20 "e2e-5 +unverified" atlas nodes
kill $worker5; wait $worker5 2>/dev/null
docker rm -f e2e-proof5 >/dev/null

# A new machine whose container nothing shows to come from this cluster waits for an admin.
admin worker --create-config e2e-3 >/dev/null
docker run -d --name e2e-stray --label "atlas.cluster=$cluster" --label atlas.node=e2e-3 --label atlas.owner=cli --label atlas.task=stray $image sleep 900 >/dev/null
settings e2e-3 "\"name\": \"e2e-3\", \"tls\": \".\", \"masters\": [\"$first\"], \"cpu\": 1, \"memory\": \"512m\""
"$bin/atlas" worker "$host/e2e-3" 2>>"$dir/worker3.log" &
worker3=$!
check "a machine with containers that nothing proves is unverified" within 20 "e2e-3 +unverified" atlas nodes
check "an admin sees what it has" within 0 "1 that do not say which task" atlas nodes trust e2e-3 </dev/null
check "nothing is done without an answer" within 0 "Nothing was done" atlas nodes trust e2e-3 </dev/null
check "trusting it" within 0 "e2e-3 is trusted" atlas nodes trust e2e-3 --yes
check "makes it up" within 10 "e2e-3 +up" atlas nodes
kill $worker3; wait $worker3 2>/dev/null
docker rm -f e2e-stray >/dev/null

check "no master failed" [ -z "$(grep -lE 'assert|not valid$' "$dir"/m?.log "$dir/master.log")" ]
echo '{ "services": {} }' >"$dir/services.json"
check "a file that leaves out a service does not remove it" within 1 "so they would be removed:$" atlas deploy services.json
check "nothing changed" within 1 "copies: 2" copies
atlas deploy --prune services.json >/dev/null
check "services that are no longer there are stopped with --prune" absent 20 T-web containers

kill $m1 $m2 $m3 $worker1 $worker2 $services 2>/dev/null # a clean exit, so that sanitizers report leaks
wait $m1 $m2 $m3 $worker1 $worker2 $services 2>/dev/null
grep -hE 'ERROR|runtime error|Sanitizer' "$dir"/*.log && failures=$((failures + 1))
if [ $failures -gt 0 ]; then
    echo "$failures failed"
    tail -n 30 "$dir"/*.log
    exit 1
fi
echo "all passed"
