#!/bin/sh
# Tests setting up servers with --create-config and the .service files, in a
# container that runs systemd; and a second cluster on the same machine, set up
# by hand as docs/setup.md says.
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

in_box sh -c 'atlas worker --create-config node-1; sed -i -e "s|// \"cpu\": 2,|\"cpu\": 2,|" -e "s|// \"memory\": \"4g\",|\"memory\": \"1g\",|" -e "s|// \"docker\": \"/var/run/docker.sock\",|\"docker\": \"/docker.sock\",|" node-1/config.json; cp -r node-1 /etc/atlas/worker'
in_box sh -c 'atlas supervisor --create-config services; cp -r services /etc/atlas/supervisor'
check "a worker knows the masters" "127.0.0.1:7400" in_box cat node-1/config.json
check "and what it offers" '"memory": "1g"' in_box cat node-1/config.json
check "and starts" "^active" start worker
check "so does a supervisor" "^active" start supervisor
check "the node is there" "node-1 +up" in_box atlas nodes
check "with what it was made with" "node-1 +up .* / 2.00 +[0-9]+ / 1024 " in_box atlas nodes
check "so is the supervisor" "nothing has been deployed" in_box atlas status
check "a part that died comes back" "^active" in_box sh -c 'systemctl kill -s KILL atlas-worker; sleep 4; systemctl is-active atlas-worker'

in_box sh -c 'sed -i "s/\"cpu\": 2,/\"cpu\": 1,/" /etc/atlas/worker/config.json; systemctl restart atlas-worker; sleep 3'
check "settings can be changed" "/ 1.00" in_box atlas nodes

# A second cluster on the same machine, by hand: its folders and units under
# other names, its own copy of the program, its master on other ports, and the
# machine's CPU and memory split between the two workers. Its worker has the
# same name as the first one's: names only matter within a cluster. Its admin
# has a home of their own, so that each cluster stays current for its commands.
in_box sh -c 'mkdir -p staging /usr/local/lib/atlas-staging; cp /usr/local/bin/atlas /usr/local/lib/atlas-staging/'
in_staging() { docker exec -e HOME=/root/staging -w /root/staging $box "$@" 2>&1; }
check "another cluster is made" "Made ca-staging" in_staging atlas init staging
check "its first master is elsewhere" "is now the current cluster" in_staging atlas cluster staging --master 127.0.0.1:7410
check "and an admin for it" "It is yours" in_staging atlas admin --create alice
check "a folder for its master" "Made the folder m1" in_staging atlas master --create-config m1 --new-cluster
check "which listens at the port it was told" '"listen": "0.0.0.0:7410"' in_staging cat m1/config.json
in_staging sed -i 's|// "api": "0.0.0.0:7401",|"api": "127.0.0.1:7411",|' m1/config.json
check "and for managers at another one" '^  "api": "127.0.0.1:7411"' in_staging cat m1/config.json
in_staging sh -c 'atlas worker --create-config node-1; sed -i -e "s|// \"cpu\": 2,|\"cpu\": 1,|" -e "s|// \"memory\": \"4g\",|\"memory\": \"512m\",|" -e "s|// \"docker\": \"/var/run/docker.sock\",|\"docker\": \"/docker.sock\",|" node-1/config.json' >/dev/null
for part in master worker; do # what docs/setup.md says to do by hand
    folder=$([ $part = master ] && echo m1 || echo node-1)
    in_staging sh -c "cp -r $folder /etc/atlas/staging-$part && cd /etc/atlas/staging-$part && mv atlas-$part.service atlas-staging-$part.service && sed -i 's|/usr/local/bin/atlas $part /etc/atlas/$part|/usr/local/lib/atlas-staging/atlas $part /etc/atlas/staging-$part|' atlas-staging-$part.service"
done
start_staging() { in_box systemctl enable --now /etc/atlas/staging-$1/atlas-staging-$1.service; sleep 3; in_box systemctl is-active atlas-staging-$1; }
check "its unit runs its own program" "^ExecStart=/usr/local/lib/atlas-staging/atlas worker /etc/atlas/staging-worker$" in_box cat /etc/atlas/staging-worker/atlas-staging-worker.service
check "its master starts next to the other one" "^active" start_staging master
check "so does its worker" "^active" start_staging worker
check "its node is there, with its part of the machine" "node-1 +up .* / 1.00 +[0-9]+ / 512 " in_staging atlas nodes
check "the first cluster's node still is" "node-1 +up .* / 1.00 +[0-9]+ / 1024 " in_box atlas nodes

# Each cluster's containers carry its name, so the same task in both does not clash.
in_box atlas execute --docker-image=busybox:latest --command=true >/dev/null
in_staging atlas execute --docker-image=busybox:latest --command=true >/dev/null
check "a container has its cluster in its name" "^atlas-setup-cli-T-" docker ps -a --filter label=atlas.cluster=setup --format '{{.Names}}'
check "so has the other cluster's" "^atlas-staging-cli-T-" docker ps -a --filter label=atlas.cluster=staging --format '{{.Names}}'

docker restart $box >/dev/null
sleep 10
check "all is back after a restart of the machine" "node-1 +up" in_box atlas nodes
check "of both clusters" "node-1 +up" in_staging atlas nodes

check "a part can be stopped for good" "inactive" in_box sh -c 'systemctl disable --now atlas-supervisor; systemctl is-active atlas-supervisor'
in_box sh -c 'rm /etc/atlas/master/atlas.journal; systemctl restart atlas-master'
check "a master without its journal does not start a new cluster" "it has lost its journal" in_box sh -c 'sleep 2; journalctl -u atlas-master -n 5 --no-pager'

docker rm -f $box >/dev/null
for c in setup staging; do docker rm -f $(docker ps -aq --filter label=atlas.cluster=$c) >/dev/null 2>&1; done
[ $failures = 0 ] && echo "all passed"
exit $failures
