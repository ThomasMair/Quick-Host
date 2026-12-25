// Findet USB-Laufwerke, bindet sie ein und nimmt sie wieder aus dem System.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace qh {

struct Drive {
    std::string id;       // Bleibt nach dem Umstecken gleich
    std::string dev;      // z. B. "sda1"
    std::string label;
    std::string fsType, fsName;
    std::string kind;     // "USB-Stick", "SSD", "Festplatte", "Speicherkarte"
    std::string model;
    std::string speed;
    std::string state;    // "ok", "ejecting", "ejected", "inuse", "unsupported", "error"
    std::string note;
    std::string mountPath;
    uint64_t size = 0;
    uint64_t maxFile = 0; // Groesste erlaubte Datei, 0 = keine Grenze
    bool readOnly = false;
    int root = -1;        // Verzeichnis-Deskriptor des eingebundenen Laufwerks

    std::atomic<bool> closing{false};
    std::atomic<int> transfers{0};
    std::atomic<bool> dirty{false};
    std::mutex mutate;    // Umbenennen, Loeschen und Abschliessen nacheinander

    // Namen wie "a:b" oder "a?" sind hier verboten.
    bool windowsNames() const { return fsType != "ext4" && fsType != "btrfs" && fsType != "xfs"; }
    ~Drive();
};

using DrivePtr = std::shared_ptr<Drive>;

class DriveManager {
public:
    // Legt den Arbeitsbereich im RAM an. Liefert eine Fehlermeldung oder "".
    std::string prepare();
    void run();       // Endlosschleife der Ueberwachung
    void shutdown();  // Schreibt alles auf die Laufwerke und haengt sie aus

    std::vector<DrivePtr> list();
    DrivePtr find(const std::string& id);  // Nur eingebundene Laufwerke
    // Beide liefern eine Fehlermeldung oder "".
    std::string eject(const std::string& id, bool force);
    std::string remount(const std::string& id);

    std::string startError;

private:
    struct Disk {
        std::string name, stamp;
        bool ready = false;    // Erst beim zweiten Durchlauf einbinden
        bool ejected = false;
        int64_t retryAt = 0;
        std::vector<DrivePtr> drives;
    };

    void scan();
    void attach(Disk& disk);
    DrivePtr attachPart(const std::string& disk, const std::string& part, const DrivePtr& info);
    static void detach(Disk& disk);
    bool mountDrive(Drive& d, const std::string& node);
    void flushIdle();
    int openEvents();

    std::mutex mutex_;       // Schuetzt disks_
    std::mutex scanMutex_;   // Ein Umbau zur Zeit
    std::map<std::string, Disk> disks_;
    std::atomic<bool> stopping_{false};
    unsigned mountCounter_ = 0;
    bool allowAll_ = false;
};

}  // namespace qh
