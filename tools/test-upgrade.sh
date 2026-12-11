#!/bin/sh
# Upgrades a running cluster: by hand from a version that cannot do so by
# itself, and then with "atlas upgrade". On Linux, with Docker.
# Usage: tools/test-upgrade.sh OLD NEW NEXT   (programs: OLD is one before 0.6,
# NEW and NEXT are from now, built with another -DATLAS_RELEASE; about 5 minutes)
# Touches only containers labelled atlas.cluster=atlas-upgrade.
set -u
old=$(realpath "$1") new=$(realpath "$2") next=$(realpath "$3")
dir=$(mktemp -d)
cluster=atlas-upgrade
label="label=atlas.cluster=$cluster"
image=busybox:1.36.0-musl
failures=0
masters=127.0.0.1:17801,127.0.0.1:17802,127.0.0.1:17803
export ATLAS_MASTER=$masters ATLAS_TLS=$dir/alice
cd "$dir"

atlas() { "$cli" --cluster $cluster "$@" 2>&1; }
containers() { docker ps "$@" --filter "$label" --format '{{.ID}} {{.Names}}' | sort; }
cleanup() {
    for p in m1 m2 m3 w1 w2 services; do eval "kill -9 \${pid_$p:-}" 2>/dev/null; done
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
start() { # m1, m2, m3, w1, w2 or services: each is a server of its own, with its own program
    case $1 in
    m1) args="master --init --name m1 --listen 127.0.0.1:17801" ;;
    m?) args="master --name $1 --listen 127.0.0.1:1780${1#m}" ;;
    w?) args="worker --name $1 --keep 600" ;;
    *) args="manager supervisor" ;;
    esac
    case $1 in m?) ;; *) args="$args --master 127.0.0.1:17801 --master 127.0.0.1:17802 --master 127.0.0.1:17803" ;; esac
    (cd $1 && exec ./atlas $args --cluster $cluster --tls . 2>>log) &
    eval "pid_$1=$!"
}
stop() { eval "kill \$pid_$1; wait \$pid_$1" 2>/dev/null; }
by_hand() { stop $1; cp "$2" $1/atlas; start $1; sleep 2; }
leader() { atlas masters | sed -n 's/^\(m[123]\) .* leader .*/\1/p'; }
unharmed() { containers >now; diff before now; }
all_have() { # version, state
    list=$(atlas upgrade); echo "$list"
    [ $(echo "$list" | grep -c " $1 .*${2:-up to date}") = 6 ] && echo "all six"
}
runs() { within 10 "cli/$1 .*: running" atlas run --name $1 --memory 8m $image sleep 900; }
fake() { # what it does: a program that claims to be Atlas
    printf '#!/bin/sh\n# atlas-program release=6.6.6 platform=linux-amd64 protocol=8 oldest=5 \n[ $1 = version ] && exit 0\n%s\n' "$1" >fake
}

# ---- by hand, from a version that cannot upgrade by itself

cli=$old
"$old" cert create ca >/dev/null
"$old" cert create ca2 >/dev/null
for m in m1 m2 m3; do "$old" cert issue ca master $m $m; done
for w in w1 w2; do "$old" cert issue ca worker $w $w; done
"$old" cert issue ca supervisor services services
"$old" cert issue ca admin alice alice
for p in m1 m2 m3 w1 w2 services; do cp "$old" $p/atlas; done
docker rm -f $(docker ps -aq --filter "$label") >/dev/null 2>&1

start m1; sleep 3
for m in m2 m3; do start $m; atlas masters add $m 127.0.0.1:1780${m#m}; done
for p in w1 w2 services; do start $p; done
check "three old masters" within 15 "^m3 .* up +yes" atlas masters
check "and two old workers" within 15 "w2 +up" atlas nodes
cat >services.json <<END2
{ "services": { "web": { "image": "$image", "count": 2, "memory": "16m",
    "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"] } } }
END2
check "run a service" atlas deploy services.json
check "and a task" runs before
containers >before

