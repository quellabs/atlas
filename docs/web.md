# The web page

Every supervisor has a web page. On it you see the services and the machines, change how many copies
a service has, change its settings, restart it, read its output, add a service or remove one. A
click on the number of containers of a machine lists them: the copies of services, and others, such
as those of another manager.

## Opening it

Once, on your own computer:

```
atlas password
```

Then open `https://SERVER:7480` in a browser, where `SERVER` is the server that the supervisor runs
on. With `atlas dev` it is `http://127.0.0.1:7480`.

The browser warns that it does not know the certificate. That is right: the supervisor has made it
itself. Let it go on; it asks once on each device.

With two supervisors it does not matter which one you open. The spare sends you to the one that is
working.

## The password

**There is no use without one**, also on your own machine. Until it is set, the page only says how
to set it; whoever opens it first does not get to choose.

`atlas password` scrambles the password on your computer (PBKDF2, with HMAC-SHA-256, 200,000 times),
and only the result goes to the masters. They keep it in their journal and give it to the
supervisor whose page it is. Nobody can read the password back from that, but a short one can be found by trying
many, so it has to be at least ten characters.

Each supervisor has its own. `atlas password` is about the one called `services`, which is the usual
name; for another one it is `atlas password NAME`. It is that supervisor's
[secret](state.md#documents), so no other supervisor gets it.

Run the command again to change it. That logs everyone out. After a few wrong guesses one has to
wait, longer and longer, up to a minute. You also have to log in again after the supervisor has
restarted, or after a week away.

Whoever knows the password can run containers on your machines, and so can do about as much as
someone with an admin certificate.

## Who can reach it

With certificates: everyone who can reach the server, at port 7480. Without certificates: only that
machine itself. In the supervisor's `config.json`:

| Setting | |
|---|---|
| `"web": false` | No page |
| `"web": "10.0.0.5:7480"` | Only at that address of this server, or another port |

To let only some people reach it, block port 7480 in the firewall for the others.

## The page and services.json

A change on the page changes what was deployed, just as `atlas deploy` would. Your own file then is
out of date. So if you deploy that, Atlas stops and shows what would be undone:

```
Someone has changed the services on the web page. This file would undo that:
  web: "count" is 5 now, and 2 in the file
Nothing has been deployed. To get the services as they are now: atlas services > FILE
To deploy this file all the same: atlas deploy --replace FILE
```

The page has a link to download the file too. Its first line says when it was changed on the page.
Leave that line in: by it, Atlas sees that your file was made from the latest one. Comments that
you wrote in the file are lost once something is changed on the page.

If two people change something at the same moment, the second is told to look again.

## How it works

The page is a part of the supervisor (`src/web`), not of the masters: those know nothing of
services. Another manager can have a page of its own, or none.

The supervisor has no more rights for it than any manager has: it can replace *its own* document,
read the output of *its own* tasks, and gets the scrambled password of its own page. A change goes to the masters,
and the page says that it was saved once it comes back from there.

Other websites that are open in the same browser cannot use it: a request that changes something
must have a header that only the page itself can send, must come from its own address, and the
cookie is not sent along from elsewhere. Everything from the cluster is shown as text, never as HTML.

The server is small: one thread, at most 64 connections, requests of at most half a megabyte.

## Choices

**In the supervisor, not in a separate program.** It would be cleaner to have a program for the
page, but that is one more thing to start, upgrade and give a certificate to.

**Open to the network, with a password.** Only on the server itself, with an SSH tunnel, would be
safer, but hard to use.

**It makes its own certificate.** One that browsers know needs a domain name and an internet
connection.

## What it does not do

- **Choose a machine.** As everywhere, Atlas does that.
- **Different rights for different people.** There is one password.
- **Graphs, or history.**
- **Upgrading Atlas, adding machines or masters.** That takes keys that are better kept away from a
  server.
