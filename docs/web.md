# The web page

The masters serve one page, for the people who run the cluster, each with an account. It shows
the cluster as what Atlas makes of it, one large computer, and everything that runs on it:
services and other tasks alike. Anyone who has logged in can change services there, read the logs
of any task and stop it.

It has four parts, from the big picture to who decides:

- **Overall machine**: the CPUs and memory of all workers together, how much of that is used and
  how much is free, and how many tasks run on how many nodes. Only nodes that are up count, as only
  they can run tasks. Masters run no tasks and are not nodes, so their machines add nothing,
  unless a worker runs there too. Volumes and ports are not pooled: a task uses those of its node.
- **Nodes**: the machines with a worker, which make up the overall machine: whether each is up,
  down or lost, its CPUs and memory and how much is used, its volumes, its attributes and the ports in use. A click
  on its number of tasks lists them.
- **Tasks**: every service, also one without copies, with its copies under it; and every task that
  is not a copy of a service. [Below](#services) is where services come from.

  A service shows its manager and image, how many copies it should have and how many run, what
  its copies claim together, and how it is doing. It can be **changed** (image, copies, CPUs,
  memory, ports, volumes, environment, command, health check), **restarted** and **removed**, and
  **Add service** adds one.

  Every task, a copy or not, is done the same with, whoever it belongs to: a row with its ID, node
  and state; a click on its ID shows all that the masters know of it (manager, group, image, node,
  state, health, exit code, last message, what it claimed, its ports); **Logs** shows the last 500
  lines that its container has written, as `atlas logs` does; **Stop** does what `atlas stop`
  does. What happens after a stop is up to its manager: the supervisor starts another copy of a
  service; another manager may start another task, or not.

  Above the list, services and tasks can be looked for by name, ID, manager, image or node; the
  list can show only the tasks that are starting, running, stopping or have ended; and it can be
  sorted by name, manager, node, state, CPU or memory. Ended tasks are those that the masters
  still have.
- **Managers**: every manager that the cluster knows, also without tasks; whether it is connected
  to the leader, away or removed ([what that means](managers.md#whether-a-manager-is-connected));
  and how many tasks it runs and how much CPU and memory they use. What people started by hand is
  a row of its own, `cli`.

## Opening it

Every master serves the page at its own address, its `web` setting: `127.0.0.1:7402` unless set.
To reach it from other machines, set it to an address they can reach, such as `"0.0.0.0:7402"`,
and open `https://10.0.0.2:7402`. With `atlas dev` it is `http://127.0.0.1:7402`, without a login.

With certificates you log in with an account: a name and a password, one per person. Admins manage
accounts with `atlas`, which uses the admin certificate:

```
atlas account add alice       # asks for the password; at least 10 characters
atlas accounts                # the names
atlas account remove alice    # also ends its sessions
```

`atlas account add` with a name that has an account sets a new password, which ends the sessions
that logged in with the old one. `atlas` scrambles the password before it sends it, so no master
ever has it. If two admins change the accounts at the same moment, the second is refused and is
told to try again, rather than undo the first. Accounts are kept in the
cluster's state, so every master knows them. Every account may do everything on the page. The
admin certificate does not open the page, and an account does not work with `atlas`.

A session lasts 12 hours, in a cookie that only the page can read, and only on the master where you
logged in. A master forgets its sessions when it stops.

Each master makes its own certificate for the page, `page-cert.pem` in its folder, for its names
and addresses: `localhost`, `127.0.0.1`, `::1`, its host name and the address in `web`, or every
address of the machine if `web` listens on all of them. It makes a new one when one of those is
missing or the certificate ends within 30 days, and logs that. Browsers warn about it, as it is
signed by nobody they know. To stop the warning, trust `page-cert.pem` in the browser or the
computer; that is optional, and a new certificate has to be trusted again.

## Services

The masters know nothing of services: what should run is a manager's business, and they treat
every manager the same ([architecture](../CLAUDE.md#architecture)). The page gets services from
two things that any manager can have, and that the masters keep without looking inside:

- Its **document** ([state](state.md#documents)): for the supervisor, the description of its
  services, as `atlas deploy` stores it. That is what *should* run. The masters keep it in their
  journal, so the page shows it also while the supervisor is away.
- Its **status** ([managers](managers.md#status)): what the manager says of itself. The supervisor
  says which description it uses, why it refused the latest one if it did, and how each service
  is doing. The leader keeps only the last one, in memory, while the manager is connected.

The page shows a manager's services if its document has the shape of a description,
`{"services": {...}}`, or its status the format `atlas.services/1`; it does not go by its name.
Another manager can publish the same, and gets the same on the page.

### Changing a service

A change on the page is a change of the document: the page reads it, changes that one service,
and stores the whole description again, as `atlas deploy` would. The supervisor reads it as it
reads any new description, and does the rest. A restart is a change too: the page sets
`"restarted"` in that service to the time, which gives its copies another hash, so that they are
replaced one at a time, as with any other change ([services](services.md)). Settings that the
page does not show, such as `constraints`, stay as they are.

The page says what has happened with it:

- **Waiting for services to take up the latest change**, until the supervisor's status says that it
  uses it.
- **services refused the latest change**, and why, if the description is not valid; the copies run
  on as before. The page does not check a description itself: the supervisor decides.
- **services is away**: the change is stored, and is taken up when the supervisor is back. Its
  tasks keep running in the meantime. Nothing is shown as done that has not been.

A change is stored only over the document that the page has seen. If someone else has changed it in
the meantime, with the page or with `atlas deploy`, the change is refused, and the page asks to
look again: nobody's change is lost.

A supervisor that reads its services from a file (`"services"` in its `config.json`) says so in its status, and
then they can only be changed in that file.

### The page and services.json

A change on the page changes what was deployed, just as `atlas deploy` would. Your own file then is
out of date. So if you deploy that, Atlas stops and shows what would be undone:

```
Someone has changed the services on the web page. This file would undo that:
  web: "count" is 5 now, and 2 in the file
Nothing has been deployed. To get the services as they are now: atlas services > FILE
To deploy this file all the same: atlas deploy --replace FILE
```

If the file also leaves out a service, for instance one that was added on the page, deploying it
removes that service, and that takes `--prune` as well: the last line then says
`atlas deploy --replace --prune FILE` ([services](services.md#deploying)).

The first line of what the page stores says when it was changed on the page. Leave that line in:
by it, Atlas sees that your file was made from the latest one. Comments that you wrote in the file
are lost once something is changed on the page.

## Any master will do

You open one master, and stay there. Only the leader knows everything, such as which managers are
connected to it and what they have published, and only it can store a document, stop a task or
ask a node for a task's logs. So a master that does not lead passes what the page asks on to the
leader, and answers with what the leader answered:

1. The browser sends its session cookie to the master where it logged in. That master checks it.
2. It connects to the leader's manager API, with its own master certificate, and sends the
   request, with the account in the header `Atlas-Account`.
3. The leader lets that header count only from a master that belongs to the cluster now: not
   from a removed one, not from a manager, an admin or a worker. Then it checks that the account
   is there, which is the one check that counts once an account is removed.
4. It answers as it would have answered the browser, and the first master hands that on.

If leadership has just moved, the old leader names the new one, and the request goes there. If the
leader cannot be reached, the master tries the one that leads by then; while none does, the page
says so and asks again a moment later. Stopping a task twice changes nothing, and a document is
stored only over the one it was made from, so trying again is safe. A request that has been passed
on once is not passed on again.

Only the page's requests are passed on:

| Request | |
|---|---|
| `GET /admin/state` | The cluster, with each manager's document hash and its status |
| `GET /admin/document?manager=ID` | A manager's document, and its hash |
| `POST /admin/document` | `{"manager", "base", "text"}`: store a document, only if the one there has the hash `base`; 409 if not |
| `GET /admin/logs?task=OWNER/ID` | The last lines of a task's container |
| `POST /admin/stop` | `{"owner", "id"}`: stop a task |

Logging in and out (`POST /admin/login`, `POST /admin/logout`, `GET /admin/me`) stays with the
master that you opened, as do the page's files. Managers are not passed on: they are sent to the
leader, and connect to it themselves ([managers](managers.md#connecting)).

If the master that you opened is down, open another one.

## How it is kept safe

A password is kept as PBKDF2-HMAC-SHA-256 with 600,000 rounds and a random salt, never as the
password itself. A master checks one login at a time, a few thousand rounds at a time, so it goes
on with its other work meanwhile; logins that come while it is busy wait, and more than 16 are
turned away. A name without an account takes as long as a wrong password, so the answer does not
say which names have one. After 3 tries without a right password from one address, it waits 1
second before the next one, then 2, 4 and so on, up to 15 minutes; a right password ends the wait.
A try counts as soon as it is in line, not when it has been checked, so sending many at once gains
nothing.

The cookie is `Secure`, `HttpOnly` and `SameSite=Strict`. Other websites that are open in the same
browser cannot use it either: every request must have a header that only the page itself can send.
Without TLS only this machine may connect, at an address that names it. Everything from the cluster
is shown as text, never as HTML. The page cannot read the cluster's own documents, such as the
accounts.

The server is small: one thread, at most 64 connections, requests of at most about a megabyte.

## Choices

**One page, on the masters.** The masters hold the state that the page shows, and decide what may
be done to it. A page elsewhere would have to be given an admin's rights, or ask the masters for
each thing on an admin's behalf.

**Services from what a manager stores and publishes, not from asking it.** The masters never ask a
manager for anything, and the page needs no connection to the supervisor. What a manager wants
done is in its document, which an admin may change with `atlas deploy` already; how it is doing
is in its status, which any manager may publish. So the supervisor has no rights that another
manager lacks, and the masters have no code for services. The cost: a change is not checked when it
is made, only when the supervisor reads it, and the page shows that it was refused.

**A restart in the description.** A restart is a wish like any other, so it is kept where the
others are, and is not lost while the supervisor is away. The cost is a line in the description
that you may see in `atlas services`.

**The status only in the leader's memory.** It changes all the time, and is of no use once its
manager is gone, so it is not worth a record in every journal. After a new leader is elected, a
manager publishes it again when it connects; until then the page shows the services from the
document, without how they are doing.

**Passed on by a master, not sent to the leader.** The browser stays at the one address that was
opened, connects only there, and needs to know nothing of leaders. Sending the browser to the
leader, as managers are, would make it connect to every master in turn, and find another one
when the leader is gone. The cost is that the leader takes a master's word that someone logged
in with that account. A master could already do more than that: it can be elected leader, and
then change anything.

**An account per person, not the admin certificate.** A browser needs nothing installed to log in,
so the page can be opened from any computer that reaches a master. The certificate stays with
`atlas`, which needs it for more than the page. Each person has their own account, so one can be
removed without the others, and the page notes on a change who made it.

**Its own port, and its own certificate.** The manager API asks every client for a certificate of
the cluster; the page asks for none. A certificate made by each master for its own addresses lets
a browser check the master it connects to, once it trusts it, without the cluster's CA.

## What it does not do

- **Choose a machine.** As everywhere, Atlas does that.
- **Different rights for different people.** Every account may do what any account may.
- **Single sign-on.** Accounts are Atlas's own.
- **Change other managers' tasks**, other than stopping them: they decide what runs. Running
  tasks, blocking certificates and the like are for `atlas`.
- **A task's command, when it started or how long it has run.** The masters do not keep those.
- **Graphs, or history.**
- **Upgrading Atlas, adding machines or masters.** That takes keys that are better kept away from a
  server.
