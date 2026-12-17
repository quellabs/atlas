#!/bin/sh
# Tests setting up servers with --create-config and the .service files, in a
# container that runs systemd.
# Usage: tools/test-setup.sh VOLUME PATH   (a Docker volume, and where in it
# a Linux build of atlas is, for Debian trixie)
set -u
export MSYS_NO_PATHCONV=1
box=atlas-setup-test
failures=0

docker build -q -t $box - >/dev/null <<'END'
FROM debian:trixie
RUN apt-get update -qq && apt-get install -qqy systemd >/dev/null
CMD ["/lib/systemd/systemd"]
END
docker rm -f $box >/dev/null 2>&1
docker run -d --name $box --privileged --cgroupns=private --tmpfs /run --tmpfs /run/lock \
    -v "$1:/b:ro" -v /var/run/docker.sock:/docker.sock $box >/dev/null
in_box() { docker exec -w /root $box "$@" 2>&1; }
check() { # description, pattern, command...
    what=$1; pattern=$2; shift 2
    out=$("$@")
    if echo "$out" | grep -Eq -- "$pattern"; then echo "ok    $what"
    else echo "FAIL  $what"; echo "$out" | sed 's/^/      /'; failures=$((failures + 1)); fi
}
start() { in_box systemctl enable --now /etc/atlas/$1/atlas-$1.service; sleep 3; in_box systemctl is-active atlas-$1; }
sleep 5

in_box sh -c "cp /b/$2 /usr/local/bin/atlas; mkdir /etc/atlas"
check "a cluster is made" "Made ca-setup" in_box atlas init setup
check "it is said where it will be" "is now the current cluster" in_box atlas cluster setup --master 127.0.0.1:7400
check "an admin is made" "It is yours" in_box atlas admin --create alice
check "a folder for a master" "Made the folder m1" in_box atlas master --create-config m1 --new-cluster
check "its key is private" "^600" in_box stat -c '%a' m1/key.pem
check "systemd accepts its file" "^fine" in_box sh -c 'cp -r m1 /etc/atlas/master; systemd-analyze verify /etc/atlas/master/atlas-master.service && echo fine'

check "the first master starts the cluster" "^active" start master
check "one can reach it" "^m1 .* leader" in_box atlas masters
check "the master keeps which cluster it is of" '"instance"' in_box cat /etc/atlas/master/cluster.json

in_box sh -c 'atlas worker --create-config node-1; sed "s/{/{ \"docker\": \"\/docker.sock\",/" -i node-1/config.json; sed -i "s/\"volumes\": {.*}/\"volumes\": {}/" node-1/config.json; cp -r node-1 /etc/atlas/worker'
in_box sh -c 'atlas supervisor --create-config services; cp -r services /etc/atlas/supervisor'
check "a worker knows the masters" "127.0.0.1:7400" in_box cat node-1/config.json
check "and starts" "^active" start worker
check "so does a supervisor" "^active" start supervisor
check "the node is there" "node-1 +up" in_box atlas nodes
check "so is the supervisor" "nothing has been deployed" in_box atlas status
check "a part that died comes back" "^active" in_box sh -c 'systemctl kill -s KILL atlas-worker; sleep 4; systemctl is-active atlas-worker'

in_box sh -c 'sed -i "s/\"volumes\"/\"cpu\": 1, \"volumes\"/" /etc/atlas/worker/config.json; systemctl restart atlas-worker; sleep 3'
check "settings can be changed" "/ 1.00" in_box atlas nodes

docker restart $box >/dev/null
sleep 10
check "all is back after a restart of the machine" "node-1 +up" in_box atlas nodes

check "a part can be stopped for good" "inactive" in_box sh -c 'systemctl disable --now atlas-supervisor; systemctl is-active atlas-supervisor'
in_box sh -c 'rm /etc/atlas/master/atlas.journal; systemctl restart atlas-master'
check "a master without its journal does not start a new cluster" "it has lost its journal" in_box sh -c 'sleep 2; journalctl -u atlas-master -n 5 --no-pager'

docker rm -f $box >/dev/null
[ $failures = 0 ] && echo "all passed"
exit $failures
