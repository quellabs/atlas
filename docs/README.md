# Atlas: design

Atlas runs Docker containers on a group of machines. You tell it what should
run; it decides where, starts it, and keeps it running when containers or
machines fail.

These documents describe how it works and why it was built that way. What each
function does is in the code, above the function.

| Document | What is in it |
|---|---|
| [guide.md](guide.md) | Using Atlas: installing a cluster, running services, and looking after it |
| [architecture.md](architecture.md) | The parts, what each one is responsible for, and the main ideas |
| [network.md](network.md) | How programs talk: connections, sessions and messages |
| [security.md](security.md) | Certificates, and who may do what |
| [state.md](state.md) | What the cluster knows, how it changes, and how claims are decided |
| [raft.md](raft.md) | Several masters: how they agree, and how one takes over from another |
| [worker.md](worker.md) | How containers are run, and what happens when a worker or Docker fails |
| [services.md](services.md) | How services are kept running and updated |
| [managers.md](managers.md) | How to write a manager of your own, in any language |
| [lookup.md](lookup.md) | How a program in a container finds where another service runs |
| [web.md](web.md) | The masters' web page for admins: the cluster, services and tasks, and how changes to services go with `services.json` |
| [upgrade.md](upgrade.md) | How Atlas itself is upgraded |

## A cluster in five minutes

On one machine, without certificates:

```
atlas dev                # leave this running
atlas execute --docker-image=ubuntu:latest --command="sleep 3600"   # in another terminal
atlas tasks
```

Without certificates Atlas refuses to talk to other machines. See
[security.md](security.md) for making them, and [raft.md](raft.md#operating) for
running more than one master.
