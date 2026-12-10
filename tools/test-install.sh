#!/bin/sh
# Tests atlas install, in a container that runs systemd.
# Usage: tools/test-install.sh VOLUME PATH   (a Docker volume, and where in it
# a Linux build of atlas is, for Debian trixie)
set -u
export MSYS_NO_PATHCONV=1
box=atlas-install-test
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
sleep 5

in_box sh -c "cp /b/$2 atlas"
in_box sh -c './atlas cert create ca
for c in "master m1" "agent node-1" "scheduler services" "admin alice"; do set -- $c; ./atlas cert issue ca $1 $2 $2; done
echo "{ \"name\": \"m1\", \"tls\": \"m1\", \"listen\": \"127.0.0.1:7400\" }" >m1.json
echo "{ \"name\": \"node-1\", \"tls\": \"node-1\", \"masters\": [\"127.0.0.1:7400\"], \"docker\": \"/docker.sock\" }" >node-1.json
echo "{ \"tls\": \"services\", \"masters\": [\"127.0.0.1:7400\"], \"standby\": true }" >services.json
echo "{ \"nmae\": 1 }" >bad.json
echo "{ \"tls\": \"nothing\" }" >bad-tls.json'

check "it needs to know what" "needs to know what" in_box ./atlas install
check "which must exist" "not master, agent" in_box ./atlas install agnet x.json
check "and its settings" "the first time" in_box ./atlas install master
check "without mistakes" "no setting .nmae" in_box ./atlas install master bad.json
check "also in the certificates" "nothing" in_box ./atlas install master bad-tls.json
check "a mistake changes nothing" "No such file" in_box ls /etc/atlas
check "not everyone may do it" "you may not do this" docker exec -u nobody $box sh -c '/usr/bin/env -C / /b/'"$2"' install agent /etc/hostname 2>&1'

check "a new master waits, and says what to do" "atlas masters add m1 127.0.0.1:7400" in_box ./atlas install master m1.json
check "the first one starts a cluster" "atlas master runs" in_box atlas install master --init
check "an agent" "atlas agent runs" in_box ./atlas install agent node-1.json
check "a scheduler" "atlas scheduler runs" in_box ./atlas install scheduler services.json
check "one can connect" "^connected" in_box atlas connect 127.0.0.1:7400 --tls alice
check "the node is there" "node-1 +up" in_box atlas nodes
check "so is the scheduler" "nothing has been deployed" in_box atlas status

check "the option is gone" "No such file" in_box ls /run/atlas-master.env
check "keys are private" "^600" in_box stat -c '%a' /etc/atlas/agent/tls/key.pem
check "the program is not" "^755" in_box stat -c '%a' /usr/local/bin/atlas
check "a lost part comes back" "active" in_box sh -c 'systemctl kill -s KILL atlas-agent; sleep 4; systemctl is-active atlas-agent'

in_box sh -c 'rm -r m1 m1.json node-1 node-1.json services services.json'
check "it can be upgraded without its files" "atlas master runs" in_box atlas install master
check "which says nothing about adding it" "^no" in_box sh -c 'atlas install master | grep -q "masters add" || echo no'
check "and settings can be changed in place" "atlas agent runs" in_box sh -c 'sed -i "s/node-1.,/node-1\", \"cpu\": 1,/" /etc/atlas/agent/config.json; atlas install agent'
sleep 3
check "which counts" "/ 1.00" in_box atlas nodes

docker restart $box >/dev/null
sleep 10
check "all is back after a restart of the machine" "node-1 +up" in_box atlas nodes
check "as the same cluster" "node-1 +up" in_box sh -c 'systemctl stop atlas-agent; systemctl start atlas-agent; sleep 3; atlas nodes'

check "a part can be removed" "has stopped" in_box atlas uninstall scheduler
check "then it is gone" "could not be found|inactive" in_box systemctl status atlas-scheduler
check "once" "is not installed" in_box atlas uninstall scheduler

in_box sh -c 'rm /var/lib/atlas/atlas.journal; systemctl restart atlas-master; sleep 1'
check "a master without its journal does not start a new cluster" "waiting to be added" in_box sh -c 'sleep 2; journalctl -u atlas-master -n 5 --no-pager'

docker rm -f $box >/dev/null
[ $failures = 0 ] && echo "all passed"
exit $failures
