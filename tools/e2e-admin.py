"""The admins' web page of the end-to-end test: asks a master what the page
asks, as a browser does, after logging in with an account (docs/web.md).

  e2e-admin.py get WEB ACCOUNT PATH [NAME=VALUE ...]
  e2e-admin.py post WEB ACCOUNT PATH BODY [NAME=VALUE ...]
                      as the page does, with X-Atlas: 1; more headers may be
                      given, and "bare" leaves X-Atlas out
  e2e-admin.py change WEB ACCOUNT MANAGER SERVICE JSON [BASE]
                      changes a service as the page does: reads the manager's
                      document, sets the service to JSON ("null" removes it,
                      "restart" restarts it, "same" leaves it), and stores it
                      over the one it read, or over the one with the hash BASE
  e2e-admin.py login WEB NAME PASSWORD
                      only logs in
  e2e-admin.py cookie WEB NAME PASSWORD
                      logs in, and prints only the cookie of the session, to
                      be given as ACCOUNT later
  e2e-admin.py logins WEB NAME PASSWORD COUNT
                      logs in that many times at once, and prints the status
                      of each answer, one on each line
  e2e-admin.py trust WEB FOLDER
                      connects as a browser that trusts the page's
                      certificate in a master's FOLDER, and checks that it is
                      for the address in WEB
  e2e-admin.py pass API FOLDER ACCOUNT PATH [BODY]
                      as a master that passes on what the page asks: at the
                      manager API, with the certificate in FOLDER, and ACCOUNT
                      in Atlas-Account

WEB is a master's web address, API its manager API. ACCOUNT is NAME:PASSWORD,
the cookie of a session that "cookie" printed, or "-" to ask without logging
in.

Prints "status CODE LOCATION", and on the next line the body. A connection
that is refused is "status refused".
"""
import http.client
import json
import os
import socket
import ssl
import sys
import threading
import time

NAME = "atlas-master"


def browser():
    """The TLS settings of a browser whose person has clicked past the warning
    about the page's certificate, which the master signs itself."""
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx


def master(folder):
    """The TLS settings of a master, with the certificate in a folder."""
    ctx = ssl.create_default_context(cafile=os.path.join(folder, "ca.pem"))
    ctx.load_cert_chain(os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem"))
    return ctx


def fetch(addr, ctx, name, method, path, body, headers):
    """Sends a request. Returns the status, Location, Set-Cookie and body; or
    None if it was refused."""
    host, port = addr.rsplit(":", 1)
    try:
        conn = http.client.HTTPConnection(host, int(port), timeout=20)
        conn.sock = ctx.wrap_socket(socket.create_connection((host, int(port)), timeout=20), server_hostname=name)
        conn.request(method, path, body, headers)
        r = conn.getresponse()
        return r.status, r.getheader("Location", ""), r.getheader("Set-Cookie", ""), r.read().decode(errors="replace")
    except (OSError, ssl.SSLError, http.client.HTTPException):
        return None


def show(got, path):
    """Prints how a request was answered."""
    if not got:
        print("status refused")
        return
    print("status", got[0], got[1])
    print(got[3] if path != "/admin/" else got[3][:15])


def log_in(web, name, password):
    """Logs in. Returns the answer, and the cookie of the session, if any."""
    body = json.dumps({"name": name, "password": password})
    got = fetch(web, browser(), None, "POST", "/admin/login", body, {"X-Atlas": "1", "Content-Type": "application/json"})
    cookie = got[2].split(";", 1)[0] if got and got[0] == 200 else ""
    return got, cookie


def session(web, account):
    """The headers of a browser that has logged in with an account, or of one
    that has not, for "-"."""
    if account == "-":
        return {}
    if account.startswith("atlas_session="):
        return {"Cookie": account}
    name, password = account.split(":", 1)
    got, cookie = log_in(web, name, password)
    if not cookie:
        show(got, "/admin/login")
        sys.exit(0)
    return {"Cookie": cookie}


def ask(web, account, method, path, body, headers):
    """Asks as a browser, and prints how it is answered."""
    headers = dict(session(web, account), **headers)
    show(fetch(web, browser(), None, method, path, body, headers), path)


def change(web, account, manager, name, service, base):
    """Changes one service in a manager's document, as page.js does: with its
    first line, which atlas deploy looks for."""
    headers = dict(session(web, account), **{"X-Atlas": "1"})
    got = fetch(web, browser(), None, "GET", "/admin/document?manager=" + manager, None, headers)
    doc = json.loads(got[3]) if got and got[0] == 200 else {"hash": "cbf29ce484222325", "text": '{"services": {}}'}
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

    who = " by " + account.split(":", 1)[0] if account != "-" else ""
    mark = "// Changed on the Atlas page at " + time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime()) + " UTC" + who + ". Keep this line: atlas deploy looks at it.\n"
    text = mark + json.dumps(description, indent=2) + "\n"
    body = json.dumps({"manager": manager, "base": base or doc["hash"], "text": text})
    show(fetch(web, browser(), None, "POST", "/admin/document", body, dict(headers, **{"Content-Type": "application/json"})), "/admin/document")


def log_ins(web, name, password, count):
    """Logs in several times at once, and prints the status of each answer."""
    statuses = []
    threads = [threading.Thread(target=lambda: statuses.append(log_in(web, name, password)[0])) for _ in range(int(count))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    for got in statuses:
        print("status", got[0] if got else "refused")


def trust(web, folder):
    """Connects as a browser that trusts the page's certificate of a master,
    and checks it for the address that it connects to."""
    ctx = ssl.create_default_context(cafile=os.path.join(folder, "page-cert.pem"))
    host = web.rsplit(":", 1)[0]
    got = fetch(web, ctx, host, "GET", "/admin/", None, {})
    print("trusted" if got and got[0] == 200 else "not trusted")


def main():
    what = sys.argv[1]
    if what == "change":
        change(*sys.argv[2:7], sys.argv[7] if len(sys.argv) > 7 else None)
        return
    if what == "login":
        show(log_in(*sys.argv[2:5])[0], "/admin/login")
        return
    if what == "cookie":
        print(log_in(*sys.argv[2:5])[1])
        return
    if what == "logins":
        log_ins(*sys.argv[2:6])
        return
    if what == "trust":
        trust(*sys.argv[2:4])
        return
    if what == "pass":
        api, folder, account, path = sys.argv[2:6]
        body = sys.argv[6] if len(sys.argv) > 6 else None
        show(fetch(api, master(folder), NAME, "POST" if body else "GET", path, body, {"Atlas-Account": account}), path)
        return

    web, account, path = sys.argv[2:5]
    body = sys.argv[5] if what == "post" else None
    more = sys.argv[6 if what == "post" else 5:]
    headers = {} if "bare" in more else {"X-Atlas": "1"}
    headers.update(dict(m.split("=", 1) for m in more if m != "bare"))
    ask(web, account, "POST" if what == "post" else "GET", path, body, headers)


main()
