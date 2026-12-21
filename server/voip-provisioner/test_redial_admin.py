#!/usr/bin/env python3
"""Tests for redial_admin.py (the admin web page).

    python3 -m unittest test_redial_admin.py
"""

import http.client
import http.server
import json
import os
import re
import sys
import tempfile
import threading
import unittest
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import redial_admin as ra  # noqa: E402
import redial_provisioner as rp  # noqa: E402

PASSWORD = "correct horse battery"
CDR = '''"","1005","1006","redial-b-aaaaaaaaaaaa","x","PJSIP/1005-1","PJSIP/1006-2","Dial","PJSIP/1006,30","{d} 10:00:00","{d} 10:00:02","{d} 10:01:02",62,60,"ANSWERED","DOCUMENTATION","1.1",""
"","1006","1005","redial-b-bbbbbbbbbbbb","x","PJSIP/1006-3","PJSIP/1005-4","Dial","PJSIP/1005,30","{d} 11:00:00","","{d} 11:00:20",20,0,"NO ANSWER","DOCUMENTATION","1.2",""
'''


class AdminTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = self.tmp.name
        self.cfg_path = os.path.join(d, "config.json")
        cfg = {
            "sip_server": "voip.example.com", "port": 0, "circles": True,
            "state_path": os.path.join(d, "state.json"),
            "pjsip_path": os.path.join(d, "pjsip.conf"),
            "extensions_path": os.path.join(d, "extensions.conf"),
            "reload_commands": [[sys.executable, "-c", "pass"]],
            "exists_command": [sys.executable, "-c", "print('Unable to find object')"],
            "admin_password_hash": ra.hash_password(PASSWORD),
            "keys": [{"id": "home", "secret": "s" * 24, "label": "Home"}],
        }
        with open(self.cfg_path, "w") as f:
            json.dump(cfg, f)
        self.svc = rp.Service(self.cfg_path)
        with rp.locked_state(self.svc.cfg) as st:
            st["boards"] = {"aaaaaaaaaaaa": {"key_id": "home", "name": "Kitchen", "token": "t"},
                            "bbbbbbbbbbbb": {"key_id": "home", "name": "Garage", "token": "t"}}
            st["numbers"] = {"1005": {"board_id": "aaaaaaaaaaaa", "line": 0, "password": "p"},
                             "1006": {"board_id": "bbbbbbbbbbbb", "line": 0, "password": "p"}}
        self.cdr = os.path.join(d, "Master.csv")
        import time
        with open(self.cdr, "w") as f:
            f.write(CDR.format(d=time.strftime("%Y-%m-%d")))
        self._cdr, ra.CDR_PATH = ra.CDR_PATH, self.cdr
        self.admin = ra.Admin(self.svc)
        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ra.make_admin_handler(self.admin))
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.cookie = ""

    def tearDown(self):
        ra.CDR_PATH = self._cdr
        self.srv.shutdown()
        self.srv.server_close()
        self.tmp.cleanup()

    def req(self, method, path, form=None):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        body = urllib.parse.urlencode(form or {})
        headers = {"Content-Type": "application/x-www-form-urlencoded"}
        if self.cookie:
            headers["Cookie"] = self.cookie
        c.request(method, path, body if method == "POST" else None, headers)
        r = c.getresponse()
        data = r.read().decode()
        sc = r.getheader("Set-Cookie")
        if sc and sc.startswith("redial_admin=") and "Max-Age=0" not in sc:
            self.cookie = sc.split(";")[0]
        return r.status, r.getheader("Location"), data

    def login(self):
        st, loc, _ = self.req("POST", "/admin/login", {"password": PASSWORD})
        self.assertEqual((st, loc), (303, "/admin"))
        _, _, page = self.req("GET", "/admin")
        return re.search(r'name="csrf" value="([0-9a-f]+)"', page).group(1)

    def test_needs_login(self):
        st, _, page = self.req("GET", "/admin")
        self.assertIn("Sign in", page)
        self.assertNotIn("Kitchen", page)
        st, _, page = self.req("POST", "/admin/login", {"password": "wrong"})
        self.assertEqual(st, 403)
        for _ in range(5):
            self.req("POST", "/admin/login", {"password": "wrong"})
        st, _, page = self.req("POST", "/admin/login", {"password": PASSWORD})
        self.assertIn("Too many", page)                      # locked out, even with the right one

    def test_actions_need_csrf(self):
        self.login()
        st, _, page = self.req("POST", "/admin/board/revoke", {"board": "aaaaaaaaaaaa"})
        self.assertEqual(st, 403)
        with rp.locked_state(self.svc.cfg) as s:
            self.assertIn("aaaaaaaaaaaa", s["boards"])

    def test_dashboard_shows_boards_and_calls(self):
        self.login()
        _, _, page = self.req("GET", "/admin")
        self.assertIn("Kitchen", page)
        self.assertIn("Garage", page)
        self.assertIn("1:00", page)                       # 60 s of talk on Kitchen's answered call
        self.assertIn("no answer", page)
        self.assertIn('data-key="home.' + "s" * 24 + '"', page)       # Copy key

    def test_household_invite_and_circles(self):
        csrf = self.login()
        st, loc, _ = self.req("POST", "/admin/household/new", {"csrf": csrf, "label": "The Smiths", "max_boards": "3"})
        self.assertEqual((st, loc), (303, "/admin/invite?key=the-smiths"))
        _, _, page = self.req("GET", loc)
        key = next(k for k in json.load(open(self.cfg_path))["keys"] if k["id"] == "the-smiths")
        self.assertEqual(key["max_boards"], 3)
        self.assertIn(f"the-smiths.{key['secret']}", page)
        self.assertIn("https://voip.example.com", page)
        _, _, page = self.req("GET", "/admin")
        self.assertIn("Waiting for their first board", page)
        st, loc, _ = self.req("POST", "/admin/household/new", {"csrf": csrf, "label": "the smiths"})
        self.assertIn("already", urllib.parse.unquote(loc))             # no second Smiths key
        self.assertEqual(sum(k["label"].lower() == "the smiths" for k in json.load(open(self.cfg_path))["keys"]), 1)

        self.req("POST", "/admin/circle/new", {"csrf": csrf, "name": "Friends"})
        with rp.locked_state(self.svc.cfg) as s:
            cid = next(iter(s["circles"]))
        self.req("POST", "/admin/circle/add", {"csrf": csrf, "circle": cid, "board": "aaaaaaaaaaaa"})
        st, _, page = self.req("POST", "/admin/invite", {"csrf": csrf, "key": "the-smiths", "circle": cid})
        code = re.search(r"invite code ([A-Z2-9]{4}-[A-Z2-9]{4})", page).group(1)
        self.assertIn("555 1005", page)                   # our numbers, from the circle
        with rp.locked_state(self.svc.cfg) as s:
            self.assertIn(rp.invite_hash(code.replace("-", "")), s["invites"])
        self.assertIn("redial-b-aaaaaaaaaaaa", open(os.path.join(self.tmp.name, "extensions.conf")).read())

        with rp.locked_state(self.svc.cfg) as s:
            s["numbers"]["1005"]["label"] = "Sam's kitchen"
        self.req("POST", "/admin/circle/listed", {"csrf": csrf, "circle": cid, "board": "aaaaaaaaaaaa"})
        with rp.locked_state(self.svc.cfg) as s:
            self.assertEqual(rp.member_info(s["circles"][cid], "aaaaaaaaaaaa"), {"listed": False})
        _, _, page = self.req("GET", "/admin")
        self.assertIn("1005 <b>Sam&#x27;s kitchen</b>", page)

        self.req("POST", "/admin/circle/remove", {"csrf": csrf, "circle": cid, "board": "aaaaaaaaaaaa"})
        with rp.locked_state(self.svc.cfg) as s:
            self.assertEqual(s["circles"][cid]["members"], [])
        self.req("POST", "/admin/circle/delete", {"csrf": csrf, "circle": cid})
        with rp.locked_state(self.svc.cfg) as s:
            self.assertEqual(s["circles"], {})

    def test_remove_board_and_key(self):
        csrf = self.login()
        st, loc, _ = self.req("POST", "/admin/board/revoke", {"csrf": csrf, "board": "aaaaaaaaaaaa"})
        self.assertEqual(st, 303)
        with rp.locked_state(self.svc.cfg) as s:
            self.assertNotIn("aaaaaaaaaaaa", s["boards"])
            self.assertNotIn("1005", s["numbers"])
        self.req("POST", "/admin/key/delete", {"csrf": csrf, "key": "home"})
        self.assertEqual(json.load(open(self.cfg_path))["keys"], [])

    def test_sign_out(self):
        csrf = self.login()
        self.req("POST", "/admin/logout", {"csrf": csrf})
        _, _, page = self.req("GET", "/admin")
        self.assertIn("Sign in", page)


if __name__ == "__main__":
    unittest.main()
