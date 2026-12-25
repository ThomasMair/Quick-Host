# Quick Host

Quick Host gibt jeden USB-Stick und jede USB-Festplatte, die am Raspberry Pi 5 steckt, über den Browser frei. Wer das Passwort kennt, kann Dateien hochladen, herunterladen, umbenennen und löschen.

- Laufwerke erscheinen nach wenigen Sekunden von selbst, mit Typ, Dateisystem und freiem Platz.
- Unterstützt exFAT, NTFS, FAT32 und ext2/3/4, außerdem Btrfs, XFS und (nur lesend) HFS+.
- Große Uploads gehen in Stücken direkt auf das Laufwerk und nach einem Abbruch an derselben Stelle weiter. Downloads lassen sich ebenfalls fortsetzen.
- Ein einzelnes C++-Programm ohne weitere Bibliotheken, das Image ist unter 1 MB groß.
- Der Container ist schreibgeschützt. Auf der SD-Karte des Pi landet nur das Image selbst.

## Bauen (Windows)

`quickhost-bauen.ps1` mit PowerShell ausführen, oder `quickhost-bauen.cmd` doppelklicken (die `.ps1` muss daneben liegen). Das Fenster bleibt offen und zeigt das Ergebnis oder den Fehler.

Das Skript allein genügt: Fehlen `src` und `web` daneben, holt es den aktuellen Stand selbst von GitHub. Liegen sie daneben, baut es genau diese Dateien.

Docker oder WSL sind nicht nötig. Beim ersten Mal lädt das Skript den Compiler [Zig](https://ziglang.org) (ca. 100 MB). Danach liegen im Ordner `ausgabe` das Image `quickhost-arm64.tar`, die `docker-compose.yml` und das `Caddyfile`.

## Installieren (Raspberry Pi)

1. `quickhost-arm64.tar` in den Ordner mit deiner `docker-compose.yml` kopieren und laden:

   ```sh
   docker load -i quickhost-arm64.tar
   ```

2. Aus der [docker-compose.yml](docker-compose.yml) den Block `quickhost:` unter dein vorhandenes `services:` kopieren und bei `PASSWORD` dein Passwort eintragen. Bei `caddy` muss unter `depends_on` nun `quickhost` stehen.

3. Im `Caddyfile` den bisherigen Eintrag für die Domain ersetzen:

   ```
   maschinenbau-mair.de {
       reverse_proxy quickhost:8090
   }
   ```

4. Starten:

   ```sh
   docker compose up -d
   docker compose restart caddy
   ```

## Gut zu wissen

- **Abziehen:** Vorher in der Oberfläche auf „Sicher entfernen“ klicken. Wer beim Schreiben abzieht, riskiert wie an jedem PC Schäden am Dateisystem.
- **NTFS:** Wurde ein NTFS-Laufwerk beim Schreiben abgezogen, ist es danach nur lesbar, bis Windows es geprüft hat. Für Sticks ist exFAT die bessere Wahl.
- **FAT32:** Eine Datei darf höchstens 4 GB groß sein.
- **Unterbrochene Uploads** liegen im versteckten Ordner `.quickhost` auf dem Laufwerk und werden nach sieben Tagen gelöscht.
- **Platten des Pi:** Laufwerke, die der Pi selbst oder ein anderer Dienst eingebunden hat, werden nicht freigegeben. SD-Karte und NVMe sind für den Container gesperrt.
- **Rechte:** Zum Einbinden braucht der Container `SYS_ADMIN`. Er sollte deshalb nur über Caddy erreichbar sein und keinen eigenen Port veröffentlichen.
- **Passwort ändern:** In der `docker-compose.yml` ändern und `docker compose up -d` ausführen. Alle Anmeldungen werden dabei ungültig.

## Tests

Die Tests liegen in `tests/` und laufen von Hand auf einem Linux-Rechner mit arm64, root und Docker:

- `test_container.py` prüft das fertige Image mit allen vier Dateisystemen auf simulierten Laufwerken (Kernelmodul `scsi_debug`), mit abgerissenen Uploads und abgezogenen Laufwerken.
- `test_caddy.py` prüft den Weg über Caddy mit HTTPS.
- `test_usb.sh` steckt in einer virtuellen Maschine echte USB-Geräte ein und aus.

Nicht auf dem Raspberry Pi mit den richtigen Laufwerken ausführen: Die Tests formatieren die simulierten Platten.
