# Services

`atlas-services` is a scheduler. It reads a JSON file that says what should run, and keeps it
that way.

```jsonc
{
  "services": {
    "web": {
      "image":  "nginx:1.29",
      "count":  3,               // how many copies; default 1
      "cpu":    0.5,             // default 0.1
      "memory": "256m",          // default "64m"
      "args":   ["nginx", "-g", "daemon off;"],
      "env":    { "NAME": "value" },
      "ports":  ["8080:80", "53:53/udp"]
    }
  }
}
```

It looks at the file every second. A file with a mistake in it, also a name it does not know,
changes nothing: it is reported, and the services stay as they were.

## How it works

It compares what should run with what does run, takes one step towards it, and looks again. It
remembers nothing that matters: if it crashes or restarts, it looks at the cluster and carries
on. What it started keeps running.

A task is called `SERVICE.HASH.COPY`. The hash is of the service's description, which is how a
copy that is out of date is recognized.

It makes one claim at a time, so that each one can see what the one before it took.

## Where copies go

To the node with the fewest copies of that service, and of those the one with the most free
memory. Two copies that need the same port cannot share a node. A node that turned out to have
no room is left alone for 10 seconds.

## Updates

Copies are replaced one at a time: stop one, start another, wait until it has run for 5 seconds,
and go on to the next. If any copy is not well, nothing more is stopped. So a bad version costs
one copy, and the others keep working.

It does mean that there is one copy fewer during an update. A service with a single copy is
briefly away.

## Copies that keep failing

The next attempt waits 1 second, then 2, 4, and so on up to a minute. A copy that lasts 5
seconds resets this. A copy that is lost with its node does not count: that is not the service's
fault.

Whether a copy *works*, rather than merely runs, is not checked yet.
