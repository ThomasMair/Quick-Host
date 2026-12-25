"""Steckt USB-Geraete in der virtuellen Maschine von test_usb.sh ein und aus."""
import hashlib
import json
import os
import socket
import sys
import threading
import time

from client import Client, expect

MB = 1 << 20


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.file = self.sock.makefile("r")
        self.file.readline()
        self.run("qmp_capabilities")

    def run(self, command, **arguments):
        self.sock.sendall(json.dumps({"execute": command, "arguments": arguments}).encode() + b"\n")
        while True:
            answer = json.loads(self.file.readline())
            if "error" in answer:
                raise AssertionError(answer)
            if "return" in answer:
                return


def main():
    work = sys.argv[1]
    c = Client(port=8091)
    end = time.time() + 150
    while True:
        try:
            c.login("usb")
            break
        except OSError:
            assert time.time() < end, "virtuelle Maschine startet nicht"
            time.sleep(1)
    print("Maschine laeuft")
    qmp = Qmp(work + "/qmp")
    for name in ("stick", "fat"):
        qmp.run("blockdev-add", **{"driver": "raw", "node-name": name,
                                   "file": {"driver": "file", "filename": f"{work}/{name}.img"}})
    time.sleep(3)
    assert c.drives() == [], f"Interne Platte wird angeboten: {c.drives()}"
    print("Interne Platte wird nicht angeboten")

    def plug(name):
        qmp.run("device_add", driver="usb-storage", id=name, drive=name, bus="xhci.0", removable=True)

    begin = time.time()
    plug("stick")
    stick = c.drive("STICK", timeout=30)
    print(f"Stick nach {time.time() - begin:.1f} s erkannt: {stick}")
    assert stick["kind"] == "USB-Stick" and stick["fs"] == "exFAT" and stick["speed"].startswith("USB"), stick

    plug("fat")
    fat = c.drive("PARTITION", timeout=30)
    assert fat["fs"] == "FAT32" and fat["maxFile"] == 0xFFFFFFFF, fat
    c.upload(fat["id"], "Größe.txt", b"zweites Laufwerk")

    data = os.urandom(100 * MB)
    info = c.start(stick["id"], "zug.bin", len(data))
    first = c.put(info["id"], 0, data[:64 * MB])
    failed = []

    def write():
        try:
            c.put(info["id"], first, data[first:])
        except Exception as err:  # noqa: BLE001 - jede Art von Abbruch ist hier recht
            failed.append(err)

    t = threading.Thread(target=write)
    t.start()
    time.sleep(0.3)
    qmp.run("device_del", id="stick")
    t.join(90)
    assert failed, "Der Upload lief trotz abgezogenem Stick durch"
    end = time.time() + 15
    while any(d["label"] == "STICK" for d in c.drives()):
        assert time.time() < end, "abgezogener Stick noch da"
        time.sleep(0.3)
    assert c.download(fat["id"], "Größe.txt")[2] == b"zweites Laufwerk"
    print("Stick beim Schreiben abgezogen, zweites Laufwerk arbeitet weiter")

    plug("stick")
    assert c.drive("STICK", timeout=30)["id"] == stick["id"]
    again = c.start(stick["id"], "zug.bin", len(data))
    assert first <= again["offset"] <= len(data), again
    c.upload(stick["id"], "zug.bin", data)
    assert c.digest(stick["id"], "zug.bin") == hashlib.sha256(data).hexdigest()
    print(f"Upload ging bei {again['offset'] // MB} MB weiter und ist vollstaendig")

    c.api("POST", "eject", drive=stick["id"])
    c.drive("STICK", "ejected")
    qmp.run("device_del", id="stick")
    time.sleep(3)
    assert not [d for d in c.drives() if d["label"] == "STICK"]
    expect(503, "drive", c.api, "GET", "list", drive=stick["id"], path="")
    print("USB in Ordnung")
    qmp.run("quit")


if __name__ == "__main__":
    main()