first=$(leader)
others=$(for m in m1 m2 m3; do [ $m = $first ] || echo $m; done)
set -- $others
by_hand $1 "$new"
check "a new master takes part with old ones" within 10 "^$1 .* up +yes" atlas masters
check "which still run tasks" runs mixed1
by_hand w1 "$new"
check "a new worker works for an old master" within 15 "w1 +up" atlas nodes
by_hand $2 "$new"
check "another new master" within 10 "^$2 .* up +yes" atlas masters
check "they keep to the old language" [ -z "$(grep -l 'all masters have been upgraded' m?/log)" ]
stop $first
check "a new master leads" within 15 "^($1|$2) .* leader" atlas masters
start $first
check "an old master follows it" within 10 "^$first .* up +yes" atlas masters
check "an old worker works for it" within 20 "w2 +up" atlas nodes
check "and tasks run" runs mixed2
cli=$new
check "for a new command too" runs mixed3
sleep 2
check "still in the old language" [ -z "$(grep -l 'all masters have been upgraded' m?/log)" ]
containers >before
by_hand $first "$new"
check "once all are new they switch" within 10 "all masters have been upgraded" cat m1/log m2/log m3/log
check "the old worker and supervisor have to be replaced by hand" within 10 "w2 .*by hand" atlas upgrade
by_hand w2 "$new"; by_hand services "$new"
check "all are new" within 20 "services .* 0.* up to date" atlas upgrade
check "no container has noticed" unharmed
for m in m1 m2 m3; do check "$m has everything" [ -z "$(grep -E 'unknown|not valid' $m/log)" ]; done

# An old master has missed it.
mkdir m4; cp m3/*.pem m4; cp m3/atlas.journal m4/
cp "$old" m4/atlas
(cd m4 && timeout 5 ./atlas master --name m3 --listen 127.0.0.1:17809 --cluster $cluster --tls . 2>log)
check "an old master cannot return" grep -Eq "unknown journal record|refused us" m4/log

# ---- atlas upgrade

vnew=$("$new" version | sed 's/Atlas \(.*\),.*/\1/') vnext=$("$next" version | sed 's/Atlas \(.*\),.*/\1/')
check "all servers can be looked at" all_have $vnew
check "something else is not sent" within 1 "is not an Atlas program" atlas upgrade services.json
check "a program needs a signature" within 1 "There is no nothing/ca-key.pem" atlas upgrade "$next" --ca nothing
check "from the right key" within 2 "not signed by this cluster" atlas upgrade "$next" --ca ca2
check "which changes nothing" all_have $vnew

check "an upgrade" atlas upgrade "$next"
cat check.log
check "of everything" within 20 "all six" all_have $vnext
check "no container has noticed" unharmed
check "tasks run" runs after
atlas stop cli/after >/dev/null; sleep 3
check "the service runs" within 20 "web +2 of 2" atlas status
check "once more is no trouble" within 1 "runs Atlas $vnext" atlas upgrade "$next"
check "it stops the normal way" sh -c "kill $pid_w1; sleep 2; ! kill -0 $pid_w1 2>/dev/null"
start w1
check "and starts as the new program" within 20 "w1 .* $vnext .*up to date" atlas upgrade
containers >before

# ---- programs that do not work

fake 'exit 1'
check "a program that does not start stops the upgrade" within 1 "has stopped. .*did not work" atlas upgrade fake
cat check.log
check "and is replaced by the old one" within 20 "all six" all_have $vnext "not upgraded"
check "which still knows how new it is" [ "$(ls */atlas.upgrade | wc -l)" = 6 -a -f "$(echo */atlas.refused)" ]
check "and works" runs fake1
fake 'sleep 1000'
check "so does one that does nothing" within 1 "has stopped. .*did not work" atlas upgrade fake
check "which is replaced too" within 20 "all six" all_have $vnext "not upgraded"
check "by one that works" runs fake2
atlas stop cli/fake1 >/dev/null; atlas stop cli/fake2 >/dev/null; sleep 3
check "no container has noticed" unharmed

# ---- a server that is away

stop w2
atlas upgrade "$new" >away.log
check "a server that is away is left out" grep -Eq "w2 .*not connected" away.log
cat away.log
start w2
check "and upgraded when it returns" within 40 "w2 .* $vnew .*up to date" atlas upgrade
check "so that all are the same again" within 20 "all six" all_have $vnew
check "no container has noticed" unharmed

# ---- other changes of leader

first=$(leader)
stop $first
check "the leader can go" within 15 "^m. .* leader" atlas masters
start $first
check "and return" within 15 "^$first .* up +yes" atlas masters
check "and everything is still the same" within 20 "all six" all_have $vnew
check "no container has noticed" unharmed

for p in w1 w2 services m1 m2 m3; do stop $p; done
grep -hE 'ERROR|runtime error|Sanitizer' */log && failures=$((failures + 1))
if [ $failures -gt 0 ]; then echo "$failures failed"; tail -n 25 */log; exit 1; fi
echo "all passed"
