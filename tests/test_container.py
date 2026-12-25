"""Prueft das fertige Image mit echten Dateisystemen auf simulierten Laufwerken.

Braucht Linux auf arm64, root, Docker und das Kernelmodul scsi_debug.
"""
import glob
import hashlib
import io
import json
import os
import subprocess
import threading
import time
import zipfile

from client import Client, expect

PASSWORD = "test-passwort-äöü"
MB = 1 << 20
FORMATS = {
    "EXFAT": ("mkfs.exfat -L EXFAT {}", "fsck.exfat -n {}"),
    "FAT32": ("mkfs.vfat -F 32 -n FAT32 {}", "fsck.vfat -n {}"),
    "NTFS": ("mkfs.ntfs -F -Q -L NTFS {}", "ntfsfix -n {}"),
    "EXT4": ("mkfs.ext4 -F -q -L EXT4 {}", "e2fsck -fn {}"),
}


def sh(command, check=True):
    done = subprocess.run(command, shell=True, capture_output=True, text=True)
    if check and done.returncode:
        raise AssertionError(f"{command}\n{done.stdout}{done.stderr}")
    return done.stdout.strip()


def step(text):
    print(f"[{time.strftime('%H:%M:%S')}] {text}", flush=True)


def debug_disks():
    """Alle simulierten Platten als {scsi-host: geraetename}."""
    out = {}
    for path in glob.glob("/sys/block/sd*"):
        real = os.path.realpath(path)
        if "/pseudo_" in real or "/adapter" in real:
            host = next(p for p in real.split("/") if p.startswith("host"))
            out[host] = os.path.basename(path)
    return out


def unplug(host):
    with open(f"/sys/block/{debug_disks()[host]}/device/delete", "w") as f:
        f.write("1")


def plug(host):
    with open(f"/sys/class/scsi_host/{host}/scan", "w") as f:
        f.write("- - -")


def check_access(c):
    step("Anmeldung und Schutz")
    assert c.raw("GET", "/api/drives")[0] == 401
    assert c.raw("GET", "/", headers={"Host": "fremd.example"})[0] == 421
    assert c.raw("GET", "/")[0] == 200
    assert b"Quick Host" in c.raw("GET", "/")[2]
    assert c.raw("POST", "/api/login", {"password": PASSWORD}, marker=False)[0] == 403
    other = {"X-Forwarded-For": "203.0.113.9"}
    codes = [c.raw("POST", "/api/login", {"password": "falsch"}, headers=other)[0] for _ in range(6)]
    assert codes == [403] * 5 + [429], codes
    assert "HttpOnly" in c.login(PASSWORD)
    good = c.cookie
    c.cookie = good[:-1] + ("0" if good[-1] != "0" else "1")
    assert c.raw("GET", "/api/drives")[0] == 401
    c.cookie = good


