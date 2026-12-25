"""Kleiner Client fuer die Schnittstelle von Quick Host, nur mit Python-Bordmitteln."""
import hashlib
import http.client
import json
import time
from urllib.parse import urlencode

HOST = "maschinenbau-mair.de"


class Failed(Exception):
    def __init__(self, status, body):
        super().__init__(f"{status} {body}")
        self.status, self.body, self.code = status, body, body.get("error")


class Client:
    def __init__(self, address="127.0.0.1", port=8090, host=HOST):
        self.address, self.port, self.host = address, port, host
        self.cookie = ""

    def connect(self, timeout=60):
        return http.client.HTTPConnection(self.address, self.port, timeout=timeout)

    def raw(self, method, path, params=None, body=None, headers=None, marker=True):
        head = {"Host": self.host}
        if self.cookie:
            head["Cookie"] = self.cookie
        if marker:
            head["X-Quickhost"] = "1"
        if params and method in ("GET", "HEAD", "PUT"):
            path += "?" + urlencode(params, doseq=True)
        elif params is not None:
            body = urlencode(params, doseq=True)
            head["Content-Type"] = "application/x-www-form-urlencoded"
        elif method == "POST" and body is None:
            body = ""
        head.update(headers or {})
        conn = self.connect()
        try:
            conn.request(method, path, body=body, headers=head)
            res = conn.getresponse()
            return res.status, dict(res.getheaders()), res.read()
        finally:
            conn.close()

    def api(self, method, endpoint, /, **params):
        status, _, data = self.raw(method, "/api/" + endpoint, params)
        body = json.loads(data)
        if status != 200:
            raise Failed(status, body)
        return body

    def login(self, password):
        status, head, data = self.raw("POST", "/api/login", {"password": password})
        if status != 200:
            raise Failed(status, json.loads(data))
        self.cookie = head["Set-Cookie"].split(";")[0]
        return head["Set-Cookie"]

    def drives(self):
        return self.api("GET", "drives")["drives"]

    def drive(self, label, state="ok", timeout=20):
        end = time.time() + timeout
        while True:
            found = [d for d in self.drives() if d["label"] == label and d["state"] == state]
            if found:
                return found[0]
            if time.time() > end:
                raise AssertionError(f"{label} nicht im Zustand {state}: {self.drives()}")
            time.sleep(0.3)

    def names(self, drive, path=""):
        return {e["n"]: e for e in self.api("GET", "list", drive=drive, path=path)}

    def start(self, drive, name, size, folder="", mtime=1700000000, **more):
        return self.api("POST", "upload/start", drive=drive, dir=folder, name=name, size=size,
                        mtime=mtime, client="test", **more)

    def put(self, upload, offset, data):
        status, _, body = self.raw("PUT", "/api/upload", {"id": upload, "offset": offset}, data)
        body = json.loads(body)
        if status != 200:
            raise Failed(status, body)
        return body["offset"]

    def put_and_cut(self, upload, offset, data, announce):
        """Kuendigt `announce` Bytes an, sendet nur `data` und trennt die Verbindung."""
        conn = self.connect()
        conn.putrequest("PUT", "/api/upload?" + urlencode({"id": upload, "offset": offset}), skip_host=True)
        for k, v in {"Host": self.host, "Cookie": self.cookie, "X-Quickhost": "1",
                     "Content-Length": str(announce)}.items():
            conn.putheader(k, v)
        conn.endheaders()
        conn.send(data)
        conn.close()

    def upload(self, drive, name, data, folder="", piece=None, **more):
        info = self.start(drive, name, len(data), folder, **more)
        offset, piece = info["offset"], piece or info["piece"]
        while offset < len(data):
            offset = self.put(info["id"], offset, data[offset:offset + piece])
        return self.api("POST", "upload/finish", id=info["id"])["name"]

    def download(self, drive, path, headers=None):
        return self.raw("GET", "/api/download", {"drive": drive, "path": path}, headers=headers)

    def digest(self, drive, path):
        status, _, data = self.download(drive, path)
        assert status == 200, status
        return hashlib.sha256(data).hexdigest()


def expect(status, code, call, /, *args, **kwargs):
    try:
        call(*args, **kwargs)
    except Failed as err:
        assert (err.status, err.code) == (status, code), f"erwartet {status} {code}, bekommen {err}"
        return err.body
    raise AssertionError(f"erwartet {status} {code}, aber es hat geklappt")
