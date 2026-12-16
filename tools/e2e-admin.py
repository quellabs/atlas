"""The admins' web page of the end-to-end test: asks a master what the page
asks, with the certificate in a folder, as a browser does (docs/web.md). It
checks the master's certificate against the cluster's CA and the name
atlas-master.

  e2e-admin.py get ADDR FOLDER PATH [NAME=VALUE ...]
  e2e-admin.py post ADDR FOLDER PATH BODY [NAME=VALUE ...]
                      as the page does, with X-Atlas: 1; more headers may be
                      given, and "bare" leaves X-Atlas out
  e2e-admin.py pass ADDR FOLDER ADMIN PATH [BODY]
                      as a master that passes on what an admin asks: with the
                      certificate in the folder ADMIN in Atlas-Admin; or with
                      what follows "=" there as it is
  e2e-admin.py change ADDR FOLDER MANAGER SERVICE JSON [BASE]
                      changes a service as the page does: reads the manager's
                      document, sets the service to JSON ("null" removes it,
                      "restart" restarts it, "same" leaves it), and stores it
                      over the one it read, or over the one with the hash BASE

Prints "status CODE LOCATION", and on the next line the body. A connection
that is refused is "status refused".
"""
import http.client
import json
import os
import socket
import ssl
import sys
import time

NAME = "atlas-master"


def context(folder):
    """The TLS settings of whoever has the certificate in a folder."""
    ctx = ssl.create_default_context(cafile=os.path.join(folder, "ca.pem"))
    ctx.load_cert_chain(os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem"))
    return ctx


def certificate(admin):
    """What Atlas-Admin says: the certificate in a folder, in hex."""
    if admin.startswith("="):
        return admin[1:]
    with open(os.path.join(admin, "cert.pem")) as f:
        return ssl.PEM_cert_to_DER_cert(f.read()).hex()


def fetch(addr, folder, method, path, body, headers):
    """Sends a request. Returns the status, Location and body; or None if it
    was refused."""
    host, port = addr.rsplit(":", 1)
    try:
        conn = http.client.HTTPConnection(host, int(port), timeout=20)
        conn.sock = context(folder).wrap_socket(socket.create_connection((host, int(port)), timeout=20), server_hostname=NAME)
        conn.request(method, path, body, headers)
        r = conn.getresponse()
        return r.status, r.getheader("Location", ""), r.read().decode(errors="replace")
    except (OSError, ssl.SSLError, http.client.HTTPException):
        return None


def ask(addr, folder, method, path, body, headers):
    """Sends a request, and prints how it is answered."""
    got = fetch(addr, folder, method, path, body, headers)
    if not got:
        print("status refused")
        return
    print("status", got[0], got[1])
    print(got[2] if path != "/admin/" else got[2][:15])


def change(addr, folder, manager, name, service, base):
    """Changes one service in a manager's document, as page.js does: with its
    first line, which atlas deploy looks for."""
    headers = {"X-Atlas": "1"}
    got = fetch(addr, folder, "GET", "/admin/document?manager=" + manager, None, headers)
    doc = json.loads(got[2]) if got and got[0] == 200 else {"hash": "cbf29ce484222325", "text": '{"services": {}}'}
    lines = [l for l in doc["text"].splitlines() if not l.lstrip().startswith("//")]
    description = json.loads("\n".join(lines))
    if service == "null":
        description["services"].pop(name, None)
    elif service == "restart":
        description["services"][name]["restarted"] = "%.3f" % time.time()
    elif service == "same":
        pass  # stored again, with a new first line: another document, the same services
    else:
        description["services"][name] = json.loads(service)

    mark = "// Changed on the Atlas page at " + time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime()) + " UTC. Keep this line: atlas deploy looks at it.\n"
    text = mark + json.dumps(description, indent=2) + "\n"
    body = json.dumps({"manager": manager, "base": base or doc["hash"], "text": text})
    ask(addr, folder, "POST", "/admin/document", body, dict(headers, **{"Content-Type": "application/json"}))


def main():
    what, addr, folder = sys.argv[1:4]
    if what == "change":
        change(addr, folder, sys.argv[4], sys.argv[5], sys.argv[6], sys.argv[7] if len(sys.argv) > 7 else None)
        return
    if what == "pass":
        admin, path = sys.argv[4:6]
        body = sys.argv[6] if len(sys.argv) > 6 else None
        ask(addr, folder, "POST" if body else "GET", path, body, {"Atlas-Admin": certificate(admin)})
        return

    path = sys.argv[4]
    body = sys.argv[5] if what == "post" else None
    more = sys.argv[6 if what == "post" else 5:]
    headers = {} if "bare" in more else {"X-Atlas": "1"}
    headers.update(dict(m.split("=", 1) for m in more if m != "bare"))
    ask(addr, folder, "POST" if what == "post" else "GET", path, body, headers)


main()