def check_files(c, label):
    d = c.drive(label)
    step(f"{label}: Dateien ({d['fs']}, {d['free'] // MB} MB frei)")
    drive = d["id"]
    assert not d["readOnly"] and 0 < d["free"] <= d["total"], d

    # Grosse Datei mit abgerissener Verbindung mitten im Stueck
    data = os.urandom(110 * MB)
    info = c.start(drive, "Gro\u00df \u4f60\u597d \U0001F600.bin", len(data))
    assert info["offset"] == 0
    c.put_and_cut(info["id"], 0, data[:37 * MB], 64 * MB)
    time.sleep(1)
    again = c.start(drive, "Gro\u00df \u4f60\u597d \U0001F600.bin", len(data))
    assert again["id"] == info["id"] and 0 < again["offset"] <= 37 * MB, again
    assert not any(n.endswith(".bin") for n in c.names(drive)), "halbe Datei sichtbar"
    assert c.api("GET", "uploads", drive=drive)[0]["size"] == len(data)
    wrong = expect(409, "offset", c.put, info["id"], again["offset"] + 1, b"x")
    assert wrong["offset"] == again["offset"]
    offset = again["offset"]
    while offset < len(data):
        offset = c.put(info["id"], offset, data[offset:offset + 64 * MB])
    name = c.api("POST", "upload/finish", id=info["id"])["name"]
    assert c.api("POST", "upload/finish", id=info["id"])["name"] == name, "zweites Abschliessen"
    assert c.digest(drive, name) == hashlib.sha256(data).hexdigest()
    entry = c.names(drive)[name]
    assert entry["s"] == len(data) and abs(entry["t"] - 1700000000) <= 2, entry

    # Download fortsetzen
    status, head, part = c.download(drive, name, {"Range": "bytes=1000-"})
    assert status == 206 and part == data[1000:]
    status, head, part = c.download(drive, name, {"Range": "bytes=-5", "If-Range": head["ETag"]})
    assert status == 206 and part == data[-5:]
    assert head["Content-Range"] == f"bytes {len(data) - 5}-{len(data) - 1}/{len(data)}"
    assert c.download(drive, name, {"Range": "bytes=5-", "If-Range": '"alt"'})[0] == 200
    assert c.download(drive, name, {"Range": f"bytes={len(data)}-"})[0] == 416

    begin = time.time()
    for i in range(100):
        c.upload(drive, f"klein {i}.txt", b"x" * 5000, folder="Viele", create=1)
    print(f"  100 kleine Dateien in {time.time() - begin:.1f} s")
    c.api("POST", "delete", drive=drive, path="", name="Viele")

    # Namen, Ordner, Konflikte
    assert c.upload(drive, "leer.txt", b"", folder="A/B", create=1) == "leer.txt"
    c.upload(drive, "a.txt", b"eins")
    old = expect(409, "exists", c.start, drive, "a.txt", 4)
    assert old["size"] == 4
    assert c.upload(drive, "a.txt", b"zwei", conflict="keep") == "a (2).txt"
    assert c.upload(drive, "a.txt", b"drei!", conflict="replace") == "a.txt"
    assert c.download(drive, "a.txt")[2] == b"drei!"
    assert c.upload(drive, "was?.txt", b"x") == ("was?.txt" if label == "EXT4" else "was_.txt")
    c.api("POST", "mkdir", drive=drive, path="A", name="Neu")
    expect(409, "exists", c.api, "POST", "mkdir", drive=drive, path="A", name="Neu")
    c.api("POST", "rename", drive=drive, path="", name="a.txt", to="A.txt")
    expect(409, "exists", c.api, "POST", "rename", drive=drive, path="", name="A.txt", to="a (2).txt")
    assert "A.txt" in c.names(drive) and "a.txt" not in c.names(drive)

    # Nichts ausserhalb des Laufwerks
    for bad in ("../../quickhost", "A/../../x", ".quickhost/x", "/etc/passwd"):
        assert c.download(drive, bad)[0] == 404, bad
    for bad in ("..", "A/..", ".quickhost"):
        expect(404, "not_found", c.api, "POST", "delete", drive=drive, path="", name=bad)
    assert not c.api("GET", "uploads", drive=drive)

    # ZIP
    status, _, packed = c.raw("POST", "/api/zip", {"drive": drive, "path": "", "name": ["A", name, "A.txt"]}, marker=False)
    with zipfile.ZipFile(io.BytesIO(packed)) as z:
        assert z.testzip() is None
        assert {"A/", "A/B/", "A/Neu/", "A/B/leer.txt", name, "A.txt"} == set(z.namelist()), z.namelist()
        assert z.read("A.txt") == b"drei!"

    # Grenzen
    expect(507, "full", c.start, drive, "riesig.bin", 3 << 30)
    if label == "FAT32":
        expect(413, "too_big", c.start, drive, "riesig.bin", 5 << 30)
    assert not c.api("GET", "uploads", drive=drive)

    free = c.drive(label)["free"]
    c.api("POST", "delete", drive=drive, path="", name=["A", name])
    assert "A" not in c.names(drive) and name not in c.names(drive)
    assert c.drive(label)["free"] - free >= 100 * MB, "Platz nicht frei geworden"


