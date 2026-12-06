#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Tests for t48-web (docs/web.md): the real program, over HTTP, against a
throwaway settings tree. python3 tests/test_web.py BUILD_DIR

Pairing, the refusals (not paired, no token, another site's Origin), every
form, and the backup round trip. A stand-in for t48-apply writes down what it
was asked to do. RUNNER=qemu-arm SHELL_BUILD=../shell/build runs the phone's
own ARM build of the server the same way. The shell's own t48-app installs from the test feed on disk.
"""
import base64, hashlib, http.client, http.server, json, os, re, shutil, socket, ssl, subprocess, sys, tempfile, threading, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.abspath(sys.argv.pop(1) if len(sys.argv) > 1 else "build")
# RUNNER=qemu-arm runs the phone's own build of t48-web; the shell's tools stay this PC's (SHELL_BUILD)
SHELL_BUILD = os.environ.get("SHELL_BUILD") or os.path.join(HERE, "..", "..", "shell", os.path.basename(BUILD))
RUNNER = os.environ.get("RUNNER", "").split()
WEB = os.path.join(BUILD, "t48-web")
TLSTEST = os.path.join(BUILD, "t48-tlstest")   # the HTTPS tests' client and test CA, on t48-web's own OpenSSL (tests/tlstest.c)
FEEDS = os.path.abspath(os.path.join(SHELL_BUILD, "feeds"))
# the official feed is one on disk with no apps (the tests never reach the internet), and a feed
# that does not answer is given up on after 2 seconds (shell/pkg.c); t48-web and t48-app inherit these
OFFICIAL = "file://" + os.path.join(FEEDS, "official", "index.json")
os.environ["T48_OFFICIAL_FEED"] = OFFICIAL
os.environ["T48_FEED_TIMEOUT"] = "2"
CERTS = os.path.join(HERE, "..", "..", "shell", "tests", "certs")   # test-only certificates; their keys were thrown away
KEY1 = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIOeStCLCiE0njMGEkRNUHaNmd+dNxoLC9NECKxV/wLQ9 tom@desk"
KEY2 = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFf1h3n4kq0m3Qy0dJm1o0mC2aQy8vHk1W9cJ8H2Yb7Q laptop"


def read(path):
    with open(path) as f:
        return f.read()


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class FakeSip:
    """baresip's control socket, for the things only t48e2e can answer: the
    remembered keys, this phone's fingerprint, and forgetting one."""

    def __init__(self, path):
        self.path = path
        self.keys = []          # [contact, first 16 hex digits, when or "-"]
        self.identity = "0123456789abcdef" * 4
        self.calls = []
        self.stop = False
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(path)
        self.srv.listen(8)
        self.srv.settimeout(0.1)
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def close(self):
        self.stop = True
        self.thread.join(1)
        self.srv.close()

    def run(self):
        while not self.stop:
            try:
                c, _ = self.srv.accept()
            except (socket.timeout, OSError):
                continue
            try:
                buf = b""
                while b":" not in buf:
                    d = c.recv(4096)
                    if not d:
                        break
                    buf += d
                if b":" not in buf:
                    continue
                n, rest = buf.split(b":", 1)
                while len(rest) < int(n):
                    d = c.recv(4096)
                    if not d:
                        break
                    rest += d
                msg = json.loads(rest[:int(n)])
                cmd, arg = msg.get("command", ""), msg.get("params", "") or ""
                self.calls.append((cmd, arg))
                ok, data = True, ""
                if cmd == "e2e_keys":
                    off, lim = 0, 100
                    if arg:
                        parts = arg.split()
                        off = int(parts[0])
                        lim = int(parts[1]) if len(parts) > 1 else 100
                    lim = max(1, min(lim, 100))
                    page = list(reversed(self.keys))[off:off + lim]
                    data = "total=%d;" % len(self.keys) + ";".join("%s %s %s" % tuple(k) for k in page)
                elif cmd == "e2e_identity":
                    data = "made " + self.identity if self.identity else "none"
                elif cmd == "e2e_forget" and arg == "all":
                    self.keys.clear()
                    data = "forgotten"
                elif cmd == "e2e_forget":
                    found = [k for k in self.keys if k[0] == arg]
                    if found:
                        self.keys[:] = [k for k in self.keys if k[0] != arg]
                        data = "forgotten"
                    else:
                        ok, data = False, "no such key"
                out = json.dumps({"response": True, "ok": ok, "data": data,
                                  "token": msg.get("token", "")}).encode()
                c.sendall(b"%d:%s," % (len(out), out))
            except (OSError, ValueError):
                pass
            finally:
                c.close()


class Phone:
    """A settings tree and a t48-web serving it."""

    def __init__(self, enabled=True, sip=True, env=None):
        self.dir = tempfile.mkdtemp(prefix="t48web-")
        self.env = env
        self.https = os.path.join(self.dir, "https")
        self.config = os.path.join(self.dir, "config")
        self.state = os.path.join(self.dir, "phone")
        self.run = os.path.join(self.dir, "run")
        self.keep = os.path.join(self.dir, "keep")
        self.access = os.path.join(self.dir, "access")
        self.installed = os.path.join(self.dir, "installed")
        for d in (self.config, self.state, self.access, self.installed):
            os.makedirs(d)
        self.sip = FakeSip(os.path.join(self.dir, "sip.sock")) if sip else None
        self.sip_path = self.sip.path if self.sip else os.path.join(self.dir, "no-sip.sock")
        self.applied = os.path.join(self.dir, "applied")
        self.apply = os.path.join(self.dir, "apply.sh")
        with open(self.apply, "w") as f:
            f.write('#!/bin/sh\necho "$1" >> "%s"\n' % self.applied)
        os.chmod(self.apply, 0o755)
        # the stand-in for t48-update (update.sh) keeps what it knows in a folder; "restart" only says it was asked
        self.fake = os.path.join(self.dir, "update")
        os.makedirs(self.fake)
        self.update = os.path.join(self.dir, "update.sh")
        with open(self.update, "w") as f:
            f.write('#!/bin/sh\nFAKE="%s" exec sh "%s" "$@"\n' % (self.fake, os.path.join(HERE, "update.sh")))
        os.chmod(self.update, 0o755)
        self.restart = os.path.join(self.dir, "restart.sh")
        with open(self.restart, "w") as f:
            f.write('#!/bin/sh\necho restart >> "%s"\n' % os.path.join(self.fake, "restarted"))
        os.chmod(self.restart, 0o755)
        if enabled:
            self.set("access", "web", "on")
        self.port = free_port()
        self.https_port = free_port()
        self.log = os.path.join(self.dir, "log")
        self.proc = None

    def start(self):
        self.logfile = open(self.log, "w")
        self.proc = subprocess.Popen(
            RUNNER + [WEB, "--listen", "127.0.0.1:%d" % self.port, "--config", self.config, "--state", self.state,
             "--apps", self.installed + ":" + os.path.join(SHELL_BUILD, "apps"), "--data", os.path.join(self.dir, "appdata"),
             "--apply", self.apply, "--app", os.path.join(SHELL_BUILD, "t48-app"), "--access", self.access,
             "--keys", self.keep, "--run", self.run, "--update", self.update, "--restart", self.restart,
             "--sip", self.sip_path, "--https", self.https, "--https-port", str(self.https_port)],
            stderr=self.logfile, env=dict(os.environ, **(self.env or {})))
        for _ in range(100):
            if self.proc.poll() is not None or (os.path.exists(self.log) and "listening" in read(self.log)):
                break
            time.sleep(0.05)
        return self

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(5)
        if self.proc:
            self.logfile.close()
        if self.sip:
            self.sip.close()
        shutil.rmtree(self.dir, ignore_errors=True)

    def cfg(self, *args):
        return subprocess.run([os.path.join(SHELL_BUILD, "t48-config"), "--config", self.config] + list(args),
                              capture_output=True, text=True)

    def get(self, file, key):
        r = self.cfg("get", file, key)
        return r.stdout.rstrip("\n") if r.returncode == 0 else None

    def set(self, file, key, value):
        assert self.cfg("set", file, key, value).returncode == 0

    def status(self):
        try:
            return dict(l.split("=", 1) for l in read(os.path.join(self.run, "status")).splitlines() if "=" in l)
        except FileNotFoundError:
            return {}

    def logtext(self):
        return read(self.log)

    def applied_list(self):
        return read(self.applied).split() if os.path.exists(self.applied) else []


class Browser:
    def __init__(self, phone, root=None):
        """root: a CA file to trust, and the browser speaks HTTPS to the phone's HTTPS port"""
        self.phone = phone
        self.cookies = {}
        self.cookie_attrs = {}
        self.csrf = ""
        self.root = root

    def request(self, method, path, body=None, headers=None):
        if self.root:
            ctx = ssl.create_default_context(cafile=self.root)
            c = http.client.HTTPSConnection("127.0.0.1", self.phone.https_port, timeout=200, context=ctx)
            h = {"Host": "127.0.0.1:%d" % self.phone.https_port}
        else:
            c = http.client.HTTPConnection("127.0.0.1", self.phone.port, timeout=200)
            h = {"Host": "127.0.0.1:%d" % self.phone.port}
        if self.cookies:
            h["Cookie"] = "; ".join("%s=%s" % kv for kv in self.cookies.items())
        if headers:
            h.update(headers)
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        data = r.read()
        for k, v in r.getheaders():
            if k.lower() == "set-cookie":
                name, value = v.split(";")[0].split("=", 1)
                self.cookie_attrs[name] = v
                if value:
                    self.cookies[name] = value
                else:
                    self.cookies.pop(name, None)
        c.close()
        r.raw = data
        r.body = data.decode("utf-8", "replace")
        m = re.search(r"name='csrf' value='([0-9a-f]+)'", r.body)
        if m:
            self.csrf = m.group(1)
        return r

    def get(self, path):
        return self.request("GET", path)

    def post(self, path, fields=None, csrf=True, headers=None):
        from urllib.parse import urlencode
        f = dict(fields or {})
        if csrf:
            f["csrf"] = self.csrf
        h = {"Content-Type": "application/x-www-form-urlencoded"}
        h.update(headers or {})
        return self.request("POST", path, urlencode(f), h)

    def upload(self, path, fields, filename, content):
        b = "----t48test"
        parts = []
        f = dict(fields)
        f["csrf"] = self.csrf
        for k, v in f.items():
            parts.append('--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (b, k, v))
        parts.append('--%s\r\nContent-Disposition: form-data; name="file"; filename="%s"\r\nContent-Type: text/plain\r\n\r\n%s\r\n'
                     % (b, filename, content))
        parts.append("--%s--\r\n" % b)
        return self.request("POST", path, "".join(parts).encode(), {"Content-Type": "multipart/form-data; boundary=" + b})

    def upload_bytes(self, path, fields, name, filename, content):
        b = b"----t48test"
        f = dict(fields)
        f["csrf"] = self.csrf
        body = b"".join(b'--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (b, k.encode(), v.encode()) for k, v in f.items())
        body += b'--%s\r\nContent-Disposition: form-data; name="%s"; filename="%s"\r\nContent-Type: audio/wav\r\n\r\n' % (b, name.encode(), filename.encode())
        body += content + b"\r\n--%s--\r\n" % b
        return self.request("POST", path, body, {"Content-Type": "multipart/form-data; boundary=" + b.decode()})

    def upload_files(self, path, files, fields=None):
        """several files in one form: {field name: bytes}"""
        b = b"----t48test"
        f = dict(fields or {})
        f["csrf"] = self.csrf
        body = b"".join(b'--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (b, k.encode(), v.encode()) for k, v in f.items())
        for name, content in files.items():
            body += b'--%s\r\nContent-Disposition: form-data; name="%s"; filename="%s.pem"\r\nContent-Type: application/x-pem-file\r\n\r\n' % (
                b, name.encode(), name.encode())
            body += content + b"\r\n"
        body += b"--%s--\r\n" % b
        return self.request("POST", path, body, {"Content-Type": "multipart/form-data; boundary=" + b.decode()})

    def pair(self):
        r = self.post("/pair/start", csrf=False)
        assert r.status == 303 and r.getheader("Location") == "/pair", (r.status, r.getheader("Location"))
        code = self.phone.status()["pair_code"]
        r = self.post("/pair/finish", {"code": code}, csrf=False)
        assert r.status == 303 and r.getheader("Location") == "/", (r.status, r.getheader("Location"))
        self.get("/")
        assert self.csrf
        return self

    def flash(self, path):
        """the message the last change left, from the next page"""
        m = re.search(r"<p class='flash( bad)?' role='status'>(.*?)</p>", self.get(path).body)
        return (bool(m.group(1)), m.group(2)) if m else (None, "")


class Off(unittest.TestCase):
    def test_does_not_run_until_turned_on(self):
        p = Phone(enabled=False).start()
        try:
            self.assertEqual(p.proc.wait(5), 0)
            self.assertIn("the web page is off", p.logtext())
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", p.port), 1)
        finally:
            p.stop()

    def test_leaves_when_turned_off_at_the_phone(self):
        p = Phone().start()
        try:
            self.assertEqual(Browser(p).get("/").status, 200)
            self.assertTrue(p.status().get("url", "").startswith("http://127.0.0.1"))
            p.set("access", "web", "off")
            self.assertEqual(p.proc.wait(5), 0)
            self.assertEqual(p.status(), {})
        finally:
            p.stop()


class Pairing(unittest.TestCase):
    def setUp(self):
        self.p = Phone().start()

    def tearDown(self):
        self.p.stop()

    def test_nothing_without_pairing(self):
        b = Browser(self.p)
        r = b.get("/")
        self.assertEqual(r.status, 200)
        self.assertIn("Show code", r.body)
        self.assertIn("Plain HTTP", r.body)
        self.assertEqual(r.getheader("X-Frame-Options"), "DENY")
        self.assertIn("default-src 'none'", r.getheader("Content-Security-Policy"))
        for path in ("/accounts", "/backup", "/contacts/export.csv", "/access", "/update"):
            r = b.get(path)
            self.assertEqual((r.status, r.getheader("Location")), (303, "/"), path)
        self.p.set("sip", "user", "1001")
        for path in ("/accounts/save", "/backup/download", "/access/ssh", "/access/key-add"):
            r = b.post(path, {"n": "1", "user": "evil", "to": "on", "keys": KEY1}, csrf=False)
            self.assertEqual(r.status, 403, path)
        self.assertEqual(self.p.get("sip", "user"), "1001")
        self.assertIsNone(self.p.get("access", "ssh"))
        for path in ("/update/check", "/update/install", "/update/kernel", "/update/restart", "/update/channel", "/update/daily"):
            r = b.post(path, {"sure": "yes", "channel": "testing"}, csrf=False)
            self.assertEqual(r.status, 403, path)
        self.assertFalse(os.path.exists(os.path.join(self.p.fake, "calls")))
        self.assertEqual(b.get("/style.css").status, 200)
        self.assertEqual(b.get("/nothing").status, 303)

    def test_pair_with_the_code_on_the_screen(self):
        b = Browser(self.p)
        self.assertNotIn("pair_code", self.p.status())
        r = b.post("/pair/start", csrf=False)
        self.assertEqual(r.getheader("Location"), "/pair")
        st = self.p.status()
        self.assertRegex(st["pair_code"], r"^\d{6}$")
        self.assertEqual(st["pair_from"], "127.0.0.1")
        self.assertGreater(int(st["pair_until"]), time.time() + 60)
        self.assertEqual(os.stat(os.path.join(self.p.run, "status")).st_mode & 0o777, 0o600)
        self.assertIn("Enter code", b.get("/pair").body)
        # the code is never in a page or the log
        self.assertNotIn(st["pair_code"], b.get("/pair").body)
        self.assertNotIn(st["pair_code"], self.p.logtext())
        # another browser that has seen the code cannot use it: it did not ask for it
        other = Browser(self.p)
        r = other.post("/pair/finish", {"code": st["pair_code"]}, csrf=False)
        self.assertEqual(r.getheader("Location"), "/?e=gone")
        self.assertNotIn("t48s", other.cookies)
        # a wrong one
        wrong = "%06d" % ((int(st["pair_code"]) + 1) % 1000000)
        r = b.post("/pair/finish", {"code": wrong}, csrf=False)
        self.assertEqual(r.getheader("Location"), "/pair?e=wrong")
        self.assertIn("4 tries left", b.get("/pair?e=wrong").body)
        # the right one, typed with the gap the screen shows
        code = st["pair_code"]
        r = b.post("/pair/finish", {"code": code[:3] + " " + code[3:]}, csrf=False)
        self.assertEqual(r.getheader("Location"), "/")
        self.assertIn("t48s", b.cookies)
        self.assertRegex(r.getheader("Set-Cookie"), r"HttpOnly; SameSite=Strict")
        st = self.p.status()
        self.assertEqual(st["paired"], "1")
        self.assertNotIn("pair_code", st)
        r = b.get("/")
        self.assertIn("Overview", r.body)
        self.assertIn("Plain HTTP", r.body)
        # the cookie is not in the log either
        self.assertNotIn(b.cookies["t48s"], self.p.logtext())
        # signing out
        r = b.post("/logout")
        self.assertEqual(r.getheader("Location"), "/?e=out")
        self.assertEqual(self.p.status()["paired"], "0")
        self.assertEqual(b.get("/accounts").status, 303)

    def test_five_wrong_tries_and_the_code_is_gone(self):
        b = Browser(self.p)
        b.post("/pair/start", csrf=False)
        code = self.p.status()["pair_code"]
        wrong = "%06d" % ((int(code) + 7) % 1000000)
        for i in range(4):
            self.assertEqual(b.post("/pair/finish", {"code": wrong}, csrf=False).getheader("Location"), "/pair?e=wrong")
        self.assertEqual(b.post("/pair/finish", {"code": wrong}, csrf=False).getheader("Location"), "/?e=tries")
        self.assertNotIn("pair_code", self.p.status())
        self.assertEqual(b.post("/pair/finish", {"code": code}, csrf=False).getheader("Location"), "/?e=gone")
        self.assertNotIn("t48s", b.cookies)

    def test_asking_again_at_once_is_refused(self):
        b = Browser(self.p)
        self.assertEqual(b.post("/pair/start", csrf=False).getheader("Location"), "/pair")
        first = self.p.status()["pair_code"]
        self.assertEqual(b.post("/pair/start", csrf=False).getheader("Location"), "/?e=wait")
        self.assertEqual(self.p.status()["pair_code"], first)

    def test_refused_at_the_phone(self):
        b = Browser(self.p)
        b.post("/pair/start", csrf=False)
        code = self.p.status()["pair_code"]
        with open(os.path.join(self.p.run, "refuse"), "w") as f:
            f.write(code + "\n")
        self.assertEqual(b.post("/pair/finish", {"code": code}, csrf=False).getheader("Location"), "/?e=gone")
        self.assertNotIn("pair_code", self.p.status())

    def test_fifteen_wrong_tries_close_pairing(self):
        b = Browser(self.p)
        for round_ in range(3):
            self.assertEqual(b.post("/pair/start", csrf=False).getheader("Location"), "/pair")
            wrong = "%06d" % ((int(self.p.status()["pair_code"]) + 3) % 1000000)
            for i in range(5):
                last = b.post("/pair/finish", {"code": wrong}, csrf=False).getheader("Location")
            time.sleep(3.1)
        self.assertEqual(last, "/?e=locked")
        self.assertEqual(b.post("/pair/start", csrf=False).getheader("Location"), "/?e=locked")
        self.assertNotIn("pair_code", self.p.status())
        self.assertIn("locked for 10 minutes", b.get("/?e=locked").body)
        self.assertIn("closed for 10 minutes", self.p.logtext())

    def test_another_site_cannot_ask_for_a_code(self):
        b = Browser(self.p)
        r = b.post("/pair/start", csrf=False, headers={"Origin": "http://evil.example"})
        self.assertEqual(r.status, 403)
        self.assertNotIn("pair_code", self.p.status())

    def test_too_big(self):
        b = Browser(self.p)
        c = http.client.HTTPConnection("127.0.0.1", self.p.port, timeout=10)
        c.putrequest("POST", "/pair/finish")
        c.putheader("Content-Length", str(10 * 1024 * 1024))
        c.endheaders()
        r = c.getresponse()
        r.read()
        c.close()
        self.assertEqual(r.status, 413)


class Paired(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.p = Phone()
        # the one feed setting of firmware before issue 81: a folder the tests point at feed 1, 2...,
        # so a newer version turns up in the feed an app came from
        cls.feed = os.path.join(cls.p.dir, "feed")
        os.symlink(os.path.join(FEEDS, "1"), cls.feed)
        cls.p.set("feed", "url", "file://" + os.path.join(cls.feed, "index.json"))
        cls.p.start()
        cls.b = Browser(cls.p).pair()

    @classmethod
    def tearDownClass(cls):
        cls.p.stop()

    def ok(self, path, fields, back):
        r = self.b.post(path, fields)
        self.assertEqual(r.status, 303, r.body)
        bad, text = self.b.flash(back)
        self.assertIs(bad, False, text)
        return text

    def point(self, link, n):
        """a feed folder in the phone's tree, pointed at feeds/N"""
        if os.path.islink(link):
            os.unlink(link)
        os.symlink(os.path.join(FEEDS, str(n)), link)
        return "file://" + os.path.join(link, "index.json")

    def bad(self, path, fields, back):
        r = self.b.post(path, fields)
        self.assertEqual(r.status, 303, r.body)
        bad, text = self.b.flash(back)
        self.assertIs(bad, True, text)
        return text

    # ---- the refusals ----

    def test_00_csrf(self):
        b, p = self.b, self.p
        fields = {"n": "2", "user": "mallory", "domain": "evil.example", "transport": "udp", "enabled": "on"}
        # no token, a wrong token, the right token from another site
        self.assertEqual(b.post("/accounts/save", fields, csrf=False).status, 403)
        self.assertEqual(b.post("/accounts/save", dict(fields, csrf="0" * 64), csrf=False).status, 403)
        self.assertEqual(b.post("/accounts/save", fields, headers={"Origin": "http://evil.example"}).status, 403)
        self.assertEqual(b.post("/accounts/save", fields, headers={"Origin": "null"}).status, 403)
        self.assertIsNone(p.get("sip2", "user"))
        # a GET changes nothing
        self.assertEqual(b.get("/accounts/save?n=2&user=mallory").status, 404)
        self.assertEqual(b.get("/history/clear").status, 404)
        # from this page itself
        self.assertEqual(b.post("/accounts/save", fields, headers={"Origin": "http://127.0.0.1:%d" % p.port}).status, 303)
        self.assertEqual(p.get("sip2", "user"), "mallory")
        self.ok("/accounts/remove", {"n": "2", "sure": "yes"}, "/accounts")
        self.assertIn("token is missing or wrong", p.logtext())
        self.assertIn("sent from another site", p.logtext())

    # ---- every form ----

    def test_11_accounts_advanced(self):
        # issue #77: account name, the Advanced part, and up to 16 accounts
        b, p = self.b, self.p
        base = {"n": "1", "user": "1001", "domain": "pbx.example.org", "transport": "udp", "enabled": "on", "label": "Office"}
        adv = dict(base, adv="1", register_seconds="", dtmf="rfc2833", codec_order="opus,g722,pcmu,pcma",
                   codec_opus="on", codec_g722="on", codec_pcmu="on", codec_pcma="on", keepalive="on")
        self.ok("/accounts/save", adv, "/accounts")
        # the usual values are not written
        for k in ("register_seconds", "dtmf", "codecs", "keepalive"):
            self.assertIsNone(p.get("sip", k), k)
        page = b.get("/accounts").body
        self.assertIn("<span>Account name</span>", page)
        self.assertIn("value='Office'", page)
        self.assertNotIn("<span>Label</span>", page)
        for text in ("<summary>Advanced</summary>", "<span>Registration expiry</span>", "<span>DTMF</span>", "RFC 2833", "In-band",
                     "SIP INFO", "<span>Codecs</span>", "NAT keepalive", "name='codec_g722' value='on' checked> G.722"):
            self.assertIn(text, page)
        self.assertNotIn("<details class='sub' open>", page)      # Advanced is shut while all is usual
        # every setting, changed
        self.ok("/accounts/save", dict(adv, register_seconds="120", dtmf="inband", codec_pcmu="", keepalive=""), "/accounts")
        self.assertEqual(p.get("sip", "register_seconds"), "120")
        self.assertEqual(p.get("sip", "dtmf"), "inband")
        self.assertEqual(p.get("sip", "codecs"), "opus,g722,-pcmu,pcma")
        self.assertEqual(p.get("sip", "keepalive"), "off")
        page = b.get("/accounts").body
        self.assertIn("<details class='sub' open>", page)
        self.assertIn("value='120'", page)
        self.assertIn("<option value='inband' selected>", page)
        self.assertIn("name='codec_pcmu' value='on'> PCMU", page)
        self.ok("/accounts/save", dict(adv, dtmf="info"), "/accounts")
        self.assertEqual(p.get("sip", "dtmf"), "info")
        self.assertIsNone(p.get("sip", "keepalive"))
        self.assertIsNone(p.get("sip", "register_seconds"))
        # Up and Down move a codec; what the page showed is the order moved in
        self.ok("/accounts/save", dict(adv, move="pcma:up"), "/accounts")
        self.assertEqual(p.get("sip", "codecs"), "opus,g722,pcma,pcmu")
        self.ok("/accounts/save", dict(adv, codec_order="opus,g722,pcma,pcmu", move="opus:down", codec_pcmu=""), "/accounts")
        self.assertEqual(p.get("sip", "codecs"), "g722,opus,pcma,-pcmu")
        page = b.get("/accounts").body
        self.assertLess(page.index("> G.722</label>"), page.index("> Opus</label>"))
        self.assertLess(page.index("> PCMA</label>"), page.index("> PCMU</label>"))
        self.ok("/accounts/save", dict(adv, codec_order="g722,opus,pcma,pcmu", move="g722:up"), "/accounts")   # already first
        self.assertEqual(p.get("sip", "codecs"), "g722,opus,pcma,pcmu")
        # refusals: nothing changes
        for bad, why in (({"register_seconds": "59"}, "registration expiry"), ({"register_seconds": "86401"}, "registration expiry"),
                         ({"register_seconds": "1h"}, "registration expiry"),
                         ({"codec_opus": "", "codec_g722": "", "codec_pcmu": "", "codec_pcma": ""}, "one codec must be on")):
            text = self.bad("/accounts/save", dict(adv, codec_order="g722,opus,pcma,pcmu", **bad), "/accounts")
            self.assertIn(why, text)
            self.assertEqual(p.get("sip", "codecs"), "g722,opus,pcma,pcmu")
        self.ok("/accounts/save", dict(adv, register_seconds="0", dtmf="info", codec_order="g722,opus,pcma,pcmu"), "/accounts")
        self.assertEqual(p.get("sip", "register_seconds"), "0")      # no registration, peer to peer
        self.ok("/accounts/save", dict(adv, register_seconds="86400", dtmf="info", codec_order="g722,opus,pcma,pcmu"), "/accounts")
        self.assertEqual(p.get("sip", "register_seconds"), "86400")
        # values written by hand: read as t48-sip reads them
        p.set("sip", "codecs", " Opus, -G722,PCMA")
        p.set("sip", "keepalive", "no")
        p.set("sip", "dtmf", "rtpevent")
        page = b.get("/accounts").body
        self.assertIn("name='codec_opus' value='on' checked> Opus", page)
        self.assertIn("name='codec_g722' value='on'> G.722", page)
        self.assertIn("name='codec_pcmu' value='on'> PCMU", page)    # missing: off
        self.assertIn("name='keepalive' value='on'> NAT keepalive", page)
        self.assertIn("<option value='rtpevent' selected>rtpevent</option>", page)
        self.ok("/accounts/save", dict(adv, dtmf="rtpevent", register_seconds="86400"), "/accounts")
        self.assertEqual(p.get("sip", "dtmf"), "rtpevent")            # kept, not rewritten
        p.set("sip", "codecs", "g729")
        page = b.get("/accounts").body
        for k in ("opus", "g722", "pcmu", "pcma"):
            self.assertIn("name='codec_%s' value='on' checked>" % k, page)   # nothing known: all on, as t48-sip offers
        p.set("sip", "codecs", "g722,opus,pcma,pcmu")
        p.set("sip", "dtmf", "info")
        # a form without the Advanced part (an older page, a script) leaves it alone
        self.ok("/accounts/save", base, "/accounts")
        self.assertEqual(p.get("sip", "register_seconds"), "86400")
        self.assertEqual(p.get("sip", "codecs"), "g722,opus,pcma,pcmu")
        self.assertEqual(p.get("sip", "dtmf"), "info")
        # sixteen accounts: those set and the next free one are shown; the default can be any
        for n in range(2, 17):
            self.ok("/accounts/save", {"n": str(n), "user": "20%02d" % n, "domain": "pbx.example.org", "transport": "udp", "enabled": "on"}, "/accounts")
        self.assertEqual(p.get("sip16", "user"), "2016")
        page = b.get("/accounts").body
        self.assertIn("<h2>Account 16</h2>", page)
        self.assertIn("<option value='16'", page)
        self.ok("/accounts/default", {"n": "16"}, "/accounts")
        self.assertEqual(p.get("phone", "default_account"), "16")
        for n in range(3, 17):
            self.ok("/accounts/remove", {"n": str(n), "sure": "yes"}, "/accounts")
        page = b.get("/accounts").body
        self.assertIn("<h2>Account 3</h2>", page)                  # the one to add
        self.assertNotIn("<h2>Account 4</h2>", page)
        self.ok("/accounts/remove", {"n": "2", "sure": "yes"}, "/accounts")
        self.ok("/accounts/save", dict(adv, label=""), "/accounts")     # all usual again, for the tests after

    def test_10_accounts(self):
        b, p = self.b, self.p
        secret = "s3cret-Pass word&<>'\"%"
        text = self.ok("/accounts/save", {"n": "1", "user": "1001", "domain": "pbx.example.org", "password": secret,
                                          "outbound_proxy": "", "auth_user": "tom", "display_name": "Tom <M0LTE> & Co", "transport": "tls",
                                          "label": "Home", "voicemail": "*97", "enabled": "on"}, "/accounts")
        self.assertIn("Account 1 saved", text)
        self.assertEqual(p.get("sip", "user"), "1001")
        self.assertEqual(p.get("sip", "domain"), "pbx.example.org")
        self.assertEqual(p.get("sip", "password"), secret)
        self.assertEqual(p.get("sip", "transport"), "tls")
        self.assertEqual(p.get("sip", "display_name"), "Tom <M0LTE> & Co")
        self.assertEqual(p.get("sip", "enabled"), "on")
        self.assertIsNone(p.get("sip", "outbound_proxy"))
        self.assertEqual(os.stat(os.path.join(p.config, "sip")).st_mode & 0o777, 0o600)
        self.assertIn("sip", p.applied_list())
        page = b.get("/accounts").body
        self.assertIn("<span>Server host</span>", page)
        self.assertIn("<span>Outbound proxy</span>", page)
        # write only: the page says it is set and never what it is; what is shown is escaped
        self.assertNotIn("s3cret", page)
        self.assertIn("Set. Empty keeps it", page)
        self.assertIn("Tom &lt;M0LTE&gt; &amp; Co", page)
        self.assertNotIn("<M0LTE>", page)
        # an empty password keeps the old one
        self.ok("/accounts/save", {"n": "1", "user": "1001", "domain": "pbx.example.org", "password": "", "transport": "udp", "label": "Home"}, "/accounts")
        self.assertEqual(p.get("sip", "password"), secret)
        self.assertEqual(p.get("sip", "enabled"), "off")
        self.assertIsNone(p.get("sip", "auth_user"))
        self.ok("/accounts/save", {"n": "1", "user": "1001", "domain": "pbx.example.org", "transport": "udp", "enabled": "on"}, "/accounts")
        # the sixth account, and which is usual
        self.ok("/accounts/save", {"n": "6", "user": "2002", "domain": "other.example", "password": "pw6-hunter2", "transport": "tcp", "enabled": "on"}, "/accounts")
        self.assertEqual(p.get("sip6", "user"), "2002")
        self.assertIn("Default account", b.get("/accounts").body)
        self.ok("/accounts/default", {"n": "6"}, "/accounts")
        self.assertEqual(p.get("phone", "default_account"), "6")
        # refusals
        self.bad("/accounts/save", {"n": "2", "user": "x" * 300, "domain": "d", "transport": "udp"}, "/accounts")
        self.assertIsNone(p.get("sip2", "user"))
        # the server host takes a port; a bad one is refused
        self.ok("/accounts/save", {"n": "2", "user": "3003", "domain": "pbx.example.org:5070", "outbound_proxy": "edge.example.org:5080",
                                   "transport": "udp", "enabled": "on"}, "/accounts")
        self.assertEqual(p.get("sip2", "domain"), "pbx.example.org:5070")
        self.assertEqual(p.get("sip2", "outbound_proxy"), "edge.example.org:5080")
        self.ok("/accounts/save", {"n": "2", "user": "3003", "domain": "[2001:db8::1]:5060", "transport": "udp"}, "/accounts")
        self.assertEqual(p.get("sip2", "domain"), "[2001:db8::1]:5060")
        for host in ("pbx.example.org:0", "pbx.example.org:65536", "pbx.example.org:sip", "pbx.example.org:", "2001:db8::1", "[2001:db8::1",
                     "sip:pbx.example.org", "SIP:pbx.example.org"):
            text = self.bad("/accounts/save", {"n": "2", "user": "3003", "domain": host, "transport": "udp"}, "/accounts")
            self.assertIn("server host must be", text)
            self.assertEqual(p.get("sip2", "domain"), "[2001:db8::1]:5060")
        for proxy in ("fe80::1", "SIP:fe80::1", "edge.example.org:99999", "sip:"):
            text = self.bad("/accounts/save", {"n": "2", "user": "3003", "domain": "pbx.example.org", "outbound_proxy": proxy, "transport": "udp"}, "/accounts")
            self.assertIn("outbound proxy must be", text)
        self.ok("/accounts/save", {"n": "2", "user": "3003", "domain": "pbx.example.org", "outbound_proxy": "SIP:[fe80::1]:5080", "transport": "udp"}, "/accounts")
        self.assertEqual(p.get("sip2", "outbound_proxy"), "SIP:[fe80::1]:5080")
        self.ok("/accounts/remove", {"n": "2", "sure": "yes"}, "/accounts")
        self.assertEqual(b.post("/accounts/save", {"n": "17", "user": "x"}).status, 303)
        self.assertFalse(os.path.exists(os.path.join(p.config, "sip17")))
        self.bad("/accounts/remove", {"n": "6"}, "/accounts")          # the box was not ticked
        self.assertEqual(p.get("sip6", "user"), "2002")
        self.ok("/accounts/remove", {"n": "6", "sure": "yes"}, "/accounts")
        self.assertFalse(os.path.exists(os.path.join(p.config, "sip6")))
        log = p.logtext()
        self.assertNotIn("s3cret", log)
        self.assertNotIn("hunter2", log)
        self.assertNotIn("pbx.example.org", log)

    def test_11_dial_plan(self):
        b, p = self.b, self.p
        default = "999|112|101|105|111|116xxx|118xxx|0[1237]xxxxxxxxx|05[56]xxxxxxxx|08[47]xxxxxxxx|0808xxxxxxx|09xxxxxxxxx|[*#][*#x][*#x].T|+xx.T|x.T"
        # not set: the field is empty and the default is shown beside it
        self.assertIsNone(p.get("phone", "dialplan"))
        page = b.get("/accounts").body
        self.assertIn("<h2>Advanced</h2>", page)
        self.assertIn("<span>Dial plan</span>", page)
        self.assertIn("<code>%s</code>" % default, page)
        self.assertIn("999 and 112 always dial at once", page)
        self.assertIn("name='dialplan' value=''", page)
        # an owner's own map, kept with its spaces inside
        text = self.ok("/accounts/advanced", {"dialplan": " [2-9]xxxxxxxxx | 07xxxxxxxxx|999|112|00x.T2 "}, "/accounts")
        self.assertIn("Dial plan saved", text)
        self.assertEqual(p.get("phone", "dialplan"), "[2-9]xxxxxxxxx | 07xxxxxxxxx|999|112|00x.T2")
        self.assertIn("value='[2-9]xxxxxxxxx | 07xxxxxxxxx|999|112|00x.T2'", b.get("/accounts").body)
        # what is not a digit map is refused, and says where; the map set stays
        for bad, at in (("07xxxxxxxxx|", 13), ("xT0", 3), ("x.T5x", 5), ("[9-2]", 2), ("0e7", 2), ("x" * 161, None)):
            text = self.bad("/accounts/advanced", {"dialplan": bad}, "/accounts")
            self.assertIn("Dial plan not saved", text)
            if at: self.assertIn("character %d" % at, text)
            self.assertEqual(p.get("phone", "dialplan"), "[2-9]xxxxxxxxx | 07xxxxxxxxx|999|112|00x.T2")
        # the default typed out, or nothing: not stored
        self.ok("/accounts/advanced", {"dialplan": default}, "/accounts")
        self.assertIsNone(p.get("phone", "dialplan"))
        self.ok("/accounts/advanced", {"dialplan": "555"}, "/accounts")
        self.assertEqual(p.get("phone", "dialplan"), "555")
        self.ok("/accounts/advanced", {"dialplan": ""}, "/accounts")
        self.assertIsNone(p.get("phone", "dialplan"))

    def test_12_calls(self):
        """issue #77: block direct calls, ringtones, a custom sound, call forwarding"""
        import io, math, struct, wave
        b, p = self.b, self.p
        acct = {"n": "3", "user": "4004", "domain": "pbx.example.org", "transport": "udp", "enabled": "on"}
        page = b.get("/accounts").body
        self.assertIn("name='block_direct' value='on'>", page)          # off until turned on
        self.ok("/accounts/block", {"block_direct": "on"}, "/accounts")
        self.assertEqual(p.get("phone", "block_direct"), "on")
        self.assertIn("sip", p.applied_list())
        self.assertIn("name='block_direct' value='on' checked", b.get("/accounts").body)
        self.ok("/accounts/block", {}, "/accounts")
        self.assertEqual(p.get("phone", "block_direct"), "off")
        # a ringtone, and forwarding
        self.ok("/accounts/save", dict(acct, ringtone="chime", fwd="1", forward_always="on", forward_always_to="07700900123",
                                       forward_busy_to="2002", forward_noanswer="on", forward_noanswer_to="sip:desk@example.org",
                                       forward_noanswer_after="15"), "/accounts")
        self.assertEqual(p.get("sip3", "ringtone"), "chime")
        self.assertEqual(p.get("sip3", "forward_always"), "on")
        self.assertEqual(p.get("sip3", "forward_always_to"), "07700900123")
        self.assertEqual(p.get("sip3", "forward_busy"), "off")
        self.assertEqual(p.get("sip3", "forward_busy_to"), "2002")
        self.assertEqual(p.get("sip3", "forward_noanswer_to"), "sip:desk@example.org")
        self.assertEqual(p.get("sip3", "forward_noanswer_after"), "15")
        page = b.get("/accounts").body
        self.assertIn("name='forward_always' value='on' checked", page)
        self.assertIn("<option value='chime' selected>Chime</option>", page)
        self.assertNotIn("value='custom'", page)
        # a form without the forwarding part leaves it alone
        self.ok("/accounts/save", acct, "/accounts")
        self.assertEqual(p.get("sip3", "forward_always"), "on")
        self.assertEqual(p.get("sip3", "ringtone"), "chime")
        # refusals: on with no number, a number with a space
        text = self.bad("/accounts/save", dict(acct, fwd="1", forward_busy="on", forward_busy_to=""), "/accounts")
        self.assertIn("Busy forwarding needs a number", text)
        text = self.bad("/accounts/save", dict(acct, fwd="1", forward_always_to="0770 090"), "/accounts")
        self.assertIn("not a number or an address", text)
        self.assertEqual(p.get("sip3", "forward_always_to"), "07700900123")
        # to the account itself: a loop
        for me in ("4004", "sip:4004@pbx.example.org", "4004@PBX.example.org"):
            text = self.bad("/accounts/save", dict(acct, fwd="1", forward_busy="on", forward_busy_to=me), "/accounts")
            self.assertIn("Busy forwarding is to this account", text)
        self.assertEqual(p.get("sip3", "forward_busy_to"), "2002")
        self.ok("/accounts/save", dict(acct, fwd="1", forward_busy_to="40041"), "/accounts")
        self.ok("/accounts/save", dict(acct, fwd="1"), "/accounts")
        self.assertEqual(p.get("sip3", "forward_always"), "off")

        # a custom sound: 44.1 kHz stereo 16-bit, 1 kHz, 1.5 s, quiet
        def wav(rate, ch, width, secs, hz=1000, level=0.25):
            out = io.BytesIO()
            with wave.open(out, "wb") as w:
                w.setnchannels(ch); w.setsampwidth(width); w.setframerate(rate)
                n = int(rate * secs)
                full = (1 << (8 * width - 1)) - 1
                frames = []
                for i in range(n):
                    v = int(full * level * math.sin(2 * math.pi * hz * i / rate))
                    if width == 1:
                        frames.append(struct.pack("<B", v + 128) * ch)
                    elif width == 3:
                        frames.append(struct.pack("<i", v)[:3] * ch)
                    else:
                        frames.append(struct.pack("<h" if width == 2 else "<i", v) * ch)
                w.writeframes(b"".join(frames))
            return out.getvalue()

        def stored():
            with open(os.path.join(p.state, "ringtones", "sip3.s16"), "rb") as f:
                d = f.read()
            return list(struct.unpack("<%dh" % (len(d) // 2), d))

        def amp(x, hz):
            w = 2 * math.pi * hz / 16000
            return 2 * math.hypot(sum(v * math.cos(w * i) for i, v in enumerate(x)), sum(v * math.sin(w * i) for i, v in enumerate(x))) / len(x)

        r = b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "bell.wav", wav(44100, 2, 2, 1.5))
        self.assertEqual(r.status, 303)
        bad, text = b.flash("/accounts")
        self.assertIs(bad, False, text)
        self.assertEqual(text, "Ringtone saved.")
        x = stored()
        self.assertEqual(len(x), 24000)                     # 1.5 s at 16 kHz
        self.assertTrue(15900 <= max(abs(v) for v in x) <= 16000)   # brought to the built-in ringtones' level
        self.assertGreater(amp(x[4000:8000], 1000), 15500)
        self.assertLess(amp(x[4000:8000], 3000), 50)        # clean: no images from the resampling
        self.assertLess(abs(x[0]) + abs(x[-1]), 20)         # faded in and out
        self.assertEqual(p.get("sip3", "ringtone"), "custom")
        self.assertIn("<option value='custom' selected>Custom</option>", b.get("/accounts").body)
        # other formats: 8 kHz 8-bit mono, 48 kHz 24-bit, 16 kHz as it is; too long is cut to 10 s
        for rate, ch, width, secs in ((8000, 1, 1, 1.0), (48000, 1, 3, 0.5), (16000, 1, 2, 0.5)):
            r = b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "x.wav", wav(rate, ch, width, secs))
            self.assertIs(b.flash("/accounts")[0], False, (rate, ch, width))
            self.assertEqual(len(stored()), int(16000 * secs))
            self.assertGreater(amp(stored()[2000:6000], 1000), 15000, (rate, width))
        r = b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "long.wav", wav(16000, 1, 2, 14))
        self.assertEqual(b.flash("/accounts"), (False, "Ringtone saved, cut to 10 s."))
        self.assertEqual(len(stored()), 160000)
        # WAVE_FORMAT_EXTENSIBLE: its subformat counts, but only from a fmt chunk long enough to hold it
        def extensible(fmt_size):
            pcm = struct.pack("<8000h", *[int(8000 * math.sin(2 * math.pi * 1000 * i / 16000)) for i in range(8000)])
            fmt = struct.pack("<HHIIHHHHI", 0xfffe, 1, 16000, 32000, 2, 16, 22, 16, 4) + struct.pack("<H", 1) + bytes(14)
            fmt = fmt[:fmt_size]
            body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(pcm)) + pcm
            return b"RIFF" + struct.pack("<I", len(body)) + body
        b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "x.wav", extensible(40))
        self.assertIs(b.flash("/accounts")[0], False)
        self.assertEqual(len(stored()), 8000)
        b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "x.wav", extensible(18))
        self.assertEqual(b.flash("/accounts"), (True, "Ringtone not saved: WAV must be PCM or 32-bit float."))
        # refusals: not a WAV, silence, an unknown format
        for content, why in ((b"ID3 not a wav at all", "not a WAV file"), (wav(16000, 1, 2, 0.5, level=0), "the sound is silent")):
            b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "x.wav", content)
            self.assertEqual(b.flash("/accounts"), (True, "Ringtone not saved: %s." % why))
        self.assertEqual(len(stored()), 8000)
        # ten seconds of CD-quality stereo fits; over 2 MB is refused with a message on the page
        b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "cd.wav", wav(44100, 2, 2, 10, hz=440))
        self.assertEqual(b.flash("/accounts"), (False, "Ringtone saved."))
        self.assertEqual(len(stored()), 160000)
        r = b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "big.wav", wav(44100, 2, 2, 12))
        self.assertEqual(r.status, 303)
        self.assertEqual(b.flash("/accounts"), (True, "Ringtone not saved: the file is over 2 MB."))
        # removed: back to Standard
        self.ok("/accounts/ringtone-remove", {"n": "3"}, "/accounts")
        self.assertFalse(os.path.exists(os.path.join(p.state, "ringtones", "sip3.s16")))
        self.assertEqual(p.get("sip3", "ringtone"), "standard")
        # removing the account takes its sound too
        b.upload_bytes("/accounts/ringtone", {"n": "3"}, "sound", "x.wav", wav(16000, 1, 2, 0.5))
        self.ok("/accounts/remove", {"n": "3", "sure": "yes"}, "/accounts")
        self.assertFalse(os.path.exists(os.path.join(p.state, "ringtones", "sip3.s16")))

    def test_13_account_interop(self):
        # an account's Advanced part: session timer and 100rel, both off by default (issue #77)
        b, p = self.b, self.p
        base = {"n": "3", "user": "4004", "domain": "pbx.example.org", "transport": "udp", "enabled": "on"}
        self.ok("/accounts/save", dict(base, session_timer="off", **{"100rel": "off"}), "/accounts")
        self.assertIsNone(p.get("sip3", "session_timer"))          # the defaults are not written
        self.assertIsNone(p.get("sip3", "100rel"))
        page = b.get("/accounts").body
        self.assertIn("<span>Session timer</span>", page)
        self.assertIn("<option value='off' selected>Off</option><option value='300'>5 min</option>", page)
        self.assertNotIn("value='90'", page)
        self.assertNotIn("value='required'", page)
        self.assertIn("<details class='sub'><summary>Advanced</summary>", page)   # closed while all is usual
        self.ok("/accounts/save", dict(base, session_timer="1800", **{"100rel": "on"}), "/accounts")
        self.assertEqual(p.get("sip3", "session_timer"), "1800")
        self.assertEqual(p.get("sip3", "100rel"), "on")
        page = b.get("/accounts").body
        self.assertIn("<option value='1800' selected>30 min</option>", page)
        self.assertIn("<option value='on' selected>On</option>", page)
        self.assertIn("<details class='sub' open><summary>Advanced</summary>", page)
        # values not on the list are refused and the stored ones kept, as is a form without the part
        self.ok("/accounts/save", dict(base, session_timer="5", **{"100rel": "maybe"}), "/accounts")
        self.ok("/accounts/save", base, "/accounts")
        self.assertEqual(p.get("sip3", "session_timer"), "1800")
        self.assertEqual(p.get("sip3", "100rel"), "on")
        # set by hand in the file: shown, and kept by a save that leaves them as they are
        p.set("sip3", "session_timer", "1200")
        p.set("sip3", "100rel", "required")
        page = b.get("/accounts").body
        self.assertIn("<option value='1200' selected>1200 s</option>", page)
        self.assertIn("<option value='required' selected>Required</option>", page)
        self.ok("/accounts/save", dict(base, session_timer="1200", **{"100rel": "required"}), "/accounts")
        self.assertEqual(p.get("sip3", "session_timer"), "1200")
        self.assertEqual(p.get("sip3", "100rel"), "required")
        self.ok("/accounts/save", dict(base, session_timer="off", **{"100rel": "off"}), "/accounts")
        self.assertIsNone(p.get("sip3", "session_timer"))
        self.assertIsNone(p.get("sip3", "100rel"))
        self.ok("/accounts/remove", {"n": "3", "sure": "yes"}, "/accounts")

    def test_14_dnd_and_forwarding(self):
        # do not disturb: the key the phone's switch writes, read back both ways
        b, p = self.b, self.p
        page = b.get("/accounts").body
        self.assertIn("<h2>Do not disturb</h2><span class='pill '>Off</span>", page)
        self.assertNotIn("Do not disturb", b.get("/").body)
        self.assertEqual(self.ok("/accounts/dnd", {"to": "on"}, "/accounts"), "Do not disturb on.")
        self.assertEqual(p.get("phone", "dnd"), "on")
        self.assertIn("<h2>Do not disturb</h2><span class='pill warn'>On</span>", b.get("/accounts").body)
        self.assertIn("<span class='pill warn'>Do not disturb</span>", b.get("/").body)
        self.assertIn("name='to' value='off'><div class='actions'><button type='submit'>Turn off", b.get("/accounts").body)
        p.set("phone", "dnd", "off")     # as the phone's Right key leaves it
        self.assertIn("<span class='pill '>Off</span>", b.get("/accounts").body)
        self.ok("/accounts/dnd", {"to": "off"}, "/accounts")
        self.assertEqual(p.get("phone", "dnd"), "off")
        self.assertEqual(b.post("/accounts/dnd", {"to": "on"}, csrf=False).status, 403)
        self.assertEqual(p.get("phone", "dnd"), "off")
        # forwarding every call, as the phone's FWD reads it: on, somewhere to go, not the account itself
        base = {"n": "5", "user": "1005", "domain": "pbx.example.org", "transport": "udp", "enabled": "on", "fwd": "1"}
        pill = "<span class='pill warn'>Forwarding</span>"
        self.ok("/accounts/save", dict(base, forward_always="on", forward_always_to="1009"), "/accounts")
        self.assertIn("<span class='pill good'>On</span>" + pill + "</summary>", b.get("/accounts").body)
        self.assertNotIn("</span><span class='sum dim'>Not set", b.get("/accounts").body)
        self.assertRegex(b.get("/").body, r"<p>1005 +" + pill)
        p.set("sip5", "forward_always_to", "1005@pbx.example.org")   # by hand: the page refuses it, and the phone ignores it
        self.assertNotIn(pill, b.get("/").body)
        self.ok("/accounts/save", dict(base, forward_busy="on", forward_busy_to="1009"), "/accounts")
        self.assertNotIn(pill, b.get("/").body)
        self.ok("/accounts/save", dict(base, forward_always="on", forward_always_to="1009", enabled=""), "/accounts")
        self.assertNotIn(pill, b.get("/").body)
        self.ok("/accounts/remove", {"n": "5", "sure": "yes"}, "/accounts")

    def test_15_srtp(self):
        # an account's SRTP, under its Advanced: off by default and not written (issue #78)
        b, p = self.b, self.p
        base = {"n": "3", "user": "4004", "domain": "pbx.example.org", "transport": "tls", "enabled": "on"}
        self.ok("/accounts/save", dict(base, srtp="off"), "/accounts")
        self.assertIsNone(p.get("sip3", "srtp"))
        page = b.get("/accounts").body
        self.assertIn("<span>SRTP</span><select name='srtp'><option value='off' selected>Off</option><option value='optional'>Optional</option>"
                      "<option value='compulsory'>Compulsory</option><option value='dtls'>DTLS-SRTP</option></select>", page)
        self.assertIn("<details class='sub'><summary>Advanced</summary>", page)
        for v in ("optional", "compulsory", "dtls"):
            self.ok("/accounts/save", dict(base, srtp=v), "/accounts")
            self.assertEqual(p.get("sip3", "srtp"), v)
        page = b.get("/accounts").body
        self.assertIn("<option value='dtls' selected>DTLS-SRTP</option>", page)
        self.assertIn("<details class='sub' open><summary>Advanced</summary>", page)
        # not on the list: refused, the stored one kept; so is a form without it
        self.ok("/accounts/save", dict(base, srtp="sdes;x=1"), "/accounts")
        self.ok("/accounts/save", base, "/accounts")
        self.assertEqual(p.get("sip3", "srtp"), "dtls")
        # the phone's own setting, written there, is what the page shows
        p.set("sip3", "srtp", "compulsory")
        self.assertIn("<option value='compulsory' selected>Compulsory</option>", b.get("/accounts").body)
        self.ok("/accounts/save", dict(base, srtp="off"), "/accounts")
        self.assertIsNone(p.get("sip3", "srtp"))
        self.ok("/accounts/remove", {"n": "3", "sure": "yes"}, "/accounts")

    def test_15_quantum_safe_only(self):
        # Quantum-safe only, under the account's Advanced: off by default and not written; its levels, each
        # with the one before (docs/sip.md#quantum-safe, docs/e2e.md)
        b, p = self.b, self.p
        base = {"n": "3", "user": "4004", "domain": "pbx.example.org", "transport": "tls", "enabled": "on"}
        adv = dict(base, adv="1", register_seconds="", dtmf="rfc2833", codec_order="opus,g722,pcmu,pcma",
                   codec_opus="on", codec_g722="on", codec_pcmu="on", codec_pcma="on", keepalive="on")
        self.ok("/accounts/save", adv, "/accounts")
        self.assertIsNone(p.get("sip3", "quantum_safe_only"))
        page = b.get("/accounts").body
        self.assertIn("<span>Quantum-safe only</span><select name='quantum_safe_only'><option value='off' selected>Off</option>"
                      "<option value='on'>To server</option><option value='e2e'>End to end</option>"
                      "<option value='verified'>Verified</option></select>", page)
        self.assertNotIn("<details class='sub' open>", page)
        for v, shown in (("on", "To server"), ("e2e", "End to end"), ("verified", "Verified")):
            self.ok("/accounts/save", dict(adv, quantum_safe_only=v), "/accounts")
            self.assertEqual(p.get("sip3", "quantum_safe_only"), v)
            page = b.get("/accounts").body
            self.assertIn("<option value='%s' selected>%s</option>" % (v, shown), page)
            self.assertIn("<details class='sub' open><summary>Advanced</summary>", page)
        # a form without the Advanced part leaves it alone; one with it set to Off turns it off
        self.ok("/accounts/save", base, "/accounts")
        self.assertEqual(p.get("sip3", "quantum_safe_only"), "verified")
        self.ok("/accounts/save", dict(adv, quantum_safe_only="off"), "/accounts")
        self.assertIsNone(p.get("sip3", "quantum_safe_only"))
        # a value the page does not know is not written
        self.ok("/accounts/save", dict(adv, quantum_safe_only="always"), "/accounts")
        self.assertIsNone(p.get("sip3", "quantum_safe_only"))
        # the phone's own choice, written there, is what the page shows
        p.set("sip3", "quantum_safe_only", "e2e")
        self.assertIn("<option value='e2e' selected>End to end</option>", b.get("/accounts").body)
        p.set("sip3", "quantum_safe_only", "off")
        self.assertIn("<option value='off' selected>Off</option>", b.get("/accounts").body)
        self.ok("/accounts/remove", {"n": "3", "sure": "yes"}, "/accounts")

    def test_17_account_names(self):
        # an account with no Account name is called by its domain, as on the phone (shell/names.c)
        b, p = self.b, self.p
        self.ok("/accounts/save", {"n": "7", "user": "Xq7rT2mLp9", "domain": "edge2-tls.prod.example.net", "transport": "tls", "enabled": "on"}, "/accounts")
        self.ok("/accounts/save", {"n": "8", "user": "Bv3kW8nQz1", "domain": "sip.example.net", "transport": "tls", "enabled": "on"}, "/accounts")
        home, page = b.get("/").body, b.get("/accounts").body
        for name in ("example.net (mLp9)", "example.net (nQz1)"):
            self.assertIn("<p>" + name, home)
            self.assertIn("<span class='sum'>" + name + "</span>", page)
            self.assertRegex(page, "<option value='[78]'>[78]: " + re.escape(name) + "</option>")
        self.assertNotIn("edge2-tls", home)
        # the Account name wins, and the other no longer needs its user
        p.set("sip8", "label", "Home")
        # the call list names the account as it is now, read for that page
        with open(os.path.join(p.state, "history"), "w") as f:
            f.write("%d|o|5|1002||8\n" % int(time.time()))
        self.assertIn("<td>Home</td>", b.get("/history").body)
        os.remove(os.path.join(p.state, "history"))
        home = b.get("/").body
        self.assertIn("<p>Home", home)
        self.assertIn("<p>example.net<", home)
        for n in ("7", "8"):
            self.ok("/accounts/remove", {"n": n, "sure": "yes"}, "/accounts")

    def test_16_certificates(self):
        # root certificates for SIP over TLS: added, listed, removed; hostile files refused and nothing kept (issue #78)
        b, p = self.b, self.p
        d = os.path.join(p.config, "certs")
        def readb(path):
            with open(path, "rb") as f:
                return f.read()
        root, expired, leaf = (readb(os.path.join(CERTS, n)) for n in ("test-root.pem", "expired-root.pem", "test-server.pem"))

        def add(content, name="ca.pem"):
            r = b.upload_bytes("/accounts/cert", {}, "cert", name, content)
            self.assertEqual(r.status, 303, r.body)
            return b.flash("/accounts")

        def kept():
            return sorted(os.listdir(d)) if os.path.isdir(d) else []

        page = b.get("/accounts").body
        self.assertIn("<h3>Certificates</h3><p class='dim'>None</p>", page)
        self.assertIn("name='cert' accept=", page)
        before = len(p.applied_list())
        # the same one twice in the file: kept once
        self.assertEqual(add(b"Some text first\n" + root + root), (False, "Added: T48 Test Root."))
        self.assertEqual(len(kept()), 1)
        self.assertEqual(p.applied_list()[before:], ["sip"])          # baresip reads them at start
        stored = readb(os.path.join(d, kept()[0]))
        self.assertTrue(stored.startswith(b"-----BEGIN CERTIFICATE-----\n") and b"Some text" not in stored)
        self.assertEqual(stored.replace(b"\n", b""), root.replace(b"\n", b""))   # the same certificate, written out again
        self.assertEqual(add(root), (False, "Already added."))
        page = b.get("/accounts").body
        self.assertIn("<tr><td>T48 Test Root<br><span class='dim small'>Issued by T48 Test Root</span></td><td><span class='dim'>Expires 2036-11-23</span></td>", page)
        self.assertIn("<details class='card' id='advanced' open>", page)
        # DER, and one that has expired (kept, and shown as such)
        der = subprocess.run(["base64", "-d"], input=b"".join(l for l in expired.splitlines(True) if not l.startswith(b"-----")),
                             capture_output=True).stdout
        self.assertEqual(add(der, "old.cer"), (False, "Added: Old Test Root."))
        self.assertIn("<td><span class='pill bad'>Expired 2020-02-01</span></td>", b.get("/accounts").body)
        self.assertEqual(len(kept()), 2)
        # refused, and nothing new kept
        for content, why in (
                (b"", "no file"),
                (b"hello", "No certificate in file"),
                (root + b"-----BEGIN PRIVATE KEY-----\nMIGHAgEA\n-----END PRIVATE KEY-----\n", "File holds a private key; not added"),
                (b"-----BEGIN RSA PRIVATE KEY-----\nMIIE\n-----END RSA PRIVATE KEY-----\n", "File holds a private key; not added"),
                (leaf, "sip.test is issued by T48 Test Root, not a root"),
                (root[:200], "Malformed PEM"),
                (root.replace(b"MIIB", b"M!IB"), "Malformed PEM"),
                (root.replace(b"MIIBxjCC", b"MIIBxzCC"), "Not a certificate"),
                (b"-----BEGIN CERTIFICATE-----\n" + b"A" * 70000 + b"\n-----END CERTIFICATE-----\n", "File too large"),
                (b"\x30\x84\xff\xff\xff\xff" + b"\0" * 64, "Not a certificate"),
                (b"-----BEGIN " + b"X" * 300, "Malformed PEM"),
                (root * 17, "Too many certificates in file")):
            bad, text = add(content)
            self.assertEqual((bad, text), (True, "Certificate not added: %s." % why), content[:40])
        self.assertEqual(len(kept()), 2)
        for f in kept():
            self.assertNotIn(b"PRIVATE", readb(os.path.join(d, f)))
        # remove: by its id only
        cid = kept()[0][:-4]
        self.assertEqual(self.bad("/accounts/cert-remove", {"id": "../../config/sip"}, "/accounts"), "Certificate not found.")
        self.assertEqual(self.bad("/accounts/cert-remove", {"id": "../sip"}, "/accounts"), "Certificate not found.")
        self.assertEqual(self.ok("/accounts/cert-remove", {"id": cid}, "/accounts"), "Certificate removed.")
        self.assertEqual(len(kept()), 1)
        self.assertEqual(b.post("/accounts/cert-remove", {"id": kept()[0][:-4]}, csrf=False).status, 403)
        self.assertEqual(len(kept()), 1)
        # names come from the file: shown as text, never as markup; at most 16 kept
        if shutil.which("openssl"):
            tmp = tempfile.mkdtemp()
            try:
                def make(cn):
                    k, c = os.path.join(tmp, "k"), os.path.join(tmp, "c")
                    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                                    "-keyout", k, "-out", c, "-days", "2", "-subj", "/CN=" + cn.replace("/", "\\/")], check=True, capture_output=True)
                    return readb(c)
                self.assertEqual(add(make("<script>x</script>")), (False, "Added: &lt;script&gt;x&lt;/script&gt;."))
                page = b.get("/accounts").body
                self.assertIn("<td>&lt;script&gt;x&lt;/script&gt;<br>", page)
                self.assertNotIn("<script>x", page)
                many = b"".join(make("Root %d" % i) for i in range(14))
                self.assertEqual(add(many), (False, "14 certificates added."))
                self.assertEqual(len(kept()), 16)
                self.assertNotIn("name='cert' accept=", b.get("/accounts").body)   # full: no form to add more
                self.assertEqual(add(make("One more")), (True, "Certificate not added: 16 certificates at most."))
                self.assertEqual(len(kept()), 16)
            finally:
                shutil.rmtree(tmp)
        for f in kept():
            self.ok("/accounts/cert-remove", {"id": f[:-4]}, "/accounts")
        self.assertEqual(kept(), [])
        self.assertIn("<h3>Certificates</h3><p class='dim'>None</p>", b.get("/accounts").body)

    def test_20_network(self):
        b, p = self.b, self.p
        before = len(p.applied_list())
        self.bad("/network", {"mode": "static", "address": "10.0.0.300", "netmask": "255.255.255.0"}, "/network")
        self.bad("/network", {"mode": "static", "address": "", "netmask": "255.255.255.0"}, "/network")
        self.bad("/network", {"mode": "static", "address": "10.0.0.5", "netmask": "255.255.255.0", "gateway": "router"}, "/network")
        self.assertIsNone(p.get("network", "mode"))
        self.ok("/network", {"mode": "static", "address": "10.0.0.5", "netmask": "255.255.255.0", "gateway": "10.0.0.1", "dns": "10.0.0.1"}, "/network")
        self.assertEqual([p.get("network", k) for k in ("mode", "address", "netmask", "gateway", "dns")],
                         ["static", "10.0.0.5", "255.255.255.0", "10.0.0.1", "10.0.0.1"])
        self.ok("/network", {"mode": "dhcp", "address": "10.0.0.5", "netmask": "255.255.255.0", "gateway": "10.0.0.1", "dns": ""}, "/network")
        self.assertEqual(p.get("network", "mode"), "dhcp")
        # applied a moment later, so the answer got back first
        time.sleep(2.6)
        self.assertEqual(p.applied_list()[before:].count("network"), 2)

    def test_30_time(self):
        p = self.p
        self.ok("/time", {"zone": "Europe/Berlin", "custom": ""}, "/time")
        self.assertEqual(p.get("system", "timezone"), "Europe/Berlin")
        self.assertIn("<option selected>Europe/Berlin</option>", self.b.get("/time").body)
        self.ok("/time", {"zone": "other", "custom": "XYZ-3"}, "/time")
        self.assertEqual(p.get("system", "timezone"), "XYZ-3")
        self.bad("/time", {"zone": "other", "custom": ""}, "/time")
        self.bad("/time", {"zone": "other", "custom": "not a zone"}, "/time")
        self.assertEqual(p.get("system", "timezone"), "XYZ-3")
        self.ok("/time", {"zone": "Europe/London"}, "/time")

    def test_40_sound_and_screen(self):
        p = self.p
        self.ok("/sound", {"ringer": "3", "handset": "9", "speaker": "12", "headset": "0", "apps": "7"}, "/sound")
        self.assertEqual([p.get("audio", k) for k in ("ringer", "handset", "speaker", "headset", "apps")], ["3", "9", "12", "0", "7"])
        self.bad("/sound", {"ringer": "16", "handset": "9", "speaker": "12", "headset": "0", "apps": "7"}, "/sound")
        self.bad("/sound", {"ringer": "loud", "handset": "9", "speaker": "12", "headset": "0", "apps": "7"}, "/sound")
        self.assertEqual(p.get("audio", "ringer"), "3")
        self.ok("/screen", {"brightness": "4", "dim_seconds": "60", "off_seconds": "0"}, "/sound")
        self.assertEqual([p.get("screen", k) for k in ("brightness", "dim_seconds", "off_seconds")], ["4", "60", "0"])
        self.bad("/screen", {"brightness": "0", "dim_seconds": "60", "off_seconds": "0"}, "/sound")
        self.bad("/screen", {"brightness": "4", "dim_seconds": "-1", "off_seconds": "0"}, "/sound")
        self.assertEqual(p.get("screen", "brightness"), "4")
        page = self.b.get("/sound").body
        self.assertIn("name='ringer' min='0' max='15' value='3'", page)
        # the loudspeaker's limit (issue #58): Standard until set, with the warning about the supply
        self.assertIn("<option value='standard' selected>Standard</option>", page)
        self.assertIn("1.5 A or more", page)
        self.ok("/sound", {"ringer": "3", "handset": "9", "speaker": "12", "headset": "0", "apps": "7", "speaker_limit": "lift6"}, "/sound")
        self.assertEqual(p.get("audio", "speaker_limit"), "lift6")
        self.assertIn("<option value='lift6' selected>+6 dB</option>", self.b.get("/sound").body)
        self.bad("/sound", {"ringer": "3", "handset": "9", "speaker": "12", "headset": "0", "apps": "7", "speaker_limit": "lift12"}, "/sound")
        self.assertEqual(p.get("audio", "speaker_limit"), "lift6")
        # a form from before it leaves it as it is
        self.ok("/sound", {"ringer": "3", "handset": "9", "speaker": "12", "headset": "0", "apps": "7"}, "/sound")
        self.assertEqual(p.get("audio", "speaker_limit"), "lift6")

    def test_41_theme(self):
        p, b = self.p, self.b
        # Switchboard until told otherwise, and the page says which in <html>
        page = b.get("/sound").body
        self.assertIn("<html lang='en' data-theme='switchboard'>", page)
        self.assertIn("value='switchboard' checked", page)
        for name in ("directory", "twotone", "switchboard"):
            self.ok("/theme", {"theme": name}, "/sound")
            self.assertEqual(p.get("screen", "theme"), name)
            for path in ("/sound", "/", "/accounts"):
                self.assertIn("<html lang='en' data-theme='%s'>" % name, b.get(path).body, path)
            self.assertIn("value='%s' checked" % name, b.get("/sound").body)
        self.bad("/theme", {"theme": "plaid"}, "/sound")
        self.bad("/theme", {}, "/sound")
        self.assertEqual(p.get("screen", "theme"), "switchboard")
        # set at the phone (or by hand): the next page wears it; a name that is no theme is Switchboard
        p.set("screen", "theme", "twotone")
        self.assertIn("data-theme='twotone'", b.get("/").body)
        p.set("screen", "theme", "plaid")
        self.assertIn("data-theme='switchboard'", b.get("/").body)
        p.set("screen", "theme", "switchboard")
        # a stranger's pages wear it too, and get the style sheet and fonts without pairing
        p.set("screen", "theme", "directory")
        s = Browser(p)
        self.assertIn("data-theme='directory'", s.get("/").body)
        css = s.get("/style.css")
        self.assertEqual(css.status, 200)
        for name in ("switchboard", "directory", "twotone"):
            self.assertIn("[data-theme=%s]" % name, css.body)
        for family in ("b612", "plex", "figtree"):
            for weight in ("regular", "bold"):
                path = "/fonts/%s-%s.woff2" % (family, weight)
                self.assertIn(path, css.body)
                r = s.get(path)
                self.assertEqual((r.status, r.getheader("Content-Type")), (200, "font/woff2"), path)
                self.assertEqual(r.raw[:4], b"wOF2", path)
        self.assertEqual(s.get("/fonts/none.woff2").status, 404)
        self.assertEqual(s.get("/fonts/../style.css").status, 404)
        p.set("screen", "theme", "switchboard")

    def contacts(self):
        path = os.path.join(self.p.state, "contacts")
        return read(path).splitlines() if os.path.exists(path) else []

    def test_50_contacts(self):
        b = self.b
        self.ok("/contacts/save", {"name": "Zoe", "number": "+44 118 496 0001"}, "/contacts")
        self.ok("/contacts/save", {"name": "alice <b>", "number": "1002"}, "/contacts")
        self.assertEqual(self.contacts(), ["alice <b>|1002", "Zoe|+441184960001"])
        page = b.get("/contacts").body
        self.assertIn("alice &lt;b&gt;", page)
        self.assertNotIn("alice <b>", page)
        self.bad("/contacts/save", {"name": "", "number": "1"}, "/contacts")
        self.bad("/contacts/save", {"name": "Nobody", "number": ""}, "/contacts")
        # change one, found by what it was
        self.assertIn("value='Zoe'", b.get("/contacts?edit=1").body)
        self.ok("/contacts/save", {"was_name": "Zoe", "was_number": "+441184960001", "name": "Zoe W", "number": "1003"}, "/contacts")
        self.assertEqual(self.contacts(), ["alice <b>|1002", "Zoe W|1003"])
        self.bad("/contacts/delete", {"name": "Zoe", "number": "1003"}, "/contacts")
        self.ok("/contacts/delete", {"name": "alice <b>", "number": "1002"}, "/contacts")
        self.assertEqual(self.contacts(), ["Zoe W|1003"])
        # a name with the file's own separator in it cannot break the file
        self.ok("/contacts/save", {"name": "a|b", "number": "5|6"}, "/contacts")
        self.assertIn("a b|5-6", self.contacts())
        self.ok("/contacts/delete", {"name": "a b", "number": "5-6"}, "/contacts")

    def test_51_contacts_import_export(self):
        b = self.b
        csv = 'name,number\r\nBob,1004\r\n"Smith, Carol","+44 20 7946 0000"\r\n"Dee ""D"" Jones",1006\r\nNo number,\r\nZoe W,1003\r\n'
        self.assertEqual(b.upload("/contacts/import", {}, "list.csv", csv).status, 303)
        bad, text = b.flash("/contacts")
        self.assertFalse(bad)
        self.assertIn("3 contacts added", text)
        self.assertEqual(self.contacts(), ['Bob|1004', 'Dee "D" Jones|1006', "Smith, Carol|+442079460000", "Zoe W|1003"])
        vcf = ("BEGIN:VCARD\r\nVERSION:3.0\r\nN:Fox;Erin;;;\r\nFN:Erin Fox\r\nTEL;TYPE=CELL:07700 900123\r\nitem1.TEL;type=WORK:1010\r\nEND:VCARD\r\n"
               "BEGIN:VCARD\r\nVERSION:2.1\r\nN:Gray;Finn\r\nTEL:1011\r\nEND:VCARD\r\n")
        self.assertEqual(b.upload("/contacts/import", {}, "phone.vcf", vcf).status, 303)
        self.assertIn("3 contacts added", b.flash("/contacts")[1])
        self.assertIn("Erin Fox|07700900123", self.contacts())
        self.assertIn("Erin Fox|1010", self.contacts())
        self.assertIn("Gray Finn|1011", self.contacts())
        # out as CSV and vCard, and each back in again gives the same list
        before = self.contacts()
        r = b.get("/contacts/export.csv")
        self.assertIn("attachment", r.getheader("Content-Disposition"))
        self.assertIn('"Smith, Carol","+442079460000"', r.body)
        out_csv, out_vcf = r.body, b.get("/contacts/export.vcf").body
        self.assertIn("FN:Smith\\, Carol", out_vcf)
        for name, text in (("back.csv", out_csv), ("back.vcf", out_vcf)):
            self.assertEqual(b.upload("/contacts/import", {"replace": "yes"}, name, text).status, 303)
            self.assertFalse(b.flash("/contacts")[0])
            self.assertEqual(self.contacts(), before)
        # not a list at all
        self.assertEqual(b.upload("/contacts/import", {}, "junk.bin", "\x7fELF junk").status, 303)
        self.assertTrue(b.flash("/contacts")[0])
        self.assertEqual(self.contacts(), before)

    def test_60_history(self):
        b, p = self.b, self.p
        now = int(time.time())
        with open(os.path.join(p.state, "history"), "w") as f:
            f.write("seen %d\n%d|o|65|1003|Zoe|1\n%d|m|0|07000000000|<i>Spam</i>|1\n%d|i|5|1004||1\n" % (now - 50, now - 300, now - 200, now - 100))
        page = b.get("/history").body
        self.assertIn("3 calls", page)
        self.assertIn("Zoe W", page)            # the contact list's name for the number, as on the phone
        self.assertIn("&lt;i&gt;Spam&lt;/i&gt;", page)
        self.assertIn("1:05", page)
        self.assertLess(page.index("1004"), page.index("07000000000"))   # newest first
        self.bad("/history/clear", {}, "/history")
        self.ok("/history/clear", {"sure": "yes"}, "/history")
        self.assertEqual(read(os.path.join(p.state, "history")), "seen %d\n" % (now - 50))
        self.assertIn("No calls", b.get("/history").body)

    def test_70_apps(self):
        b, p = self.b, self.p
        page = b.get("/apps").body
        self.assertIn("<h2>Clock</h2>", page)
        self.assertIn("Built in", page)
        self.assertIn("<h2>Demo</h2>", page)
        self.assertIn("Needs newer firmware", page)        # the feed's "future" app
        self.assertNotIn("value='future'", page)           # and no button for it
        self.assertIn("installed", self.ok("/apps/install", {"id": "demo"}, "/apps"))
        self.assertTrue(os.path.exists(os.path.join(p.installed, "demo", "manifest.json")))
        self.bad("/apps/install", {"id": "broken"}, "/apps")      # its checksum is wrong
        self.assertFalse(os.path.exists(os.path.join(p.installed, "broken")))
        self.assertEqual(b.post("/apps/install", {"id": "../../etc"}).status, 303)
        # its settings, from its manifest
        page = b.get("/apps").body
        self.assertIn("name='s_title' value='Demo'", page)
        self.ok("/apps/settings", {"id": "demo", "s_title": "Kitchen", "s_pin": "app-pin-4711"}, "/apps")
        self.assertEqual(p.get("apps/demo", "title"), "Kitchen")
        self.assertEqual(p.get("apps/demo", "seconds"), "false")     # an unticked box
        self.assertEqual(p.get("apps/demo", "pin"), "app-pin-4711")
        page = b.get("/apps").body
        self.assertIn("value='Kitchen'", page)
        self.assertNotIn("4711", page)
        self.ok("/apps/settings", {"id": "demo", "s_title": "Kitchen", "s_seconds": "true", "s_pin": ""}, "/apps")
        self.assertEqual(p.get("apps/demo", "pin"), "app-pin-4711")
        self.assertEqual(p.get("apps/demo", "seconds"), "true")
        # an update from the second feed keeps them
        self.point(self.feed, 2)
        page = b.get("/apps").body
        self.assertIn("pill warn'>Update<", page)
        self.assertNotIn("/apps/update-all", page)     # one update: as on the phone, no Update all
        # the overview counts it, as the phone's home screen does (issue 80)
        self.assertIn("<h2>Apps</h2><p>3 installed</p><p><span class='pill warn'>1 update</span></p>", b.get("/").body)
        self.ok("/apps/update", {"id": "demo"}, "/apps")
        self.assertIn("Installed 1.1.0", b.get("/apps").body)
        self.assertIn("<h2>Apps</h2><p>3 installed</p></a>", b.get("/").body)
        self.assertEqual(p.get("apps/demo", "title"), "Kitchen")
        self.ok("/apps/settings", {"id": "demo", "defaults": "yes"}, "/apps")
        self.assertIsNone(p.get("apps/demo", "title"))
        self.ok("/apps/settings", {"id": "demo", "s_title": "Hall", "s_pin": "app-pin-4711"}, "/apps")
        # the clock is part of the firmware
        self.bad("/apps/remove", {"id": "clock"}, "/apps")
        self.ok("/apps/remove", {"id": "demo"}, "/apps")
        self.assertFalse(os.path.exists(os.path.join(p.installed, "demo")))
        self.assertIsNone(p.get("apps/demo", "title"))
        self.assertNotIn("4711", p.logtext())

    def test_71_update_all(self):
        b, p = self.b, self.p
        self.point(self.feed, 3)
        self.ok("/apps/install", {"id": "demo"}, "/apps")
        self.ok("/apps/install", {"id": "memo"}, "/apps")
        self.ok("/apps/settings", {"id": "memo", "s_title": "Shopping"}, "/apps")
        self.assertNotIn("/apps/update-all", b.get("/apps").body)
        self.point(self.feed, 4)
        page = b.get("/apps").body
        self.assertIn("<h2>2 updates</h2>", page)
        self.assertIn("action='/apps/update-all'", page)
        self.assertEqual(self.ok("/apps/update-all", {}, "/apps"), "2 apps updated.")
        page = b.get("/apps").body
        self.assertEqual(page.count("Installed 1.1.0"), 2)
        self.assertNotIn("/apps/update-all", page)
        self.assertEqual(p.get("apps/memo", "title"), "Shopping")
        self.assertEqual(self.ok("/apps/update-all", {}, "/apps"), "No updates.")
        self.assertEqual(b.post("/apps/update-all", {}, csrf=False).status, 403)
        for app in ("demo", "memo"):
            self.ok("/apps/remove", {"id": app}, "/apps")

    def test_72_app_categories(self):
        b = self.b
        # an old feed, no categories: one group, so no headings (issue 30)
        self.point(self.feed, 1)
        self.assertNotIn("class='group'", b.get("/apps").body)
        # feed 5: in the fixed order, each app under its own; one this firmware does not know is General
        self.point(self.feed, 5)
        page = b.get("/apps").body
        found = re.findall(r"<h2 class='group'>(\w+)</h2>|<div class='apphead'><h2>(\w+)</h2>", page)
        self.assertEqual([g or n for g, n in found],
                         ["General", "Clock", "Crasher", "Odd", "Games", "Blocks", "Radio", "Waves", "Tools", "Meter", "Notes"])
        # installed, notes keeps the feed's category (its manifest has none), and comes first in it
        self.ok("/apps/install", {"id": "notes"}, "/apps")
        page = b.get("/apps").body
        self.assertLess(page.index("<h2 class='group'>Tools</h2>"), page.index("<h2>Notes</h2>"))
        self.assertLess(page.index("<h2>Notes</h2>"), page.index("<h2>Meter</h2>"))
        self.ok("/apps/remove", {"id": "notes"}, "/apps")
        self.point(self.feed, 1)

    def test_73_feeds(self):
        # more than one feed (issue 81)
        b, p = self.b, self.p
        legacy = p.get("feed", "url")
        page = b.get("/apps").body
        self.assertIn("<h2>Feeds</h2>", page)
        self.assertIn("Apps from other feeds are not checked by this project.", page)
        # the old one feed setting is now the first added feed; the official one stays first, and has no Remove
        self.assertLess(page.index(OFFICIAL), page.index(legacy))
        self.assertEqual(page.count("action='/apps/feeds/remove'"), 1)
        self.assertIn("Source: feed", page)
        self.bad("/apps/feeds/add", {"url": "http://plain.example/index.json"}, "/apps")
        self.assertIn("already in the list", self.bad("/apps/feeds/add", {"url": legacy}, "/apps"))
        self.bad("/apps/feeds/remove", {"url": OFFICIAL}, "/apps")
        self.ok("/apps/feeds/remove", {"url": legacy}, "/apps")
        self.assertIsNone(p.get("feed", "url"))
        # a feed offering the built-in clock, newer: no update for it, and it is not named as having it
        hostile = "file://" + os.path.join(FEEDS, "hostile", "index.json")
        self.ok("/apps/feeds/add", {"url": hostile}, "/apps")
        page = b.get("/apps").body
        clock = page[page.index("<h2>Clock</h2>"):]
        clock = clock[:clock.index("<div class='card")] if "<div class='card" in clock else clock
        self.assertIn("Built in", clock)
        self.assertNotIn("Update", clock)
        self.assertNotIn("hostile", clock)
        self.assertNotIn("value='clock'><button class='primary'", page)
        self.bad("/apps/update", {"id": "clock"}, "/apps")
        self.assertFalse(os.path.exists(os.path.join(p.installed, "clock")))
        self.ok("/apps/feeds/remove", {"url": hostile}, "/apps")
        # two feeds that share apps, one that is not a feed, one that never answers
        club = self.point(os.path.join(p.dir, "radio-club"), 6)
        extras = self.point(os.path.join(p.dir, "extras"), 7)
        os.makedirs(os.path.join(p.dir, "slow"))
        os.mkfifo(os.path.join(p.dir, "slow", "index.json"))
        broken, slow = "file://" + os.path.join(FEEDS, "bad", "index.json"), "file://" + os.path.join(p.dir, "slow", "index.json")
        for u in (club, extras, broken, slow):
            self.assertEqual(self.ok("/apps/feeds/add", {"url": u}, "/apps"), "Feed added.")
        self.assertEqual([p.get("feed", "url%d" % n) for n in range(1, 5)], [club, extras, broken, slow])
        started = time.time()
        page = b.get("/apps").body
        self.assertLess(time.time() - started, 15)
        self.assertIn("<p class='flash bad'>bad: not an app feed</p>", page)
        self.assertIn("<p class='flash bad'>slow: download timed out</p>", page)
        # demo is in both: shown once, from the first, the other named
        self.assertEqual(page.count("<h2>Demo</h2>"), 1)
        demo = page[page.index("<h2>Demo</h2>"):]
        demo = demo[:demo.index("</p><div class='actions'>")]
        self.assertIn("In the feed 1.0.0", demo)
        self.assertIn("<span class='src'>Source: radio-club</span>. Also in extras", demo)
        self.assertIn("Source: extras", page[page.index("<h2>Lark</h2>"):])
        # the other feed that has it, offered too, as a testing feed would be; not for an app in one feed
        card = lambda name: page[page.index("<h2>%s</h2>" % name):page.find("<div class='card", page.index("<h2>%s</h2>" % name))]
        self.assertIn("name='from' value='extras'><button type='submit'>Install from extras</button>", card("Demo"))
        self.assertNotIn("Install from", card("Lark"))
        self.assertIn("installed", self.ok("/apps/install", {"id": "kite", "from": "extras"}, "/apps"))
        self.assertIn("kite " + extras + "\n", read(os.path.join(p.state, "app-sources")))
        self.assertIn('"version": "1.2.0"', read(os.path.join(p.installed, "kite", "manifest.json")))
        self.ok("/apps/remove", {"id": "kite"}, "/apps")    # the club's kite, with its HTML description, is checked below
        self.assertIn("no feed called nowhere", self.bad("/apps/install", {"id": "lark", "from": "nowhere"}, "/apps"))
        self.assertIn("no feed called a b", self.bad("/apps/install", {"id": "lark", "from": "a b"}, "/apps"))
        # installed from the feed that listed it; updates come from that feed only
        self.ok("/apps/install", {"id": "demo"}, "/apps")
        self.ok("/apps/install", {"id": "lark"}, "/apps")
        self.assertIn("demo " + club + "\n", read(os.path.join(p.state, "app-sources")))
        self.assertIn("lark " + extras + "\n", read(os.path.join(p.state, "app-sources")))
        self.assertNotIn("pill warn'>Update<", b.get("/apps").body)    # extras' demo 1.1.0 is not for it
        self.point(os.path.join(p.dir, "radio-club"), 8)
        self.point(os.path.join(p.dir, "extras"), 9)
        page = b.get("/apps").body
        self.assertEqual(page.count("pill warn'>Update<"), 2)
        self.assertIn("In the feed 1.2.0", page[page.index("<h2>Demo</h2>"):])
        # what a feed says is shown as text
        self.assertIn("Notes &lt;script&gt;alert(&#39;lark&#39;)&lt;/script&gt; &amp; more", page)
        self.assertNotIn("<script>alert", page)
        # the overview counts both, each from its own feed, as the daily check does
        self.assertIn("<span class='pill warn'>2 updates</span>", b.get("/").body)
        check = subprocess.run([os.path.join(SHELL_BUILD, "t48-app"), "--apps", p.installed + ":" + os.path.join(SHELL_BUILD, "apps"),
                                "--config", p.config, "--state", p.state, "check"], capture_output=True, text=True)
        self.assertEqual(check.stdout, "2 updates, 2 feeds not reached\n")
        self.assertEqual(self.ok("/apps/update-all", {}, "/apps"), "2 apps updated.")
        self.assertIn('"version": "1.2.0"', read(os.path.join(p.installed, "demo", "manifest.json")))
        self.assertIn('"version": "1.1.0"', read(os.path.join(p.installed, "lark", "manifest.json")))
        # a feed removed: its apps stay, and still say where they came from
        self.ok("/apps/feeds/remove", {"url": extras}, "/apps")
        self.assertEqual([p.get("feed", "url%d" % n) for n in range(1, 5)], [club, broken, slow, None])
        page = b.get("/apps").body
        self.assertIn("Source: extras", page[page.index("<h2>Lark</h2>"):])
        self.assertIn("lark: its feed was removed", self.bad("/apps/update", {"id": "lark"}, "/apps"))
        # a name for a feed, as the Testing feed would want: shown wherever its host was, checked,
        # and kept with its feed when one above it is removed
        self.assertEqual(page.count("action='/apps/feeds/name'"), 3)    # not for the official feed
        self.assertEqual(self.ok("/apps/feeds/name", {"url": broken, "name": "Broken"}, "/apps"), "Feed renamed.")
        self.assertEqual(p.get("feed", "name2"), "Broken")
        page = b.get("/apps").body
        self.assertIn("<p class='flash bad'>Broken: not an app feed</p>", page)
        self.assertIn("name='name' value='Broken'", page)
        for name in ("Official", "official-2", "two words", "a'b", "x" * 25):
            self.assertIn("Not renamed: the name must be", self.bad("/apps/feeds/name", {"url": broken, "name": name}, "/apps"))
        self.assertIn("another feed has that name", self.bad("/apps/feeds/name", {"url": slow, "name": "broken"}, "/apps"))
        self.assertIn("another feed has that name", self.bad("/apps/feeds/name", {"url": slow, "name": "radio-club"}, "/apps"))
        self.assertIn("not an added feed", self.bad("/apps/feeds/name", {"url": OFFICIAL, "name": "Mine"}, "/apps"))
        self.assertEqual(p.get("feed", "name2"), "Broken")
        self.ok("/apps/feeds/remove", {"url": club}, "/apps")
        self.assertEqual([p.get("feed", k) for k in ("url1", "name1", "url2", "name2")], [broken, "Broken", slow, None])
        self.assertEqual(self.ok("/apps/feeds/name", {"url": broken, "name": ""}, "/apps"), "Feed name taken away.")
        self.assertIsNone(p.get("feed", "name1"))
        self.assertIn("<p class='flash bad'>bad: not an app feed</p>", b.get("/apps").body)
        # named as it is added; a name that will not do adds nothing
        self.assertIn("Not added: the name must be", self.bad("/apps/feeds/add", {"url": club, "name": "Official"}, "/apps"))
        self.assertIsNone(p.get("feed", "url3"))
        self.assertEqual(self.ok("/apps/feeds/add", {"url": club, "name": "Club"}, "/apps"), "Feed added.")
        self.assertEqual([p.get("feed", "url3"), p.get("feed", "name3")], [club, "Club"])
        self.assertIn("Source: Club", b.get("/apps").body)    # demo, installed from it before
        # eight at most, the official one among them
        for n in range(4):
            self.ok("/apps/feeds/add", {"url": "file:///nowhere/%d/index.json" % n}, "/apps")
        self.assertIn("8 feeds", self.bad("/apps/feeds/add", {"url": "file:///nowhere/9/index.json"}, "/apps"))
        page = b.get("/apps").body
        self.assertIn("8 feeds, the most there can be.", page)
        self.assertNotIn("action='/apps/feeds/add'", page)
        for n in range(1, 8):
            self.ok("/apps/feeds/remove", {"url": p.get("feed", "url1")}, "/apps")
        self.assertNotIn("url", read(os.path.join(p.config, "feed")).replace("\n", ""))
        self.assertNotIn("name", read(os.path.join(p.config, "feed")))
        for app in ("demo", "lark"):
            self.ok("/apps/remove", {"id": app}, "/apps")
        self.assertEqual(read(os.path.join(p.state, "app-sources")), "")
        p.set("feed", "url", legacy)

    def keys(self):
        path = os.path.join(self.p.keep, "ssh", "authorized_keys")
        return read(path).splitlines() if os.path.exists(path) else []

    def test_74_app_files(self):
        """the files an app's manifest offers: upload, download, and the limits"""
        b, p = self.b, self.p
        d = os.path.join(p.installed, "filer")
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "manifest.json"), "w") as f:
            f.write("""{"id": "filer", "name": "Filer", "version": "1.0.0", "api": 1, "exec": "filer",
                       "files": [{"name": "plug.json", "label": "Code plug", "max": 2048},
                                 {"name": "big.bin", "max": 99999999},
                                 {"name": "../escape", "label": "Escape"},
                                 {"name": ".hidden"}, {"name": "plug.json", "label": "Again"}]}""")
        open(os.path.join(d, "filer"), "w").close()
        r = b.get("/apps")
        self.assertIn("<b>Code plug</b>", r.body)
        self.assertIn("Not there yet", r.body)
        self.assertIn("Up to 2 KB.", r.body)
        self.assertIn("Up to 1024 KB.", r.body)   # big.bin: no more than the firmware allows
        for left_out in ("Escape", ".hidden", "Again"):
            self.assertNotIn(left_out, r.body)
        path = os.path.join(p.dir, "appdata", "filer", "plug.json")

        def upload(name, content):
            r = b.upload_bytes("/apps/file", {"id": "filer", "name": name}, "file", "chosen.bin", content)
            self.assertEqual(r.status, 303, r.body)
            return b.flash("/apps")

        self.assertEqual(upload("plug.json", b'{"a": 1}\n'), (False, "Code plug uploaded, 1 KB."))
        self.assertEqual(open(path, "rb").read(), b'{"a": 1}\n')
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        self.assertIn("/apps/file?id=filer&amp;name=plug.json", b.get("/apps").body)
        r = b.get("/apps/file?id=filer&name=plug.json")
        self.assertEqual(r.status, 200)
        self.assertEqual(r.raw, b'{"a": 1}\n')
        self.assertIn('filename="plug.json"', r.getheader("Content-Disposition"))
        # the one before is kept
        self.assertIs(upload("plug.json", b'{"a": 2}\n')[0], False)
        self.assertEqual(open(path, "rb").read(), b'{"a": 2}\n')
        self.assertEqual(open(path + ".old", "rb").read(), b'{"a": 1}\n')
        # over its manifest's max, empty, or not one the manifest offers: nothing changes
        self.assertEqual(upload("plug.json", b"x" * 2049), (True, "Not uploaded: Code plug may be 2 KB at most."))
        self.assertEqual(upload("plug.json", b""), (True, "Not uploaded: no file chosen, or it is empty."))
        self.assertEqual(upload("../escape", b"x"), (True, "Not uploaded: no such file."))
        self.assertEqual(upload("other", b"x"), (True, "Not uploaded: no such file."))
        r = b.upload_bytes("/apps/file", {"id": "nosuch", "name": "plug.json"}, "file", "chosen.bin", b"x")
        self.assertEqual((r.status, b.flash("/apps")), (303, (True, "Not uploaded: no such file.")))
        # without the form's token: refused, and nothing changes
        r = b.request("POST", "/apps/file", b"id=filer&name=plug.json", {"Content-Type": "application/x-www-form-urlencoded"})
        self.assertEqual(r.status, 403)
        self.assertEqual(open(path, "rb").read(), b'{"a": 2}\n')
        self.assertIn("app filer: plug.json uploaded, 9 bytes", p.logtext())
        self.assertNotIn('{"a"', p.logtext())   # what is in a file is never logged
        # up to the firmware's limit, and over it: read to the end, dropped, and said so
        self.assertIs(upload("big.bin", b"\0" * (1024 * 1024))[0], False)
        self.assertEqual(os.path.getsize(os.path.join(p.dir, "appdata", "filer", "big.bin")), 1024 * 1024)
        self.assertEqual(upload("big.bin", b"\0" * (1200 * 1024)), (True, "Not uploaded: the file is over 1024 KB."))
        # downloads only of the files the manifest offers, and never through a link the app left
        for q in ("id=filer&name=..%2F..%2Fconfig%2Fsip", "id=filer&name=other", "id=nosuch&name=plug.json"):
            r = b.get("/apps/file?" + q)
            self.assertEqual(r.status, 303)
            self.assertIs(b.flash("/apps")[0], True)
        os.unlink(path)
        os.symlink(os.path.join(p.config, "sip"), path)
        self.assertEqual(b.get("/apps/file?id=filer&name=plug.json").status, 303)
        self.assertEqual(b.flash("/apps"), (True, "Not downloaded: the app has no such file yet."))
        shutil.rmtree(d)

    def test_74_app_setting_groups(self):
        """an app's settings under headings, each group a grid of its own, with hints under the fields"""
        b, p = self.b, self.p
        d = os.path.join(p.installed, "grouped")
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "manifest.json"), "w") as f:
            f.write("""{"id": "grouped", "name": "Grouped", "version": "1.0.0", "api": 1, "exec": "grouped",
                       "settings": [
                         {"key": "title", "label": "Title", "default": "G", "hint": "At the <top>"},
                         {"key": "c1", "label": "Name", "group": "Camera 1", "default": "Door"},
                         {"key": "u1", "label": "Picture URL", "group": "Camera 1", "default": "", "hint": "JPEG"},
                         {"key": "c2", "label": "Name", "group": "Camera 2", "default": "Porch"},
                         {"key": "fill", "label": "Fill", "group": "Screen", "type": "bool", "default": false, "hint": "Cuts the edges"}]}""")
        open(os.path.join(d, "grouped"), "w").close()
        page = b.get("/apps").body
        form = page[page.index("name='id' value='grouped'><div class='fields'>"):]
        form = form[:form.index("</form>")]
        # ungrouped first, then a heading and its own grid where the group changes; the hint escaped
        self.assertRegex(form, r"^name='id' value='grouped'><div class='fields'><label class='field'><span>Title</span>"
                               r"<input name='s_title' value='G'[^>]*><small>At the &lt;top&gt;</small></label></div>"
                               r"<h3>Camera 1</h3><div class='fields'><label class='field'><span>Name</span>")
        self.assertIn("<h3>Camera 2</h3>", form)
        self.assertIn("<h3>Screen</h3><div class='fields'><label class='check'><input type='checkbox' name='s_fill' value='true'> "
                      "<span>Fill<small>Cuts the edges</small></span></label></div>", form)
        self.assertEqual(form.count("<div class='fields'>"), 4)
        self.assertEqual(form.count("<div"), form.count("</div>"))
        # saved as before
        self.ok("/apps/settings", {"id": "grouped", "s_title": "T", "s_c1": "Gate", "s_u1": "", "s_c2": "Porch", "s_fill": "true"}, "/apps")
        self.assertIn("c1=Gate", read(os.path.join(p.config, "apps", "grouped.conf")))
        self.assertIn("fill=true", read(os.path.join(p.config, "apps", "grouped.conf")))
        # the first setting in a group: its heading comes before the first grid, never in it
        with open(os.path.join(d, "manifest.json"), "w") as f:
            f.write("""{"id": "grouped", "name": "Grouped", "version": "1.0.1", "api": 1, "exec": "grouped",
                       "settings": [{"key": "c1", "label": "Name", "group": "Camera 1", "default": "Door"},
                                    {"key": "u1", "label": "Picture URL", "group": "Camera 1", "default": ""}]}""")
        page = b.get("/apps").body
        self.assertIn("name='id' value='grouped'><h3>Camera 1</h3><div class='fields'><label class='field'><span>Name</span>", page)
        form = page[page.index("name='id' value='grouped'><h3>"):]
        form = form[:form.index("</form>")]
        self.assertEqual(form.count("<div class='fields'>"), 1)
        self.assertEqual(form.count("<div"), form.count("</div>"))
        shutil.rmtree(d)

    def test_75_modules(self):
        """modules (API level 9): listed under their app, installed only beside it, removed with it"""
        b, p = self.b, self.p
        self.point(self.feed, 10)
        page = b.get("/apps").body
        # each module straight after its app, saying whose it is, with nothing to install until the app is in
        host, extra, more = page.index("<h2>Module host</h2>"), page.index("<h2>Extra</h2>"), page.index("<h2>More</h2>")
        self.assertTrue(host < extra < more, (host, extra, more))
        self.assertNotIn("<h2 class='group'>", page[host:more])
        self.assertIn("Module of Module host. It runs with Module host's permissions.", page)
        self.assertIn("Install Module host first.", page)
        self.assertNotIn("value='modhost.extra'><button class='primary'", page)
        self.assertIn("Module of nothere.", page)                     # orphan.mod: its app is in no feed
        text = self.bad("/apps/install", {"id": "modhost.extra"}, "/apps")
        self.assertIn("Extra is a module of Module host: install Module host first", text)
        self.assertFalse(os.path.exists(os.path.join(p.installed, "modhost.extra")))
        # the app, then a module: no settings of its own, and its app's Remove says the modules go too
        self.ok("/apps/install", {"id": "modhost"}, "/apps")
        self.ok("/apps/install", {"id": "modhost.extra"}, "/apps")
        page = b.get("/apps").body
        self.assertIn("value='modhost.extra'><button type='submit' class='bad' data-ask='Remove Extra? It can no longer be used.'>", page)
        self.assertIn("data-ask='Remove Module host? Deletes its data, settings and modules.'", page)
        self.assertIn("value='modhost.more'><button class='primary' type='submit'>Install</button>", page)
        # an update to a module is one to count, and to make
        self.point(self.feed, 11)
        page = b.get("/apps").body
        self.assertIn("pill warn'>Update<", page[page.index("<h2>Extra</h2>"):])
        self.ok("/apps/update", {"id": "modhost.extra"}, "/apps")
        self.assertIn('"version": "1.1.0"', read(os.path.join(p.installed, "modhost.extra", "manifest.json")))
        # the app goes with its modules
        self.ok("/apps/remove", {"id": "modhost"}, "/apps")
        self.assertFalse(os.path.exists(os.path.join(p.installed, "modhost.extra")))
        self.assertFalse(os.path.exists(os.path.join(p.installed, "modhost")))
        self.point(self.feed, 1)

    def test_80_access(self):
        b, p = self.b, self.p
        with open(os.path.join(p.access, "status"), "w") as f:
            f.write("dev=no\nssh=off\nhost_key=SHA256:abcDEF123 (ecdsa)\ndoor=closed\nkeys=0\n")
        page = b.get("/access").body
        self.assertIn("SHA256:abcDEF123", page)
        self.assertIn(">Turn on<", page)
        before = len(p.applied_list())
        self.ok("/access/ssh", {"to": "on"}, "/access")
        self.assertEqual(p.get("access", "ssh"), "on")
        self.assertEqual(p.applied_list()[before:], ["access"])
        self.assertIn(">Turn off<", b.get("/access").body)
        # a key pasted in, with the mess a paste brings
        self.ok("/access/key-add", {"keys": "\r\n  " + KEY1 + "  \r\n\r\n"}, "/access")
        self.assertEqual(self.keys(), [KEY1])
        self.assertEqual(os.stat(os.path.join(p.keep, "ssh", "authorized_keys")).st_mode & 0o777, 0o600)
        self.assertIn("access-status", p.applied_list())
        page = b.get("/access").body
        self.assertIn("tom@desk", page)
        # again, a private key, a line with options in front, and junk: all refused
        self.bad("/access/key-add", {"keys": KEY1}, "/access")
        self.bad("/access/key-add", {"keys": "-----BEGIN OPENSSH PRIVATE KEY-----\nb3BlbnNzaC1rZXktdjEAAAAA\n-----END OPENSSH PRIVATE KEY-----"}, "/access")
        self.bad("/access/key-add", {"keys": 'command="/bin/sh" ' + KEY2}, "/access")
        self.bad("/access/key-add", {"keys": "ssh-ed25519 notbase64!! x"}, "/access")
        self.bad("/access/key-add", {"keys": "hello"}, "/access")
        self.assertEqual(self.keys(), [KEY1])
        self.ok("/access/key-add", {"keys": KEY2 + "\n# a comment\n"}, "/access")
        self.assertEqual(self.keys(), [KEY1, KEY2])
        self.ok("/access/key-remove", {"key": KEY1.split()[1]}, "/access")
        self.assertEqual(self.keys(), [KEY2])
        self.bad("/access/key-remove", {"key": KEY1.split()[1]}, "/access")
        self.bad("/access/keys-forget", {}, "/access")
        self.assertEqual(self.keys(), [KEY2])
        self.ok("/access/keys-forget", {"sure": "yes"}, "/access")
        self.assertEqual(self.keys(), [])
        self.assertIn("access-forget-keys", p.applied_list())
        self.ok("/access/ssh", {"to": "off"}, "/access")
        self.assertEqual(p.get("access", "ssh"), "off")
        # a key added while SSH is off says so. Not on a development build, where SSH
        # is on whatever the setting says (the real phone showed "SSH is off" there)
        self.assertIn("SSH is off", self.ok("/access/key-add", {"keys": KEY1}, "/access"))
        self.assertIn("SSH off", b.get("/").body)
        with open(os.path.join(p.access, "status"), "w") as f:
            f.write("dev=yes\nssh=on\nhost_key=SHA256:abcDEF123 (ecdsa)\ndoor=closed\nkeys=1\n")
        self.assertNotIn("SSH is off", self.ok("/access/key-add", {"keys": KEY2}, "/access"))
        self.assertIn("SSH on", b.get("/").body)
        with open(os.path.join(p.access, "status"), "w") as f:
            f.write("dev=no\nssh=off\nhost_key=SHA256:abcDEF123 (ecdsa)\ndoor=closed\nkeys=2\n")
        self.ok("/access/keys-forget", {"sure": "yes"}, "/access")
        # a second browser, signed out from the first
        other = Browser(p).pair()
        self.assertEqual(p.status()["paired"], "2")
        self.assertIn("2 browsers paired", b.get("/access").body)
        self.ok("/access/browsers", {}, "/access")
        self.assertEqual(p.status()["paired"], "1")
        self.assertEqual(other.get("/accounts").status, 303)
        self.assertEqual(b.get("/accounts").status, 200)

    def test_90_backup_round_trip(self):
        b, p = self.b, self.p
        secret = p.get("sip", "password")
        self.assertTrue(secret)
        # an app with a password of its own, which only its manifest marks as one; and
        # what is left of an app that is no longer installed
        self.ok("/apps/install", {"id": "demo"}, "/apps")
        self.ok("/apps/settings", {"id": "demo", "s_title": "Hall", "s_pin": "app-pin-4711"}, "/apps")
        p.set("apps/gone", "key", "leftover-0815")
        self.ok("/accounts/save", {"n": "2", "user": "3003", "domain": "two.example", "password": "second-pw", "transport": "udp", "enabled": "on"}, "/accounts")
        contacts = self.contacts()
        want = {(f, k): p.get(f, k) for f, k in (("sip", "user"), ("sip", "domain"), ("sip", "transport"), ("sip2", "user"), ("network", "mode"),
                                                  ("network", "address"), ("system", "timezone"), ("audio", "ringer"), ("screen", "brightness"),
                                                  ("phone", "default_account"), ("feed", "url"), ("apps/demo", "title"))}
        # without passwords
        r = b.post("/backup/download", {})
        self.assertEqual(r.status, 200)
        plain = r.body
        self.assertTrue(plain.startswith("# T48S settings backup, format 1\n"))
        self.assertIn("# passwords: left out", plain)
        self.assertNotIn("SENSITIVE", plain)
        self.assertNotIn("SENSITIVE", r.getheader("Content-Disposition"))
        self.assertNotIn("password=", plain)
        self.assertNotIn(secret, plain)
        self.assertNotIn("second-pw", plain)
        self.assertNotIn("app-pin-4711", plain)
        self.assertIn("[config apps/demo]\n", plain)
        self.assertNotIn("leftover-0815", plain)
        self.assertIn("[config sip]\nuser=1001\n", plain)
        self.assertIn("[contacts]\n", plain)
        self.assertTrue(plain.endswith("[end]\n"))
        self.assertNotIn("[config access]", plain)
        # with them: marked
        r = b.post("/backup/download", {"passwords": "yes"})
        full = r.body
        self.assertIn("# passwords: included", full)
        self.assertIn("# SENSITIVE: contains passwords", full)
        self.assertIn("SENSITIVE", r.getheader("Content-Disposition"))
        self.assertIn("password=" + secret, full)
        self.assertIn("password=second-pw", full)
        self.assertIn("pin=app-pin-4711", full)
        self.assertIn("leftover-0815", full)
        self.assertNotIn(secret, p.logtext())
        self.assertIn("backup downloaded, passwords included", p.logtext())

        def wreck():
            self.ok("/accounts/save", {"n": "1", "user": "9999", "domain": "wrong.example", "password": "changed-pw", "transport": "tcp", "enabled": "on"}, "/accounts")
            self.ok("/accounts/remove", {"n": "2", "sure": "yes"}, "/accounts")
            self.ok("/time", {"zone": "Asia/Tokyo"}, "/time")
            self.ok("/sound", {"ringer": "15", "handset": "15", "speaker": "15", "headset": "15", "apps": "15"}, "/sound")
            self.ok("/network", {"mode": "static", "address": "10.9.9.9", "netmask": "255.0.0.0"}, "/network")
            self.ok("/contacts/save", {"name": "Intruder", "number": "666"}, "/contacts")
            p.set("apps/demo", "title", "Wrecked")
            p.set("apps/demo", "pin", "other-pin")

        # the box must be ticked
        wreck()
        self.assertEqual(b.upload("/backup/restore", {}, "b.txt", full).status, 303)
        self.assertTrue(b.flash("/backup")[0])
        self.assertEqual(p.get("sip", "user"), "9999")
        # the full file back: everything as it was, passwords too
        self.assertEqual(b.upload("/backup/restore", {"sure": "yes"}, "b.txt", full).status, 303)
        bad, text = b.flash("/backup")
        self.assertFalse(bad, text)
        for (f, k), v in want.items():
            self.assertEqual(p.get(f, k), v, (f, k))
        self.assertEqual(p.get("sip", "password"), secret)
        self.assertEqual(p.get("sip2", "password"), "second-pw")
        self.assertEqual(p.get("apps/demo", "pin"), "app-pin-4711")
        self.assertEqual(self.contacts(), contacts)
        self.assertEqual(os.stat(os.path.join(p.config, "sip")).st_mode & 0o777, 0o600)
        # the file without passwords: everything as it was, and the passwords the phone has now are kept
        wreck()
        self.assertEqual(b.upload("/backup/restore", {"sure": "yes"}, "b.txt", plain.replace("\n", "\r\n")).status, 303)
        self.assertFalse(b.flash("/backup")[0])
        for (f, k), v in want.items():
            self.assertEqual(p.get(f, k), v, (f, k))
        self.assertEqual(p.get("sip", "password"), "changed-pw")
        self.assertEqual(p.get("apps/demo", "pin"), "other-pin")
        self.assertEqual(self.contacts(), contacts)
        # files that are not backups, or not whole, or reach for things a backup may not hold: nothing changes
        for what, text in (("not one", "hello\n"),
                           ("cut short", full[:len(full) // 2]),
                           ("no end", full.replace("[end]\n", "")),
                           ("ssh", full.replace("[contacts]", "[config access]\nssh=on\n[contacts]")),
                           ("climbs out", full.replace("[contacts]", "[config ../../etc/passwd]\nroot=x\n[contacts]")),
                           ("not a setting", full.replace("user=1001", "user=1001\nrm -rf /")),
                           ("after the end", full + "user=late\n")):
            wreck_user = "tamper-check"
            p.set("sip", "label", wreck_user)
            time.sleep(0)
            self.assertEqual(b.upload("/backup/restore", {"sure": "yes"}, "b.txt", text).status, 303, what)
            bad, msg = b.flash("/backup")
            self.assertTrue(bad, what)
            self.assertIn("Not restored", msg, what)
            self.assertEqual(p.get("sip", "label"), wreck_user, what)
        self.assertEqual(p.get("access", "ssh"), "off")
        self.assertFalse(os.path.exists(os.path.join(p.dir, "etc")))

    def test_95_pages_and_log(self):
        b, p = self.b, self.p
        for path in ("/", "/accounts", "/network", "/time", "/sound", "/contacts", "/history", "/apps", "/access", "/backup", "/update"):
            r = b.get(path)
            self.assertEqual(r.status, 200, path)
            self.assertIn("Plain HTTP", r.body, path)
            self.assertIn("name='csrf'", r.body, path)
            for secret in ("s3cret", "second-pw", "changed-pw", "4711"):
                self.assertNotIn(secret, r.body, path)
        log = p.logtext()
        for secret in ("s3cret", "second-pw", "changed-pw", "4711", "hunter2", b.cookies["t48s"], b.csrf, "AAAAC3Nza"):
            self.assertNotIn(secret, log)
        self.assertEqual(b.request("HEAD", "/accounts").body, "")

    def test_99_turned_off_from_the_page(self):
        b, p = self.b, self.p
        self.bad("/access/web-off", {}, "/access")
        self.assertEqual(p.get("access", "web"), "on")
        r = b.post("/access/web-off", {"sure": "yes"})
        self.assertIn("Web setup is off", r.body)
        self.assertEqual(p.get("access", "web"), "off")
        self.assertEqual(p.proc.wait(5), 0)
        time.sleep(1.3)
        self.assertIn("access", p.applied_list()[-1:])


class Keys(unittest.TestCase):
    """Remembered keys (docs/e2e.md), against a stand-in for baresip's control socket."""

    @classmethod
    def setUpClass(cls):
        cls.p = Phone().start()
        cls.b = Browser(cls.p).pair()

    @classmethod
    def tearDownClass(cls):
        cls.p.stop()

    def ok(self, path, fields, back):
        r = self.b.post(path, fields)
        self.assertEqual(r.status, 303, r.body)
        bad, text = self.b.flash(back)
        self.assertIs(bad, False, text)
        return text

    def bad(self, path, fields, back):
        r = self.b.post(path, fields)
        self.assertEqual(r.status, 303, r.body)
        bad, text = self.b.flash(back)
        self.assertIs(bad, True, text)
        return text

    def test_keys(self):
        p, b = self.p, self.b
        hostile = 'sip:a"<&>@example.org'
        p.sip.keys = [["sip:1002@example.org", "3f2a9c0177de0b4e", "1765022400"],
                      ["sip:1003@example.org", "0123456789abcdef", "-"],
                      [hostile, "0123456789abcdef", "-"]]
        page = b.get("/accounts").body
        self.assertIn("Remembered keys", page)
        self.assertIn("This phone's key", page)
        self.assertIn("0123 4567 89ab cdef 0123 4567 89ab cdef 0123 4567 89ab cdef 0123 4567 89ab cdef", page)
        self.assertIn("1002@example.org", page)
        self.assertIn("3f2a 9c01 77de 0b4e", page)
        self.assertIn("6 Dec 2025", page)
        self.assertIn("1003@example.org", page)
        # an address from the store is text, never markup
        self.assertIn("a&quot;&lt;&amp;&gt;@example.org", page)
        self.assertNotIn(hostile, page)
        # a GET changes nothing: forgetting is a POST with its tick box
        before = [list(k) for k in p.sip.keys]
        self.assertEqual(b.get("/accounts/keys-forget?contact=sip:1002@example.org").status, 404)
        self.assertEqual(p.sip.keys, before)
        # the tick box is the confirmation
        self.assertIn("Tick Confirm first.", self.bad("/accounts/keys-forget", {"contact": "sip:1002@example.org"}, "/accounts"))
        self.assertEqual(len(p.sip.keys), 3)
        self.assertIn("Key forgotten.", self.ok("/accounts/keys-forget", {"contact": "sip:1002@example.org", "sure": "yes"}, "/accounts"))
        self.assertNotIn("1002@example.org", b.get("/accounts").body)
        self.assertIn("1003@example.org", b.get("/accounts").body)
        # one that is not there
        self.assertIn("no such key", self.bad("/accounts/keys-forget", {"contact": "sip:1002@example.org", "sure": "yes"}, "/accounts"))
        # all of them
        self.assertIn("Keys forgotten.", self.ok("/accounts/keys-forget-all", {"sure": "yes"}, "/accounts"))
        self.assertEqual(p.sip.keys, [])
        self.assertIn("No remembered keys", b.get("/accounts").body)
        # this phone's identity, before it is made
        p.sip.identity = ""
        self.assertIn("Not made yet", b.get("/accounts").body)
        p.sip.identity = "0123456789abcdef" * 4

    def test_keys_pages(self):
        p, b = self.p, self.b
        # 150 long addresses: the page asks for them 100 at a time
        p.sip.keys = [["sip:" + "x" * 234 + "%05d@example.org" % i, "0123456789abcdef", "-"]
                      for i in range(150)]
        page = b.get("/accounts").body
        self.assertIn("sip:" + "x" * 234 + "00149@example.org", page)
        self.assertIn("sip:" + "x" * 234 + "00000@example.org", page)
        p.sip.keys.clear()

    def test_keys_no_service(self):
        p = Phone(sip=False).start()
        try:
            b = Browser(p).pair()
            page = b.get("/accounts").body
            self.assertIn("Remembered keys", page)
            self.assertIn("No service", page)
            r = b.post("/accounts/keys-forget", {"contact": "sip:1002@example.org", "sure": "yes"})
            self.assertEqual(r.status, 303)
            bad, text = b.flash("/accounts")
            self.assertIs(bad, True)
            self.assertIn("no phone service", text)
        finally:
            p.stop()


class Update(unittest.TestCase):
    """The Update page, with a stand-in for t48-update (tests/update.sh)."""

    def setUp(self):
        self.p = Phone().start()
        self.b = Browser(self.p).pair()

    def tearDown(self):
        self.p.stop()

    def fake(self, name, text=None):
        path = os.path.join(self.p.fake, name)
        if text is None:
            if os.path.exists(path):
                os.remove(path)
        else:
            with open(path + ".new", "w") as f:
                f.write(text)
            os.rename(path + ".new", path)

    def calls(self, without_info=True):
        path = os.path.join(self.p.fake, "calls")
        c = read(path).splitlines() if os.path.exists(path) else []
        return [x for x in c if x != "info"] if without_info else c

    def fact(self, body, name):
        m = re.search(r"<dt>%s</dt><dd>(.*?)</dd>" % name, body)
        return re.sub(r"<[^>]+>", "", m.group(1)) if m else None

    def page(self, until=None, tries=80):
        """the page; with until, asked for again as a browser would until it says so"""
        for _ in range(tries):
            r = self.b.get("/update")
            self.assertEqual(r.status, 200)
            if until is None or until(r):
                return r
            time.sleep(0.1)
        self.fail("the page never got there: " + r.body)

    def post(self, path, fields=None):
        r = self.b.post(path, fields)
        self.assertEqual((r.status, r.getheader("Location")), (303, "/update"), r.body)

    def flash(self, r):
        m = re.search(r"<p class='flash( bad)?' role='status'>(.*?)</p>", r.body)
        return (bool(m.group(1)), m.group(2)) if m else (None, "")

    def test_before_a_check(self):
        r = self.page()
        self.assertEqual(self.fact(r.body, "Version"), "v0.2.0, slot A")
        self.assertEqual(self.fact(r.body, "Latest"), "Not checked")
        self.assertIsNone(self.fact(r.body, "Status"))
        self.assertEqual(self.fact(r.body, "Last result"), "None")
        self.assertIn("<option value='stable' selected>Stable</option>", r.body)
        self.assertIn("Check now", r.body)
        for absent in ("/update/install", "/update/restart", "/update/kernel"):
            self.assertNotIn(absent, r.body)
        self.assertIsNone(r.getheader("Refresh"))
        self.assertIn("href='/update' class='here'>Update</a>", r.body)
        self.assertIn("href='/update'", self.b.get("/").body)
        # looking never checks
        self.assertEqual(self.calls(), [])
        self.assertIn("info", self.calls(False))
        # and a GET starts nothing
        self.assertEqual(self.b.get("/update/check").status, 404)
        self.assertEqual(self.calls(), [])

    def test_check_then_update_available(self):
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=same\n")
        self.fake("hold-checking", "")
        self.post("/update/check")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Checking")
        # it asks for itself again, and offers nothing meanwhile
        self.assertIsNotNone(r.getheader("Refresh"))
        self.assertNotRegex(r.body, r"action='/update/(?!daily')")   # Daily check stays
        self.assertEqual(self.fact(r.body, "Channel"), "Stable")
        # a second run is refused while one is going
        self.post("/update/check")
        self.assertEqual(self.flash(self.page()), (True, "Update already running."))
        self.fake("hold-checking")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.assertRegex(self.fact(r.body, "Latest"), r"^v0\.3\.0, checked \d{1,2} [A-Z][a-z]{2} \d\d:\d\d$")
        self.assertIn("action='/update/install'", r.body)
        self.assertNotIn("/update/kernel", r.body)
        self.assertNotIn("/update/restart", r.body)
        self.assertEqual(self.calls(), ["check"])
        self.assertIsNone(self.page().getheader("Refresh"))
        # up to date: nothing to install
        self.fake("offer", "latest=v0.2.0\nupdate=no\nkernel=same\n")
        self.post("/update/check")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Up to date")
        self.assertNotIn("/update/install", r.body)
        self.post("/update/install")
        self.assertEqual(self.flash(self.page()), (True, "No update to install."))
        self.assertEqual(self.calls(), ["check", "check"])

    def test_install_then_restart(self):
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=same\n")
        # not before a check has found one
        self.post("/update/install")
        self.assertEqual(self.flash(self.page()), (True, "No update to install."))
        self.post("/update/check")
        self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.fake("hold-downloading", "")
        self.fake("hold-writing", "")
        t = time.time()
        self.post("/update/install")
        self.assertLess(time.time() - t, 2)   # started, not waited for
        r = self.page(lambda r: self.fact(r.body, "Status") == "Downloading")
        self.assertEqual(r.getheader("Refresh"), "3")
        self.fake("hold-downloading")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Writing")
        self.assertIsNotNone(r.getheader("Refresh"))
        self.assertNotRegex(r.body, r"action='/update/(?!daily')")   # Daily check stays
        self.fake("hold-writing")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Restart to finish")
        self.assertIn("action='/update/restart'", r.body)
        self.assertNotIn("/update/install", r.body)
        self.assertIsNone(self.page().getheader("Refresh"))
        # the restart wants its tick
        self.post("/update/restart")
        self.assertEqual(self.flash(self.page()), (True, "Tick Confirm first."))
        self.assertFalse(os.path.exists(os.path.join(self.p.fake, "restarted")))
        self.post("/update/restart", {"sure": "yes"})
        self.assertEqual(self.flash(self.page()), (False, "Restarting."))
        for _ in range(40):
            if os.path.exists(os.path.join(self.p.fake, "restarted")):
                break
            time.sleep(0.1)
        self.assertEqual(read(os.path.join(self.p.fake, "restarted")), "restart\n")
        self.assertEqual(self.calls(), ["check", "install"])
        # what the updater wrote down after the restart
        self.fake("state", "state=idle\nmessage=\n")
        self.fake("result", "result=v0.3.0 installed\nresult_time=1795000000\n")
        r = self.page()
        self.assertRegex(self.fact(r.body, "Last result"), r"^v0\.3\.0 installed, \d{1,2} [A-Z][a-z]{2} \d\d:\d\d$")
        # and no restart without an update waiting
        self.post("/update/restart", {"sure": "yes"})
        self.assertEqual(self.flash(self.page()), (True, "No update to restart for."))
        self.assertEqual(read(os.path.join(self.p.fake, "restarted")), "restart\n")

    def test_a_failed_check(self):
        self.fake("fail", "No release found <b>")
        self.post("/update/check")
        r = self.page(lambda r: self.fact(r.body, "Status") not in (None, "Checking"))
        # the cause as the updater worded it, and nothing of it taken as HTML
        self.assertEqual(self.fact(r.body, "Status"), "No release found &lt;b&gt;")
        self.assertIn("<span class='pill bad'>No release found &lt;b&gt;</span>", r.body)
        self.assertEqual(self.fact(r.body, "Latest"), "Not checked")
        self.assertRegex(self.fact(r.body, "Last result"), r"^No release found &lt;b&gt;, ")
        self.assertIn("Check now", r.body)
        self.assertNotIn("/update/install", r.body)

    def test_channel(self):
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=same\n")
        self.post("/update/check")
        self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.post("/update/channel", {"channel": "testing", "url": ""})
        r = self.page()
        self.assertEqual(self.flash(r), (False, "Channel saved."))
        self.assertIn("<option value='testing' selected>Testing</option>", r.body)
        # what the other channel offered is no longer said
        self.assertEqual(self.fact(r.body, "Latest"), "Not checked")
        self.post("/update/channel", {"channel": "custom", "url": " https://builds.example.org/t48s/ "})
        r = self.page()
        self.assertEqual(self.flash(r), (False, "Channel saved."))
        self.assertIn("<option value='custom' selected>Custom</option>", r.body)
        self.assertIn("value='https://builds.example.org/t48s/'", r.body)
        self.assertEqual(read(os.path.join(self.p.fake, "channel")), "https://builds.example.org/t48s/\n")
        # refused here: not a URL at all, nothing, an option for the updater
        for url in ("builds.example.org", "", "--help", "ftp://builds.example.org/", "https://a b"):
            self.post("/update/channel", {"channel": "custom", "url": url})
            self.assertEqual(self.flash(self.page()), (True, "Not saved: a custom channel is an https:// or http:// URL."), url)
        self.post("/update/channel", {"channel": "nightly"})
        self.assertIs(self.flash(self.page())[0], True)
        # refused by the updater, with its reason
        self.post("/update/channel", {"channel": "custom", "url": "https://builds.example.org/?a=$(reboot)"})
        self.assertEqual(self.flash(self.page()), (True, "Not saved: Not a URL."))
        self.assertEqual(read(os.path.join(self.p.fake, "channel")), "https://builds.example.org/t48s/\n")
        self.post("/update/channel", {"channel": "stable", "url": "https://builds.example.org/t48s/"})
        self.assertIn("<option value='stable' selected>Stable</option>", self.page().body)
        self.assertEqual(self.calls(), ["check", "channel testing", "channel https://builds.example.org/t48s/",
                                        "channel https://builds.example.org/?a=$(reboot)", "channel stable"])
        self.assertNotIn("builds.example.org", self.p.logtext())

    def test_notice_on_the_overview(self):
        # what the daily check found, worded as on the phone's home screen (issue 80)
        tile = lambda: re.search(r"<a class='card tile' href='/update'>.*?</a>", self.b.get("/").body).group(0)
        self.assertIn("<p>Check or install</p>", tile())
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=same\n")
        self.post("/update/check")
        self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.assertIn("<span class='pill warn'>Update available</span>", tile())
        self.post("/update/channel", {"channel": "testing", "url": "", "daily": "on"})
        self.assertIn("<p>Check or install</p>", tile())
        self.post("/update/check")
        self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.assertIn("<span class='pill warn'>Testing: update available</span>", tile())
        # installed and waiting for the restart: no longer offered
        self.post("/update/install")
        self.page(lambda r: self.fact(r.body, "Status") == "Restart to finish")
        self.assertIn("<p>Check or install</p>", tile())

    def test_daily_check(self):
        box = "<input type='checkbox' name='daily' value='on'%s> Daily check"
        self.assertIn(box % " checked", self.page().body)
        # off: written to the settings the daily check reads; nothing else changes
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=same\n")
        self.post("/update/check")
        self.page(lambda r: self.fact(r.body, "Status") == "Update available")
        self.post("/update/daily", {})
        r = self.page()
        self.assertEqual(self.flash(r), (False, "Saved."))
        self.assertEqual(self.p.get("update", "daily"), "off")
        self.assertIn(box % "", r.body)
        self.assertEqual(self.fact(r.body, "Status"), "Update available")
        # while an update runs, as on the phone
        self.fake("hold-downloading", "")
        self.post("/update/install")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Downloading")
        self.assertIn(box % "", r.body)
        self.post("/update/daily", {"daily": "on"})
        self.assertEqual(self.p.get("update", "daily"), "on")
        self.fake("hold-downloading")
        self.assertIn(box % " checked", self.page().body)
        # the same channel saved again: the updater is not asked, what was found stays
        self.post("/update/channel", {"channel": "stable", "url": ""})
        self.assertEqual(self.calls(), ["check", "install"])
        self.assertEqual(self.b.post("/update/daily", {}, csrf=False).status, 403)
        self.assertEqual(self.p.get("update", "daily"), "on")

    def test_kernel_differs(self):
        self.fake("offer", "latest=v0.3.0\nupdate=no\nkernel=differs\n")
        # not offered, and not started, before a check says so
        self.assertNotIn("/update/kernel", self.page().body)
        self.post("/update/kernel", {"sure": "yes"})
        self.assertEqual(self.flash(self.page()), (True, "No kernel to install."))
        self.post("/update/check")
        r = self.page(lambda r: self.fact(r.body, "Status") == "Up to date")
        m = re.search(r"<form method='post' action='/update/kernel'.*?</form>", r.body)
        self.assertIn("name='sure' value='yes' required> Confirm", m.group(0))
        self.assertIn(">Install kernel</button>", m.group(0))
        self.assertIn("A failed kernel needs recovery mode.", m.group(0))
        self.post("/update/kernel")
        self.assertEqual(self.flash(self.page()), (True, "Tick Confirm first."))
        self.assertEqual(self.calls(), ["check"])
        self.post("/update/kernel", {"sure": "yes"})
        r = self.page(lambda r: self.fact(r.body, "Status") == "Restart to finish")
        self.assertEqual(self.calls(), ["check", "kernel"])
        self.assertRegex(self.fact(r.body, "Last result"), r"^Kernel written, ")
        self.assertIn("action='/update/restart'", r.body)
        self.assertNotIn("/update/kernel", r.body)

    def test_not_installed(self):
        self.fake("installed", "no")
        r = self.page()
        self.assertEqual(self.fact(r.body, "Version"), "v0.2.0")
        self.assertIn("Not installed", r.body)
        self.assertNotRegex(r.body, r"action='/update/(?!daily')")
        self.assertIsNone(self.fact(r.body, "Latest"))
        # the daily check still asks the app feed: it can be stopped here too
        self.assertIn("<input type='checkbox' name='daily' value='on' checked> Daily check", r.body)
        self.post("/update/daily", {})
        self.assertEqual(self.p.get("update", "daily"), "off")
        for path in ("/update/check", "/update/install", "/update/kernel"):
            self.post(path, {"sure": "yes"})
            self.assertEqual(self.flash(self.page()), (True, "Not installed."), path)
        self.assertEqual(self.calls(), [])

    def test_forms_need_the_token(self):
        self.fake("offer", "latest=v0.3.0\nupdate=yes\nkernel=differs\n")
        for path in ("/update/check", "/update/install", "/update/kernel", "/update/restart", "/update/channel", "/update/daily"):
            fields = {"sure": "yes", "channel": "testing"}
            self.assertEqual(self.b.post(path, fields, csrf=False).status, 403, path)
            self.assertEqual(self.b.post(path, fields, headers={"Origin": "http://evil.example"}).status, 403, path)
        self.assertEqual(self.calls(), [])


# ---------- HTTPS (issue #112, docs/web.md#https) ----------

def tlstest(*args):
    return subprocess.run([TLSTEST] + [str(a) for a in args], capture_output=True, text=True, timeout=60)


def make_ca(kind):
    d = tempfile.mkdtemp(prefix="t48ca-")
    r = tlstest("mkca", d, kind)
    assert r.returncode == 0, r.stderr
    return d


def issue(ca, kind, *names, start=-60, days=90):
    out = tempfile.mkdtemp(prefix="t48leaf-")
    r = tlstest("issue", ca, out, kind, start, days, *names)
    assert r.returncode == 0, r.stderr
    with open(os.path.join(out, "chain.pem"), "rb") as f:
        chain = f.read()
    with open(os.path.join(out, "key.pem"), "rb") as f:
        key = f.read()
    shutil.rmtree(out)
    return chain, key


def handshake(phone, root, groups=None):
    """what a TLS client on t48-web's OpenSSL saw: {group, sigalg, peer_key, verify, version}, and the answer"""
    r = tlstest("get", "127.0.0.1", phone.https_port, "/", os.path.join(root, "root.pem"), *([groups] if groups else []))
    head, _, body = r.stdout.partition("\n--\n")
    facts = dict(l.split("=", 1) for l in head.splitlines() if "=" in l)
    return facts, body


def wait_for(cond, what, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return
        time.sleep(0.05)
    raise AssertionError("never happened: " + what)


def phone_with_cert(test, chain, key, env=None):
    """a phone whose certificate is already installed, started; stopped at the end of the test"""
    p = Phone(env=env)
    os.makedirs(os.path.join(p.https, "current"))
    for name, data in (("chain.pem", chain), ("key.pem", key)):
        with open(os.path.join(p.https, "current", name), "wb") as f:
            f.write(data)
    p.start()
    test.addCleanup(p.stop)
    return p


class Https(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pq = make_ca("mldsa")
        cls.classic = make_ca("classic")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.pq)
        shutil.rmtree(cls.classic)

    def setUp(self):
        self.p = Phone().start()
        self.b = Browser(self.p).pair()

    def tearDown(self):
        self.p.stop()

    def upload(self, chain, key, b=None):
        return (b or self.b).upload_files("/access/https-upload", {"chain": chain, "key": key})

    def https_on(self):
        wait_for(lambda: self.p.status().get("https") == "on", "HTTPS on")

    def test_plain_http_until_a_certificate(self):
        r = self.b.get("/access")
        self.assertEqual(r.status, 200)
        self.assertIn("No certificate: plain HTTP.", r.body)
        self.assertIn("Sent unencrypted. Prefer ACME.", r.body)
        self.assertIn("Plain HTTP: readable by anyone", r.body)
        self.assertEqual(self.p.status().get("https"), "off")
        self.assertTrue(self.p.status()["url"].startswith("http://"))
        with self.assertRaises(OSError):
            socket.create_connection(("127.0.0.1", self.p.https_port), 1)

    def test_mldsa_upload_post_quantum_https_and_redirect(self):
        chain, key = issue(self.pq, "mldsa", "ip:127.0.0.1", "dns:phone.example.com")
        self.upload(chain, key)
        self.assertEqual(self.b.flash("/access"), (False, "Certificate installed: ML-DSA-65."))
        self.https_on()
        self.assertEqual(self.p.status()["url"], "https://127.0.0.1:%d/" % self.p.https_port)
        self.assertEqual(oct(os.stat(os.path.join(self.p.https, "current", "key.pem")).st_mode & 0o777), "0o600")
        # TLS 1.3, X25519MLKEM768, the ML-DSA chain checked against the root
        facts, body = handshake(self.p, self.pq)
        self.assertEqual((facts["version"], facts["group"], facts["sigalg"], facts["peer_key"], facts["verify"]),
                         ("TLSv1.3", "X25519MLKEM768", "mldsa65", "ML-DSA-65", "ok"))
        self.assertIn("HTTP/1.1 200 OK", body)
        # the hybrid with P-384, and P-384 alone for a browser with no hybrid; nothing weaker
        self.assertEqual(handshake(self.p, self.pq, "SecP384r1MLKEM1024")[0]["group"], "SecP384r1MLKEM1024")
        self.assertEqual(handshake(self.p, self.pq, "x25519:secp384r1")[0]["group"], "secp384r1")
        for weak in ("x25519", "prime256v1", "X25519:prime256v1:secp521r1"):
            self.assertEqual(handshake(self.p, self.pq, weak)[0].get("handshake"), "failed", weak)
        # plain HTTP now sends every page to HTTPS, at the name the browser used, query and all
        r = self.b.get("/accounts?x=1")
        self.assertEqual((r.status, r.getheader("Location")), (307, "https://127.0.0.1:%d/accounts?x=1" % self.p.https_port))
        r = self.b.request("GET", "/", headers={"Host": "phone.example.com"})
        self.assertEqual(r.getheader("Location"), "https://phone.example.com:%d/" % self.p.https_port)
        r = self.b.request("GET", "/", headers={"Host": "evil\" onload=x"})
        self.assertEqual(r.getheader("Location"), "https://127.0.0.1:%d/" % self.p.https_port)
        self.assertIn("listening at https://127.0.0.1", self.p.logtext())
        # the page says what it is
        page = self.b.get("/access")
        self.assertEqual(page.status, 307)

    def test_tls_1_2_refused(self):
        chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
        self.upload(chain, key)
        self.https_on()
        ctx = ssl.create_default_context(cafile=os.path.join(self.classic, "root.pem"))
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        with self.assertRaises(ssl.SSLError):
            with socket.create_connection(("127.0.0.1", self.p.https_port), 5) as raw:
                ctx.wrap_socket(raw, server_hostname="127.0.0.1")

    def test_plain_sessions_signed_out_once_https_is_up(self):
        chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
        self.upload(chain, key)
        self.https_on()
        root = os.path.join(self.classic, "root.pem")
        # the browser paired over plain HTTP: its cookie crossed the network in the clear, so over HTTPS it pairs again
        old = self.b.cookies["t48s"]
        self.b.root = root
        self.assertEqual(self.b.get("/access").status, 303)
        stale = Browser(self.p, root)
        stale.cookies["t48s"] = old
        self.assertEqual(stale.get("/access").status, 303)
        self.assertEqual(stale.post("/access/ssh", {"to": "on"}, csrf=False).status, 403)
        self.assertEqual(self.p.status()["paired"], "0")

    def test_pairing_over_https(self):
        # a phone whose certificate is already there: the first browser pairs over HTTPS
        chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
        p = Phone()
        os.makedirs(os.path.join(p.https, "current"))
        with open(os.path.join(p.https, "current", "chain.pem"), "wb") as f:
            f.write(chain)
        with open(os.path.join(p.https, "current", "key.pem"), "wb") as f:
            f.write(key)
        p.start()
        self.addCleanup(p.stop)
        wait_for(lambda: p.status().get("https") == "on", "HTTPS on")
        nb = Browser(p, os.path.join(self.classic, "root.pem"))
        r = nb.post("/pair/start", csrf=False)
        self.assertIn("Secure", nb.cookie_attrs["t48p"])
        r = nb.post("/pair/finish", {"code": p.status()["pair_code"]}, csrf=False)
        self.assertEqual(r.status, 303)
        self.assertIn("Secure", nb.cookie_attrs["t48s"])
        r = nb.get("/access")
        self.assertEqual(r.status, 200)
        # a classical certificate works, and says so
        self.assertIn("HTTPS with a classical certificate: not quantum-safe.", r.body)
        self.assertNotIn("Plain HTTP:", r.body)
        self.assertNotIn("Sent unencrypted", r.body)
        self.assertIn("ECDSA P-384, not ML-DSA", r.body)
        # a form from another site, or from the plain page, is refused over HTTPS
        port = p.https_port
        self.assertEqual(nb.post("/access/ssh", {"to": "on"}, headers={"Origin": "http://127.0.0.1:%d" % port}).status, 403)
        self.assertEqual(nb.post("/access/ssh", {"to": "on"}, headers={"Origin": "https://evil.example"}).status, 403)
        self.assertEqual(nb.post("/access/ssh", {"to": "on"}, headers={"Origin": "https://127.0.0.1:%d" % port}).status, 303)

    def test_refused_uploads(self):
        chain, key = issue(self.pq, "mldsa", "ip:127.0.0.1")
        _, other = issue(self.pq, "mldsa", "ip:127.0.0.1")
        cases = [
            (chain, other, "Not installed: the key does not match the certificate."),
            (chain, b"", "Not installed: no key."),
            (b"hello", key, "Not installed: no PEM certificate in the file."),
            (chain, b"-----BEGIN ENCRYPTED PRIVATE KEY-----\nMIIB\n-----END ENCRYPTED PRIVATE KEY-----\n",
             "Not installed: the key has a passphrase: upload it without one."),
            (chain, chain, "Not installed: no PEM private key in the key file."),
        ]
        old_chain, old_key = issue(self.pq, "mldsa", "ip:127.0.0.1", start=-100 * 86400, days=10)
        cases.append((old_chain, old_key, "Not installed: the certificate has expired."))
        for c, k, want in cases:
            self.upload(c, k)
            self.assertEqual(self.b.flash("/access"), (True, want))
        self.assertFalse(os.path.exists(os.path.join(self.p.https, "current", "chain.pem")))
        # not while the phone gets its own from an ACME CA
        self.p.set("access", "acme", "https://ca.example.com/acme/directory")
        page = self.b.get("/access").body
        self.assertNotIn("/access/https-upload", page)
        self.upload(chain, key)
        self.assertEqual(self.b.flash("/access"), (True, "Not installed: clear the ACME directory first."))

    def test_remove_over_https_goes_back_to_plain(self):
        chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
        p = phone_with_cert(self, chain, key)
        wait_for(lambda: p.status().get("https") == "on", "HTTPS on")
        b = Browser(p, os.path.join(self.classic, "root.pem")).pair()
        self.assertEqual(b.post("/access/https-remove", {}).status, 303)
        self.assertEqual(b.flash("/access"), (True, "Tick Confirm first."))
        r = b.post("/access/https-remove", {"sure": "yes"})
        self.assertEqual((r.status, r.getheader("Location")), (303, "http://127.0.0.1:%d/?e=plain" % p.port))
        self.assertFalse(os.path.exists(os.path.join(p.https, "current")))
        wait_for(lambda: p.status().get("https") == "off", "HTTPS off")
        r = Browser(p).get("/?e=plain")
        self.assertEqual(r.status, 200)
        self.assertIn("HTTPS off. Pair again over plain HTTP.", r.body)

    def test_a_broken_pair_is_not_served_and_said(self):
        chain, _ = issue(self.classic, "p384", "ip:127.0.0.1")
        _, other = issue(self.classic, "p384", "ip:127.0.0.1")
        os.makedirs(os.path.join(self.p.https, "current"))
        for name, data in (("chain.pem", chain), ("key.pem", other)):
            with open(os.path.join(self.p.https, "current", name), "wb") as f:
                f.write(data)
        wait_for(lambda: self.p.status().get("https") == "broken", "a pair that does not match: not served")
        r = self.b.get("/access")
        self.assertEqual(r.status, 200)
        self.assertIn("<span class='pill bad'>Not served</span>", r.body)
        self.assertIn("Not served: the certificate or its key is unusable. Remove it.", r.body)

    def test_replacing_swaps_one_link(self):
        # a folder a crash left, with a key in it: gone after the next install
        os.makedirs(os.path.join(self.p.https, "g-left"))
        with open(os.path.join(self.p.https, "g-left", "key.pem"), "w") as f:
            f.write("old key")
        for _ in range(2):
            chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
            self.upload(chain, key)
            self.assertEqual(self.b.flash("/access")[0], False)
        cur = os.path.join(self.p.https, "current")
        self.assertTrue(os.path.islink(cur))
        gens = [n for n in os.listdir(self.p.https) if n.startswith("g")]
        self.assertEqual(gens, [os.readlink(cur)], "the old folder is gone")
        self.assertEqual(read(os.path.join(cur, "chain.pem")).encode()[:40], chain[:40])

    def test_an_unusable_replacement_keeps_the_one_before(self):
        chain, key = issue(self.classic, "p384", "ip:127.0.0.1")
        self.upload(chain, key)
        self.https_on()
        # a pair that does not match, swapped in by hand: the server keeps serving the one it has
        _, other = issue(self.classic, "p384", "ip:127.0.0.1")
        bad = os.path.join(self.p.https, "gbad")
        os.makedirs(bad)
        for name, data in (("chain.pem", chain), ("key.pem", other)):
            with open(os.path.join(bad, name), "wb") as f:
                f.write(data)
        os.symlink("gbad", os.path.join(self.p.https, "cur.tmp"))
        os.rename(os.path.join(self.p.https, "cur.tmp"), os.path.join(self.p.https, "current"))
        wait_for(lambda: "the one before stays" in self.p.logtext(), "the bad pair refused")
        self.assertEqual(self.p.status().get("https"), "on")
        facts, _ = handshake(self.p, self.classic)
        self.assertEqual(facts["verify"], "ok")

    def test_acme_challenge_path(self):
        os.makedirs(os.path.join(self.p.run, "acme"), exist_ok=True)
        with open(os.path.join(self.p.run, "acme", "tok-EN_123"), "w") as f:
            f.write("tok-EN_123.thumb")
        chain, key = issue(self.pq, "mldsa", "ip:127.0.0.1")
        self.upload(chain, key)
        self.https_on()
        anon = Browser(self.p)
        # served over plain HTTP without pairing, even while everything else goes to HTTPS
        r = anon.get("/.well-known/acme-challenge/tok-EN_123")
        self.assertEqual((r.status, r.body), (200, "tok-EN_123.thumb"))
        for bad in ("nothere", "..%2Fstatus", "a.b", "", "x" * 200):
            self.assertEqual(anon.get("/.well-known/acme-challenge/" + bad).status, 404, bad)


class HttpsClock(unittest.TestCase):
    """an expired certificate, or a clock that is wrong: HTTPS stays, and plain HTTP still sends browsers there"""

    def test_expired(self):
        ca = make_ca("classic")
        chain, key = issue(ca, "p384", "ip:127.0.0.1")
        p = Phone(env={"T48_NOW": str(int(time.time()) + 200 * 86400)})
        try:
            os.makedirs(os.path.join(p.https, "current"))
            for name, data in (("chain.pem", chain), ("key.pem", key)):
                with open(os.path.join(p.https, "current", name), "wb") as f:
                    f.write(data)
            p.start()
            wait_for(lambda: p.status().get("https") == "on", "HTTPS on, the certificate out of date")
            self.assertEqual(Browser(p).get("/").status, 307)
            self.assertTrue(p.status()["url"].startswith("https://"))
            b = Browser(p, os.path.join(ca, "root.pem")).pair()
            r = b.get("/access")
            self.assertIn("Expired 20", r.body)
            self.assertIn("<span class='pill bad'>On</span>", r.body)
        finally:
            p.stop()
            shutil.rmtree(ca)

    def test_not_before_the_random_seed(self):
        ca = make_ca("classic")
        chain, key = issue(ca, "p384", "ip:127.0.0.1")
        p = Phone(env={"T48_NOSEED": "1"})
        try:
            os.makedirs(os.path.join(p.https, "current"))
            for name, data in (("chain.pem", chain), ("key.pem", key)):
                with open(os.path.join(p.https, "current", name), "wb") as f:
                    f.write(data)
            p.start()
            wait_for(lambda: p.status().get("https") == "seed", "waiting for the seed")
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", p.https_port), 1)
            b = Browser(p).pair()
            r = b.get("/access")
            self.assertEqual(r.status, 200)
            self.assertIn("Not served: random seed not saved yet.", r.body)
        finally:
            p.stop()
            shutil.rmtree(ca)


class FakeAcme:
    """A small ACME CA (RFC 8555) over HTTPS for the phone's client: it checks each request's
    shape (ES384, its nonce, its URL, the jwk then the kid), fetches the HTTP-01 answer from the
    phone and compares it with token.thumbprint, and issues with the test CA (tlstest sign).
    It does not check signatures; the real CA in tests/acme does."""

    def __init__(self, phone, ca, web_ca, fail_check=False, refuse_dns=False):
        self.phone, self.ca, self.fail_check, self.refuse_dns = phone, ca, fail_check, refuse_dns
        self.all_identifiers = []
        self.port = free_port()
        self.base = "https://127.0.0.1:%d" % self.port
        self.nonces, self.log, self.orders, self.thumb, self.problems = set(), [], 0, None, []
        self.identifiers, self.csrs = [], []
        fake = self

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def send(self, code, body=b"", ctype="application/json", headers=None):
                n = "n%d" % len(fake.nonces)
                fake.nonces.add(n)
                self.send_response(code)
                self.send_header("Replay-Nonce", n)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (headers or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(body)

            def do_GET(self):
                fake.log.append(("GET", self.path))
                if self.path == "/dir":
                    self.send(200, json.dumps({"newNonce": fake.base + "/nonce", "newAccount": fake.base + "/account",
                                               "newOrder": fake.base + "/order"}).encode())
                else:
                    self.send(404)

            def do_HEAD(self):
                fake.log.append(("HEAD", self.path))
                self.send(200 if self.path == "/nonce" else 404)

            def do_POST(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                try:
                    code, out, ctype, headers = fake.post(self.path, self.headers["Content-Type"], body)
                except AssertionError as e:
                    fake.problems.append("%s: %s" % (self.path, e))
                    code, out, ctype, headers = 400, b'{"detail":"bad request"}', "application/problem+json", {}
                self.send(code, out, ctype, headers)

        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(os.path.join(web_ca, "chain.pem"), os.path.join(web_ca, "key.pem"))
        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), H)
        self.srv.socket = ctx.wrap_socket(self.srv.socket, server_side=True)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()

    @staticmethod
    def b64d(s):
        return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))

    def post(self, path, ctype, body):
        assert ctype == "application/jose+json", "content type"
        jws = json.loads(body)
        prot = json.loads(self.b64d(jws["protected"]))
        payload = self.b64d(jws["payload"]).decode()
        assert prot["alg"] == "ES384", "alg"
        assert prot["nonce"] in self.nonces, "nonce"
        self.nonces.discard(prot["nonce"])
        assert prot["url"] == self.base + path, "url"
        assert len(self.b64d(jws["signature"])) == 96, "an ES384 signature is r and s, 48 bytes each"
        self.log.append(("POST", path))
        if path == "/account":
            jwk = prot["jwk"]
            assert "kid" not in prot and jwk["kty"] == "EC" and jwk["crv"] == "P-384", "jwk"
            canon = json.dumps({"crv": jwk["crv"], "kty": "EC", "x": jwk["x"], "y": jwk["y"]}, separators=(",", ":"))
            self.thumb = base64.urlsafe_b64encode(hashlib.sha256(canon.encode()).digest()).rstrip(b"=").decode()
            assert json.loads(payload)["termsOfServiceAgreed"] is True, "terms"
            return 201, b'{"status":"valid"}', "application/json", {"Location": self.base + "/acct/1"}
        assert prot.get("kid") == self.base + "/acct/1" and "jwk" not in prot, "kid"
        if path == "/order":
            ids = json.loads(payload)["identifiers"]
            self.all_identifiers.append(ids)
            if self.refuse_dns and any(i["type"] == "dns" for i in ids):
                return 400, b'{"type":"urn:ietf:params:acme:error:rejectedIdentifier","detail":"no such name"}', "application/problem+json", {}
            self.orders += 1
            self.identifiers = ids
            self.valid, self.cert = False, None
            return 201, self.order_json(), "application/json", {"Location": self.base + "/o/1"}
        if path == "/o/1":
            assert payload == "", "POST-as-GET"
            return 200, self.order_json(), "application/json", {}
        if path == "/authz/1":
            assert payload == "", "POST-as-GET"
            ch = {"type": "http-01", "url": self.base + "/chal/1", "token": "tok_%d" % self.orders,
                  "status": "valid" if self.valid else "pending"}
            if self.fail_check and self.valid is None:
                ch["status"], ch["error"] = "invalid", {"detail": "connection refused"}
            st = "valid" if self.valid else "invalid" if self.valid is None else "pending"
            return 200, json.dumps({"status": st, "identifier": self.identifiers[0],
                                    "challenges": [{"type": "dns-01", "url": self.base + "/x", "token": "t"}, ch]}).encode(), "application/json", {}
        if path == "/chal/1":
            assert payload == "{}", "challenge payload"
            got = urllib_get("http://127.0.0.1:%d/.well-known/acme-challenge/tok_%d" % (self.phone.port, self.orders))
            if self.fail_check or got != "tok_%d.%s" % (self.orders, self.thumb):
                self.valid = None
            else:
                self.valid = True
            return 200, b'{"status":"processing"}', "application/json", {"Retry-After": "0"}
        if path == "/finalize/1":
            csr = self.b64d(json.loads(payload)["csr"])
            f = tempfile.NamedTemporaryFile(delete=False)
            f.write(csr)
            f.close()
            self.csrs.append(csr)
            r = tlstest("sign", self.ca, f.name, 90)
            os.unlink(f.name)
            assert r.returncode == 0, r.stderr
            self.cert = r.stdout.encode()
            return 200, self.order_json(), "application/json", {}
        if path == "/cert/1":
            return 200, self.cert, "application/pem-certificate-chain", {}
        return 404, b'{"detail":"no such thing"}', "application/problem+json", {}

    def order_json(self):
        o = {"status": "valid" if self.cert else "ready" if self.valid else "pending", "identifiers": self.identifiers,
             "authorizations": [self.base + "/authz/1"], "finalize": self.base + "/finalize/1"}
        if self.cert:
            o["certificate"] = self.base + "/cert/1"
        return json.dumps(o).encode()


def urllib_get(url):
    import urllib.request
    try:
        with urllib.request.urlopen(url, timeout=10) as r:
            return r.read().decode()
    except OSError:
        return ""


class Acme(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pq = make_ca("mldsa")              # what the CA issues
        cls.web = make_ca("classic")           # the CA's own HTTPS certificate comes from here
        out = tempfile.mkdtemp(prefix="t48acmeweb-")
        r = tlstest("issue", cls.web, out, "p384", -60, 30, "ip:127.0.0.1")
        assert r.returncode == 0, r.stderr
        cls.web_leaf = out

    @classmethod
    def tearDownClass(cls):
        for d in (cls.pq, cls.web, cls.web_leaf):
            shutil.rmtree(d)

    def phone(self, env=None, fail_check=False, trust=True, refuse_dns=False):
        p = Phone(env=env)
        if trust:   # the CA's root, added as for SIP (Accounts, Advanced)
            os.makedirs(os.path.join(p.config, "certs"), exist_ok=True)
            shutil.copy(os.path.join(self.web, "root.pem"), os.path.join(p.config, "certs", "0123456789abcdef.pem"))
        ca = FakeAcme(p, self.pq, self.web_leaf, fail_check, refuse_dns)
        p.set("access", "acme", ca.base + "/dir")
        self.addCleanup(ca.close)
        self.addCleanup(p.stop)
        return p, ca

    def state(self, p):
        try:
            return dict(l.split("=", 1) for l in read(os.path.join(p.https, "state")).splitlines() if "=" in l)
        except FileNotFoundError:
            return {}

    def test_gets_a_certificate_and_serves_it(self):
        p, ca = self.phone()
        p.start()
        wait_for(lambda: p.status().get("https") == "on", "a certificate from the CA, served", 30)
        self.assertEqual(ca.problems, [])
        # only the address: 127.0.0.1's own name (localhost) does not count
        self.assertEqual(ca.identifiers, [{"type": "ip", "value": "127.0.0.1"}])
        self.assertEqual([x for x in ca.log if x[0] != "GET"][:4], [("HEAD", "/nonce"), ("POST", "/account"), ("POST", "/order"), ("POST", "/authz/1")])
        facts, _ = handshake(p, self.pq)
        self.assertEqual((facts["group"], facts["sigalg"], facts["peer_key"], facts["verify"]), ("X25519MLKEM768", "mldsa65", "ML-DSA-65", "ok"))
        st = self.state(p)
        self.assertEqual((st["source"], st["directory"], st["fails"], st["error"]), ("acme", ca.base + "/dir", "0", ""))
        # the key never left: the CA saw a CSR, and the phone's key matches what it serves
        self.assertEqual(oct(os.stat(os.path.join(p.https, "current", "key.pem")).st_mode & 0o777), "0o600")
        self.assertEqual(oct(os.stat(os.path.join(p.https, "acme-account.pem")).st_mode & 0o777), "0o600")
        self.assertNotIn(read(os.path.join(p.https, "current", "key.pem")).split("\n")[1].encode(), b"".join(ca.csrs))
        self.assertFalse(os.listdir(os.path.join(p.run, "acme")), "the HTTP-01 answer is taken away again")
        log = p.logtext()
        self.assertIn("acme: asking %s/dir for 127.0.0.1" % ca.base, log)
        self.assertIn("acme: certificate installed: 127.0.0.1, ML-DSA-65, expires", log)
        # nothing more is asked for while it is fresh
        n = ca.orders
        time.sleep(1.5)
        self.assertEqual(ca.orders, n)

    def test_renews_when_two_thirds_gone(self):
        p, ca = self.phone()
        p.start()
        wait_for(lambda: self.state(p).get("source") == "acme", "the first certificate", 30)
        first = read(os.path.join(p.https, "current", "chain.pem"))
        p.proc.terminate()
        p.proc.wait(5)
        p.logfile.close()
        # 61 days on: past two thirds of 90
        p.env = {"T48_NOW": str(int(time.time()) + 61 * 86400)}
        p.start()
        wait_for(lambda: read(os.path.join(p.https, "current", "chain.pem")) != first, "a new certificate", 30)
        self.assertEqual(ca.orders, 2)
        self.assertEqual(ca.problems, [])

    def test_a_failed_check_is_said_and_retried_later(self):
        p, ca = self.phone(fail_check=True)
        p.start()
        wait_for(lambda: self.state(p).get("fails") == "1" and p.status().get("acme") == "idle", "a failed try", 30)
        st = self.state(p)
        self.assertEqual(st["error"], "the CA could not check 127.0.0.1: connection refused")
        self.assertIn("acme: failed: the CA could not check 127.0.0.1", p.logtext())
        b = Browser(p).pair()
        self.assertIn("Request failed: the CA could not check 127.0.0.1: connection refused.", b.get("/access").body)
        # five minutes before the next try: not now
        n = ca.orders
        time.sleep(1.5)
        self.assertEqual(ca.orders, n)
        self.assertEqual(p.status().get("https"), "off")

    def test_an_untrusted_ca_is_refused(self):
        p, ca = self.phone(trust=False)
        p.start()
        wait_for(lambda: self.state(p).get("fails") == "1", "a failed try", 30)
        self.assertEqual(self.state(p)["error"], "CA certificate not trusted")
        self.assertEqual(ca.orders, 0)

    def test_no_keys_without_a_seeded_generator(self):
        p, ca = self.phone(env={"T48_NOSEED": "1"})
        p.start()
        wait_for(lambda: self.state(p).get("fails") == "1", "a failed try", 30)
        self.assertEqual(self.state(p)["error"], "random seed not saved yet")
        self.assertFalse(os.path.exists(os.path.join(p.https, "acme-account.pem")))
        self.assertEqual(ca.log, [])

    def test_a_dns_name_and_without_it(self):
        # the name the address resolves back to is asked for too (T48_DNS_NAME stands in for DNS), and the CSR
        # carries the names in subjectAltName only, with no common name
        p, ca = self.phone(env={"T48_DNS_NAME": "phone.example.com"})
        p.start()
        wait_for(lambda: self.state(p).get("source") == "acme", "a certificate", 30)
        self.assertEqual(ca.identifiers, [{"type": "ip", "value": "127.0.0.1"}, {"type": "dns", "value": "phone.example.com"}])
        self.assertEqual(ca.problems, [])
        csr = ca.csrs[-1]
        self.assertNotIn(bytes([0x06, 0x03, 0x55, 0x04, 0x03]), csr, "no common name")
        self.assertIn(b"phone.example.com", csr)

    def test_a_refused_name_falls_back_to_the_address(self):
        long_name = "a" * 70 + ".example.com"
        p, ca = self.phone(env={"T48_DNS_NAME": long_name}, refuse_dns=True)
        p.start()
        wait_for(lambda: self.state(p).get("source") == "acme", "a certificate for the address alone", 30)
        self.assertEqual(len(ca.all_identifiers), 2)
        self.assertEqual(ca.identifiers, [{"type": "ip", "value": "127.0.0.1"}])
        self.assertIn("again for 127.0.0.1 alone", p.logtext())

    def test_challenges_cleared(self):
        p, ca = self.phone(fail_check=True)
        os.makedirs(os.path.join(p.run, "acme"))
        with open(os.path.join(p.run, "acme", "leftover"), "w") as f:
            f.write("x")
        p.start()
        wait_for(lambda: self.state(p).get("fails") == "1" and p.status().get("acme") == "idle", "a failed try", 30)
        self.assertEqual(os.listdir(os.path.join(p.run, "acme")), [])

    def test_acme_directory_from_the_page(self):
        p = Phone().start()
        self.addCleanup(p.stop)
        b = Browser(p).pair()
        b.post("/access/acme", {"acme": "http://ca.example.com/acme/directory"})
        self.assertEqual(b.flash("/access"), (True, "Not saved: the ACME directory must be an https:// URL."))
        self.assertIsNone(p.get("access", "acme"))
        b.post("/access/acme", {"acme": " https://ca.example.com/acme/directory "})
        self.assertEqual(b.flash("/access"), (False, "ACME directory saved. Requesting a certificate."))
        self.assertEqual(p.get("access", "acme"), "https://ca.example.com/acme/directory")
        b.post("/access/acme", {"acme": ""})
        self.assertEqual(b.flash("/access"), (False, "ACME off. The certificate stays until removed or expired."))
        self.assertIsNone(p.get("access", "acme"))
        self.assertEqual(b.post("/access/acme", {"acme": "https://x.example"}, csrf=False).status, 403)


if __name__ == "__main__":
    if not os.path.exists(WEB):
        sys.exit("no %s: run make first" % WEB)
    unittest.main(verbosity=1)
