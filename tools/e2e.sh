#!/bin/sh
# End-to-end test: a master and two agents running real containers.
# Usage: tools/e2e.sh BUILD_DIR   (needs Docker; takes about four minutes)
# Touches only containers labelled atlas.cluster=atlas-e2e.
set -u
bin=$(cd "$1" && pwd)
dir=$(mktemp -d)
cluster=atlas-e2e
port=17700
label="label=atlas.cluster=$cluster"
image=busybox:1.36.0-musl
failures=0
services=
MSYS_NO_PATHCONV=1
export ATLAS_MASTER=127.0.0.1:$port MSYS_NO_PATHCONV

start_master() {
    (cd "$dir" && exec "$bin/atlas-master" --listen $ATLAS_MASTER --cluster $cluster --lost-after 5 --compact 4k 2>>master.log) &
    master=$!
}
start_agent() { # number
    "$bin/atlas-agent" --cluster $cluster --master $ATLAS_MASTER --name e2e-$1 --cpu 1 --memory 512m --keep 4 2>>"$dir/agent$1.log" &
    eval "agent$1=$!"
}
start_services() {
    (cd "$dir" && exec "$bin/atlas-services" --cluster $cluster --master $ATLAS_MASTER services.json 2>>services.log) &
    services=$!
}
# Describes a service that stops quickly when asked to.
service() { # count, image, version
    cat >"$dir/services.json" <<END
{ "services": { "web": { "image": "$2", "count": $1, "memory": "16m", "env": { "V": "$3" },
    "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] } } }
END
}
copies() { echo "copies: $(atlas tasks | grep "services/web.* running" | grep -c "${1:-}")"; }
versions() { docker inspect -f '{{.Config.Env}}' $(containers | grep T-web); }
atlas() { "$bin/atlas" --cluster $cluster "$@" 2>&1 | tr -d '\r'; }
containers() { docker ps "$@" --filter "$label" --format '{{.Names}}'; }
cleanup() {
    kill -9 $master $agent1 $agent2 $services 2>/dev/null
    docker rm -f $(containers -a) >/dev/null 2>&1
    [ $failures -gt 0 ] || { sleep 1; rm -rf "$dir"; }
}
trap cleanup EXIT

check() { # description, command...
    what=$1; shift
    if "$@" >/dev/null 2>&1; then echo "ok    $what"
    else echo "FAIL  $what"; failures=$((failures + 1)); atlas tasks | sed 's/^/      /'; fi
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
task() { within "$1" "cli/$2 .* $3" atlas tasks; }

docker rm -f $(containers -a) >/dev/null 2>&1
docker rmi $image >/dev/null 2>&1
start_master; start_agent 1; start_agent 2

check "both nodes connect" within 15 "e2e-1 +up" atlas nodes
check "both nodes connect (2)" within 15 "e2e-2 +up" atlas nodes

check "a task pulls its image and runs" within 1 "cli/a on e2e-1: running" atlas run --name a --node e2e-1 --cpu 0.25 --memory 32m --env X=1 $image sleep 600
check "in a labelled container with limits" within 1 "^250000000 33554432 .*X=1" \
    docker inspect -f '{{.HostConfig.NanoCpus}} {{.HostConfig.Memory}} {{.Config.Env}}' atlas-cli-T-a
check "the node shows the usage" within 1 "e2e-1 .* 0.25 / 1.00 +32 / 512" atlas nodes

atlas run --name code --node e2e-1 $image sh -c 'exit 3' >/dev/null
check "an exit code is reported" task 10 code "exited .*code 3"
check "a missing image fails with a reason" within 1 "failed \(.+\)" atlas run --name noimage atlas-e2e-no-such-image:1
check "a bad command fails with a reason" within 1 "failed \(.+\)" atlas run --name nocmd $image /no/such/command
check "a claim that does not fit is rejected" within 1 "claim rejected: not enough" atlas run --node e2e-1 --cpu 0.9 $image true
check "a claim on an unknown node is rejected" within 1 "claim rejected: no such node" atlas run --node nope $image true
check "a task ID cannot be reused" within 1 "claim rejected: the task ID" atlas run --name a $image true

atlas run --name web --node e2e-2 --port 18080:80 $image sh -c 'mkdir /www; echo hello-atlas >/www/index.html; exec httpd -f -p 80 -h /www' >/dev/null
check "a published port works" within 5 hello-atlas curl -s http://127.0.0.1:18080/
check "a taken port is rejected" within 1 "claim rejected: not enough resources, or a port" atlas run --node e2e-2 --port 18080:81 $image true
check "stopping a task works" within 1 "cli/web on e2e-2: exited" atlas stop cli/web
check "ended containers are cleaned up" absent 20 "T-(web|code)" containers -a

kill -9 $agent1
sleep 1
check "containers survive their agent" within 1 "T-a$" containers
start_agent 1
check "a restarted agent finds them" within 10 "1 existing containers" cat "$dir/agent1.log"
check "the node is back up" within 10 "e2e-1 +up" atlas nodes
sleep 3
check "and the task is still running" task 1 a running
check "in the same container" within 1 "T-a$" containers

kill -9 $master
sleep 1
docker kill atlas-cli-T-a >/dev/null
start_master
check "a restarted master remembers" task 10 code "exited .*code 3"
check "and learns what it missed" task 10 a "exited .*code 137"
check "nodes reconnect to it" within 10 "e2e-1 +up" atlas nodes
check "and it accepts claims" within 1 "cli/b on e2e-1: running" atlas run --name b --node e2e-1 $image sleep 600

docker rm -f atlas-cli-T-b >/dev/null
check "a removed container is noticed" task 10 b "lost .*removed"

atlas run --name c --node e2e-1 $image sleep 600 >/dev/null
kill -9 $agent1
check "a dead node is declared lost" within 15 "e2e-1 +lost" atlas nodes
check "and so are its tasks" task 1 c "lost .*the node was lost"
check "its resources are free again" within 1 "e2e-1 .* 0.00 / 1.00" atlas nodes
check "new tasks go elsewhere" within 1 "cli/d on e2e-2: running" atlas run --name d $image sleep 600
start_agent 1
check "a returning node stops lost tasks" absent 30 "T-c$" containers
check "a lost task stays lost" task 1 c lost

for i in $(seq 25); do
    atlas run --name many-$i --node e2e-2 $image true >/dev/null
done
ended() { echo "ended: $(atlas tasks | grep -cE "cli/.* (exited|failed|lost) ")"; }
check "old tasks are forgotten" within 10 "ended: 20$" ended
check "but not the last ones" task 5 many-25 exited
check "the journal is compacted" within 1 "compacted the journal" cat "$dir/master.log"
check "and their containers are gone" absent 20 "T-many" containers -a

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
check "copies survive their scheduler" within 5 "copies: 2" copies
start_services
check "a restarted scheduler picks up where it was" within 15 "copies: 3" copies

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
check "a bad update fails" within 15 "web.* failed" atlas tasks
sleep 15
check "but costs only one copy" within 1 "copies: 2" copies
check "and is not retried all the time" [ $(atlas tasks | grep -c "web.* failed") -le 5 ]
service 3 $image two
check "going back repairs it" within 20 "copies: 3" copies

kill -9 $agent1
check "a service moves off a dead node" within 25 "copies: 3" copies e2e-2
start_agent 1
check "its old copies are stopped" absent 30 "T-web" sh -c "docker ps --filter '$label' --filter label=atlas.node=e2e-1 --format '{{.Names}}'"

kill -9 $master
start_master
sleep 8
check "nothing changes when the master restarts" within 5 "copies: 3" copies
echo '{ "services": {} }' >"$dir/services.json"
check "removing a service stops it" absent 15 T-web containers

"$bin/atlas-agent" --cluster $cluster --master $ATLAS_MASTER --name e2e-2 2>>"$dir/twin.log" &
twin=$!
check "an agent whose name is taken over exits" within 10 "newer instance has taken over" cat "$dir/agent2.log"
kill -9 $twin 2>/dev/null
check "its containers keep running" within 1 "T-d$" containers

kill $master $agent1 $services 2>/dev/null # a clean exit, so that sanitizers report leaks
wait $master $agent1 $services 2>/dev/null
grep -hE 'ERROR|runtime error|Sanitizer' "$dir"/*.log && failures=$((failures + 1))
if [ $failures -gt 0 ]; then
    echo "$failures failed"
    tail -n 30 "$dir"/*.log
    exit 1
fi
echo "all passed"