def check_unplug(c, label, host):
    step(f"{label}: beim Schreiben abziehen")
    d = c.drive(label)
    data = os.urandom(150 * MB)
    info = c.start(d["id"], "zug.bin", len(data))
    first = c.put(info["id"], 0, data[:64 * MB])
    result = {}

    def write():
        # Langsam senden, damit das Laufwerk sicher mittendrin verschwindet
        try:
            conn = c.connect()
            conn.putrequest("PUT", f"/api/upload?id={info['id']}&offset={first}", skip_host=True)
            for k, v in {"Host": c.host, "Cookie": c.cookie, "X-Quickhost": "1", "Content-Length": 64 * MB}.items():
                conn.putheader(k, str(v))
            conn.endheaders()
            for i in range(64):
                conn.send(data[first + i * MB:first + (i + 1) * MB])
                time.sleep(0.05)
            res = conn.getresponse()
            result["status"], result["body"] = res.status, json.loads(res.read())
        except OSError as err:
            result["status"] = repr(err)

    t = threading.Thread(target=write)
    t.start()
    time.sleep(1.2)
    unplug(host)
    t.join(60)
    assert result.get("status") != 200, result
    end = time.time() + 10
    while any(x["label"] == label for x in c.drives()):
        assert time.time() < end, "abgezogenes Laufwerk noch da"
        time.sleep(0.2)
    expect(503, "drive", c.start, d["id"], "zug.bin", len(data))

    plug(host)
    back = c.drive(label)
    assert back["id"] == d["id"]
    if back["readOnly"]:
        # NTFS sperrt sich nach dem Abziehen selbst, bis Windows es geprueft hat.
        assert label == "NTFS" and "Windows" in back["note"], back
        step(f"{label}: danach nur lesbar, wie vorgesehen")
        return
    again = c.start(d["id"], "zug.bin", len(data))
    step(f"{label}: geht bei {again['offset'] // MB} MB weiter")
    assert first <= again["offset"] < first + 64 * MB, again
    c.upload(d["id"], "zug.bin", data)
    assert c.digest(d["id"], "zug.bin") == hashlib.sha256(data).hexdigest()


def check_eject(c, label, host, fsck):
    step(f"{label}: sicher entfernen")
    d = c.drive(label)
    c.upload(d["id"], "zuletzt.txt", b"da")
    c.api("POST", "eject", drive=d["id"])
    c.drive(label, "ejected")
    expect(503, "drive", c.api, "GET", "list", drive=d["id"], path="")
    device = "/dev/" + debug_disks()[host]
    os.close(os.open(device, os.O_RDONLY | os.O_EXCL))  # Niemand benutzt es mehr
    print(sh(fsck.format(device)))
    c.api("POST", "mount", drive=d["id"])
    c.drive(label)
    assert c.download(d["id"], "zuletzt.txt")[2] == b"da"


def check_host_disk(c, host):
    step("Vom Pi selbst benutzte Platte bleibt tabu")
    unplug(host)
    time.sleep(3)
    os.makedirs("/tmp/hostmount", exist_ok=True)
    # Einbinden, bevor Quick Host sie sieht: Container kurz anhalten
    sh("docker pause quickhost")
    plug(host)
    time.sleep(2)
    device = "/dev/" + debug_disks()[host]
    sh(f"mount {device} /tmp/hostmount")
    sh("docker unpause quickhost")
    end = time.time() + 20
    while not (found := [d for d in c.drives() if d["state"] == "inuse"]):
        assert time.time() < end, c.drives()
        time.sleep(0.5)
    expect(503, "drive", c.api, "GET", "list", drive=found[0]["id"], path="")
    sh("umount /tmp/hostmount")


def main():
    hosts = sorted(debug_disks())
    assert len(hosts) >= len(FORMATS), f"scsi_debug-Platten fehlen: {hosts}"
    where = dict(zip(FORMATS, hosts))
    sh("docker stop quickhost")  # Sonst sind die Platten belegt
    for label, host in where.items():
        sh(FORMATS[label][0].format("/dev/" + debug_disks()[host]))
        unplug(host)
    sh("docker start quickhost")
    c = Client()
    end = time.time() + 20
    while True:
        try:
            c.raw("GET", "/api/state")
            break
        except OSError:
            assert time.time() < end, "Server startet nicht"
            time.sleep(0.3)
    check_access(c)
    assert not [d for d in c.drives() if d["label"] in where], c.drives()

    for host in where.values():
        plug(host)
    for label in where:
        check_files(c, label)

    pid = sh("docker inspect -f '{{.State.Pid}}' quickhost")
    peak = int(next(x for x in open(f"/proc/{pid}/status") if x.startswith("VmHWM")).split()[1])
    step(f"Speicherspitze: {peak // 1024} MB")
    assert peak < 40 * 1024
    assert sh("docker diff quickhost") == "", sh("docker diff quickhost")

    for label, host in where.items():
        check_eject(c, label, host, FORMATS[label][1])
    for label, host in where.items():
        check_unplug(c, label, host)
    check_host_disk(c, where["EXT4"])

    step("Sauber beenden")
    begin = time.time()
    sh("docker stop -t 20 quickhost")
    assert time.time() - begin < 8 and sh("docker inspect -f '{{.State.ExitCode}}' quickhost") == "0"
    step("Alles bestanden")


if __name__ == "__main__":
    main()
