"""Prueft den Weg ueber Caddy: HTTPS, HTTP/2 und grosse Uploads."""
import hashlib
import json
import os
import subprocess
import time

HOST = "maschinenbau-mair.de"
BASE = ["curl", "-sSk", "--resolve", f"{HOST}:8443:127.0.0.1", "-b", "/tmp/jar", "-c", "/tmp/jar",
        "-H", "X-Quickhost: 1", "-m", "60"]


def curl(*args):
    done = subprocess.run([*BASE, *args], capture_output=True)
    return done.returncode, done.stdout


def main():
    for _ in range(40):
        code, out = curl(f"https://{HOST}:8443/api/state")
        if code == 0 and out.startswith(b"{"):
            break
        time.sleep(0.5)
    assert json.loads(out) == {"loggedIn": False, "configured": True}, out
    _, head = curl("-i", "--data-urlencode", "password=test-passwort-äöü", f"https://{HOST}:8443/api/login")
    head = head.decode()
    assert head.startswith("HTTP/2 200") and "Secure" in head and "SameSite=Strict" in head, head

    # Erste simulierte Platte formatieren; Quick Host erkennt das nach dem Umstecken
    from test_container import debug_disks, plug, sh, unplug
    host = sorted(debug_disks())[0]
    sh(f"mkfs.exfat -L CADDY /dev/{debug_disks()[host]}")
    unplug(host)
    time.sleep(3)
    plug(host)
    for _ in range(40):
        drives = json.loads(curl(f"https://{HOST}:8443/api/drives")[1])["drives"]
        drive = next((d for d in drives if d["label"] == "CADDY" and d["state"] == "ok"), None)
        if drive:
            break
        time.sleep(0.5)
    assert drive, drives

    data = os.urandom(100 << 20)
    info = json.loads(curl("-d", f"drive={drive['id']}&dir=&name=caddy.bin&size={len(data)}&mtime=1&client=c",
                           f"https://{HOST}:8443/api/upload/start")[1])
    begin, offset = time.time(), 0
    while offset < len(data):
        with open("/tmp/piece", "wb") as f:
            f.write(data[offset:offset + info["piece"]])
        answer = json.loads(curl("-T", "/tmp/piece", f"https://{HOST}:8443/api/upload?id={info['id']}&offset={offset}")[1])
        offset = answer["offset"]
    print(f"Upload ueber Caddy: {100 / (time.time() - begin):.0f} MB/s")
    print(curl("-d", f"id={info['id']}", f"https://{HOST}:8443/api/upload/finish")[1])
    begin = time.time()
    curl("-o", "/tmp/back", f"https://{HOST}:8443/api/download?drive={drive['id']}&path=caddy.bin")
    print(f"Download ueber Caddy: {100 / (time.time() - begin):.0f} MB/s")
    with open("/tmp/back", "rb") as f:
        assert hashlib.sha256(f.read()).digest() == hashlib.sha256(data).digest()
    print("Caddy in Ordnung")


if __name__ == "__main__":
    main()
