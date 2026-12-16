# Looking up a service

A program in a container can ask the masters where another service runs: the addresses and ports
of its copies that can be reached now.

```jsonc
"db":  { "image": "postgres:17", "ports": ["5432:5432"] },
"web": { "image": "my-app", "mounts": ["atlas.lookup:/run/atlas:ro"],
         "env": { "ATLAS_MASTER": "10.0.0.1:7401" } }
```

The mount gives `web` the certificate for lookups, in `/run/atlas`. `ATLAS_MASTER` is the
program's **bootstrap address**: one master's API address, where it asks for the
[list of masters](#the-masters) when it starts. After that it uses the list, not this address. Any
name for it will do, as it is for the program. Then:

```
GET https://10.0.0.1:7401/api/v1/lookup/db

{"copies": [{"address": "10.0.0.5", "ports": ["5432:5432"]}]}
```

## What the answer has

The copies that run, are healthy if they have a [health check](services.md#health-checks), have
not been asked to stop, and are on a node that is connected and has an
[address](worker.md#its-address). Of each, the node's address and the ports that others can
reach, as `HOST:CONTAINER`, with `/udp` for UDP. Ports with `/local` are left out, as only their own
machine can reach them, and so is a copy that has no other.

| Answer | |
|---|---|
| `200` | The copies. The list is empty while none can be reached, for instance during a restart |
| `404` `not_found` | No manager runs anything of that name |
| `409` `ambiguous` | More than one manager does, such as two supervisors that both have a `db`. The message names them: ask `/api/v1/lookup/db?manager=staging` |
| `503` `no_leader` | This master is cut off from the others, so it may not have seen what changed: ask another one. `stopping`: it is stopping |
| `410` `removed` | This master was removed from the cluster: ask another one |
| `403` `denied` | The certificate is not the one for lookups, or it has been blocked |

A name is a service of a supervisor, or a group of tasks of any [manager](managers.md): the
masters do not know the difference. Tasks of `atlas execute` have no group, and no name.

Any master answers, from its own copy of the state: there is no redirect to the leader.

## The masters

```
GET https://10.0.0.1:7401/api/v1/masters

{"masters": ["10.0.0.1:7401", "10.0.0.2:7401", "10.0.0.3:7401"]}
```

This list is how a program finds the masters. The masters keep it through Raft, so every one of
them has the current one, also one that is cut off. Keeping a copy of it is the program's own
work:

1. When it starts, it asks its bootstrap address for the list, and keeps it.
2. From then on it may ask any master in the list, for lookups and for the list.
3. Now and then it fetches the list again, from a master that answers, so that it learns which
   masters were added, removed or moved.
4. When a master answers `503` or `410`, or cannot be reached, it tries the others in its list.

The bootstrap address is only used to get the first list. While that master does not answer, for
instance while it restarts, the program tries again until it does.

A program that starts has no list yet, so it depends on its bootstrap address. If that master has
been retired for good, new copies of the services that use it, started when a copy crashes or
moves, cannot reach any master. So before retiring a master for good, change `ATLAS_MASTER` in the
services that still use it, such as to `"ATLAS_MASTER": "10.0.0.2:7401"`, and deploy them. Copies
that run already have the list, and keep working.

## Connecting

Every master's certificate has the name `atlas-master`, not its address, so that a master can
move without a new one ([security.md](security.md)). A program connects to the address, with the
certificate and key in `/run/atlas`, and checks the master's certificate against
`/run/atlas/ca.pem` and the name `atlas-master`:

```
curl --cacert /run/atlas/ca.pem --cert /run/atlas/cert.pem --key /run/atlas/key.pem \
     --connect-to atlas-master:7401:10.0.0.1:7401 https://atlas-master:7401/api/v1/lookup/db
```

- **Go:** `tls.Config{ServerName: "atlas-master", RootCAs: ..., Certificates: ...}`.
- **Python:** `ssl.create_default_context(cafile="/run/atlas/ca.pem")`, `load_cert_chain` with the
  certificate and key, and `server_hostname="atlas-master"` when wrapping the socket.

Look a service up when the program starts, and again when a connection to it fails, not for
every request. Keep the
last answer: while no master can answer, it is the best there is.

## What it takes

- **Masters that containers can reach.** A master's API listens on `127.0.0.1:7401` unless it is
  started with [`--api`](setup.md#a-masters-api-address) on an address of the network. Inside a
  container, `127.0.0.1` is the container itself.
- **A firewall that lets them through.** Containers reach a master from their node, through
  Docker. Firewalls such as ufw and firewalld often block that: allow the nodes, or Docker's
  networks, to reach the masters' API port.
- **Workers made with `atlas worker --create-config`.** It puts the certificate for lookups in
  the folder `lookup` of the worker's folder, and the worker offers that folder as the volume
  `atlas.lookup`. A worker without one offers no such volume.

`atlas dev` is not covered: it has no certificates, and its masters only take connections from
their own machine.

## The certificate

It has the role `lookup` and the ID `lookup`, in every worker's folder. It can do nothing but these
two lookups. Every container that mounts `atlas.lookup` has its key, so anyone who can read such a
container's files can find out where services run.

`atlas cert block lookup` cuts all of them off at once. Give the workers new ones then, with a
new folder from `atlas worker --create-config`, as for any [blocked certificate](security.md#blocking-certificates).
