#include "drives.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <set>

#include "fsprobe.h"
#include "util.h"

namespace qh {

namespace {

const std::string kBase = "/run/quickhost";
const std::string kDev = kBase + "/dev/";
const std::string kMnt = kBase + "/mnt/";

std::string readFile(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    return n > 0 ? trim({buf, size_t(n)}) : "";
}

uint64_t readNumber(const std::string& path) {
    uint64_t v = 0;
    parseU64(readFile(path), v);
    return v;
}

std::vector<std::string> listDir(const std::string& path) {
    std::vector<std::string> out;
    if (DIR* d = opendir(path.c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') out.emplace_back(e->d_name);
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string realPath(const std::string& path) {
    char buf[PATH_MAX];
    return realpath(path.c_str(), buf) ? buf : "";
}

// Ordner des USB-Geraets in /sys oder "", wenn es nicht am USB haengt.
std::string usbParent(std::string path) {
    if (path.find("/usb") == std::string::npos) return "";
    while (path.size() > 1) {
        if (access((path + "/idVendor").c_str(), F_OK) == 0) return path;
        path.resize(path.rfind('/'));
    }
    return "";
}

bool makeNode(const std::string& name) {
    auto nums = split(readFile("/sys/class/block/" + name + "/dev"), ':');
    uint64_t major = 0, minor = 0;
    if (nums.size() != 2 || !parseU64(nums[0], major) || !parseU64(nums[1], minor)) return false;
    unlink((kDev + name).c_str());
    return mknod((kDev + name).c_str(), S_IFBLK | 0600, makedev(unsigned(major), unsigned(minor))) == 0;
}

bool contains(const std::string& haystack, std::initializer_list<const char*> needles) {
    std::string h = lower(haystack);
    for (const char* n : needles)
        if (h.find(n) != std::string::npos) return true;
    return false;
}

// Beschreibt das Geraet, zu dem alle Partitionen gehoeren.
DrivePtr describe(const std::string& disk) {
    auto d = std::make_shared<Drive>();
    std::string sys = "/sys/block/" + disk;
    std::string usb = usbParent(realPath(sys));
    std::string maker = readFile(usb.empty() ? sys + "/device/vendor" : usb + "/manufacturer");
    std::string product = readFile(usb.empty() ? sys + "/device/model" : usb + "/product");
    if (product.empty()) product = readFile(sys + "/device/model");
    d->model = trim(contains(product, {maker.empty() ? "\n" : lower(maker).c_str()})
                        ? product : maker + " " + product);
    if (d->model.empty()) d->model = "USB-Laufwerk";

    bool removable = readNumber(sys + "/removable") == 1;
    std::string names = product + " " + readFile(sys + "/device/model");
    if (contains(names, {"card", "reader", "sd/mmc", "sdxc", "microsd"})) d->kind = "Speicherkarte";
    else if (contains(names, {"ssd", "nvme"})) d->kind = "SSD";
    else if (removable) d->kind = "USB-Stick";
    else d->kind = readNumber(sys + "/queue/rotational") == 0 ? "SSD" : "Festplatte";

    if (!usb.empty()) {
        uint64_t mbit = readNumber(usb + "/speed");
        if (mbit >= 10000) d->speed = "USB 3 (10 Gbit/s)";
        else if (mbit >= 5000) d->speed = "USB 3 (5 Gbit/s)";
        else if (mbit == 480) d->speed = "USB 2 (480 Mbit/s)";
        else if (mbit) d->speed = "USB 1 (sehr langsam)";
    }
    return d;
}

DrivePtr copyInfo(const DrivePtr& info) {
    auto d = std::make_shared<Drive>();
    d->kind = info->kind;
    d->model = info->model;
    d->speed = info->speed;
    return d;
}

// Eintrag fuer die Liste, der keinen Zugriff auf das Laufwerk mehr hat.
DrivePtr placeholder(const DrivePtr& from, const char* state, const std::string& note) {
    DrivePtr d = copyInfo(from);
    d->id = from->id;
    d->dev = from->dev;
    d->label = from->label;
    d->fsType = from->fsType;
    d->fsName = from->fsName;
    d->size = from->size;
    d->state = state;
    d->note = note;
    return d;
}

}  // namespace

Drive::~Drive() {
    if (root >= 0) close(root);
}

std::string DriveManager::prepare() {
    const char* all = getenv("QUICKHOST_TEST_ALL_DISKS");
    allowAll_ = all && std::string(all) == "1";

    mkdir(kBase.c_str(), 0700);
    // Ein eigenes kleines RAM-Dateisystem: Ohne eingebundenes Laufwerk gibt es
    // keinen Ort, an den versehentlich Daten auf den Pi geschrieben werden.
    if (mount("quickhost", kBase.c_str(), "tmpfs", MS_NOSUID | MS_NOEXEC, "size=256k,mode=0700") != 0)
        return "Der Container darf keine Laufwerke einbinden (" + std::string(strerror(errno)) +
               "). In der docker-compose.yml fehlen cap_add: SYS_ADMIN oder "
               "security_opt: apparmor:unconfined.";
    if (mkdir((kBase + "/dev").c_str(), 0700) != 0 || mkdir((kBase + "/mnt").c_str(), 0700) != 0)
        return "Arbeitsbereich im RAM konnte nicht angelegt werden.";
    if (mknod((kDev + "test").c_str(), S_IFBLK | 0600, makedev(8, 0)) != 0)
        return "Der Container darf keine Laufwerke öffnen. In der docker-compose.yml fehlt "
               "cap_add: MKNOD oder device_cgroup_rules: \"b 8:* rwm\".";
    unlink((kDev + "test").c_str());
    return "";
}

int DriveManager::openEvents() {
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = 1;
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void DriveManager::run() {
    // Kernel-Meldungen wecken uns sofort; alle zwei Sekunden sehen wir ohnehin nach.
    int events = openEvents();
    while (!stopping_) {
        {
            std::lock_guard scanLock(scanMutex_);
            if (stopping_) break;
            scan();
        }
        flushIdle();
        bool pending = false;
        {
            std::lock_guard lock(mutex_);
            for (auto& [_, d] : disks_) pending |= !d.ready;
        }
        pollfd p{events, POLLIN, 0};
        if (!pending && poll(&p, 1, 2000) > 0) {
            char buf[4096];
            while (recv(events, buf, sizeof buf, 0) > 0) {}
        }
        timespec pause{0, pending ? 700'000'000 : 100'000'000};
        nanosleep(&pause, nullptr);
    }
    if (events >= 0) close(events);
}

void DriveManager::scan() {
    std::map<std::string, std::string> present;
    for (const std::string& name : listDir("/sys/block")) {
        if (name.compare(0, 2, "sd") != 0) continue;
        std::string sys = "/sys/block/" + name;
        if (!allowAll_ && usbParent(realPath(sys)).empty()) continue;
        uint64_t size = readNumber(sys + "/size");
        if (size == 0) continue;  // Kartenleser ohne Karte
        present[name] = readFile(sys + "/dev") + "/" + std::to_string(size) + "/" +
                        readFile(sys + "/diskseq");
    }

    std::vector<Disk> gone;
    std::vector<std::string> fresh;
    {
        std::lock_guard lock(mutex_);
        for (auto it = disks_.begin(); it != disks_.end();) {
            auto p = present.find(it->first);
            if (p == present.end() || p->second != it->second.stamp) {
                gone.push_back(std::move(it->second));
                it = disks_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& [name, stamp] : present) {
            auto it = disks_.find(name);
            if (it == disks_.end()) {
                Disk d;
                d.name = name;
                d.stamp = stamp;
                disks_[name] = std::move(d);
            } else if (!it->second.ready || (it->second.retryAt && nowMs() >= it->second.retryAt)) {
                fresh.push_back(name);
            }
        }
    }

    for (Disk& d : gone) detach(d);

    // Das Einbinden kann dauern und laeuft deshalb ohne mutex_.
    for (const std::string& name : fresh) {
        Disk work;
        work.name = name;
        attach(work);
        std::lock_guard lock(mutex_);
        Disk& d = disks_[name];
        d.ready = true;
        d.retryAt = work.retryAt;
        d.drives = std::move(work.drives);
    }
}

void DriveManager::attach(Disk& disk) {
    DrivePtr info = describe(disk.name);
    std::string sys = "/sys/block/" + disk.name;
    auto report = [&](const char* state, std::string note) {
        info->id = "disk-" + disk.name;
        info->dev = disk.name;
        info->label = info->model;
        info->size = readNumber(sys + "/size") * 512;
        info->state = state;
        info->note = std::move(note);
        disk.drives = {info};
        disk.retryAt = nowMs() + 10000;
    };

    // O_EXCL scheitert, sobald irgendjemand auf dem Pi die Platte oder eine ihrer
    // Partitionen benutzt (eingebunden, Swap, RAID). Solche Platten sind tabu.
    if (!makeNode(disk.name)) return report("error", "Das Laufwerk lässt sich nicht öffnen.");
    int fd = open((kDev + disk.name).c_str(), O_RDONLY | O_EXCL | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        unlink((kDev + disk.name).c_str());
        if (err == EBUSY) return report("inuse", "Dieses Laufwerk benutzt der Raspberry Pi selbst.");
        if (err == EPERM)
            return report("error", "Kein Zugriff. In der docker-compose.yml fehlt "
                                   "device_cgroup_rules: \"b 8:* rwm\".");
        return report("error", "Das Laufwerk antwortet nicht (" + std::string(strerror(err)) + ").");
    }
    close(fd);

    std::vector<std::string> parts;
    for (const std::string& n : listDir(sys))
        if (n.compare(0, disk.name.size(), disk.name) == 0 &&
            access((sys + "/" + n + "/partition").c_str(), F_OK) == 0)
            parts.push_back(n);
    if (parts.empty()) parts.push_back(disk.name);

    for (const std::string& part : parts) {
        DrivePtr d = attachPart(disk.name, part, info);
        if (d) disk.drives.push_back(d);
    }
    // Leere und technische Partitionen nur zeigen, wenn es sonst nichts gibt.
    auto useful = [](const DrivePtr& d) {
        bool efi = d->fsType == "vfat" && lower(d->label) == "efi" && d->size <= (1ull << 30);
        return !d->fsName.empty() && !efi;
    };
    if (std::any_of(disk.drives.begin(), disk.drives.end(), useful)) {
        Disk hidden;
        auto cut = std::stable_partition(disk.drives.begin(), disk.drives.end(), useful);
        hidden.drives.assign(cut, disk.drives.end());
        disk.drives.erase(cut, disk.drives.end());
        detach(hidden);
    }
}

DrivePtr DriveManager::attachPart(const std::string& disk, const std::string& part,
                                  const DrivePtr& info) {
    DrivePtr d = copyInfo(info);
    d->dev = part;
    d->size = readNumber("/sys/class/block/" + part + "/size") * 512;
    if (d->size < 4096) return nullptr;  // z. B. erweiterte Partition
    d->state = "error";
    d->id = "part-" + part;
    d->label = info->model;

    std::string node = kDev + part;
    if (part != disk || access(node.c_str(), F_OK) != 0) {
        if (!makeNode(part)) {
            d->note = "Das Laufwerk lässt sich nicht öffnen.";
            return d;
        }
    }
    int fd = open(node.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        d->note = "Das Laufwerk antwortet nicht (" + std::string(strerror(errno)) + ").";
        return d;
    }
    FsInfo fs = probeFs(fd);
    close(fd);

    d->fsType = fs.type;
    d->fsName = fs.name;
    if (!fs.label.empty()) d->label = fs.label;
    if (fs.type.empty()) {
        d->state = "unsupported";
        d->note = fs.hint;
        return d;
    }

    Digest key = sha256(fs.type + "/" + fs.uuid + "/" + std::to_string(d->size));
    d->id = hex(key.data(), 8);
    for (const DrivePtr& other : list())
        if (other->id == d->id) d->id += "-" + part;  // Geklontes Laufwerk

    if (fs.type == "vfat") d->maxFile = 0xFFFFFFFFull;
    if (mountDrive(*d, node)) d->state = "ok";
    return d;
}

bool DriveManager::mountDrive(Drive& d, const std::string& node) {
    struct Try { std::string driver, options; };
    std::vector<Try> tries;
    if (d.fsType == "vfat") {
        // FAT speichert Ortszeit ohne Zeitzone.
        time_t now = time(nullptr);
        tm local{};
        localtime_r(&now, &local);
        std::string offset = std::to_string(local.tm_gmtoff / 60);
        tries = {{"vfat", "utf8=1,shortname=mixed,umask=0,errors=remount-ro,time_offset=" + offset},
                 {"vfat", "umask=0"}};
    } else if (d.fsType == "exfat") {
        tries = {{"exfat", "iocharset=utf8,umask=0,errors=remount-ro"}, {"exfat", ""}};
    } else if (d.fsType == "ntfs") {
        tries = {{"ntfs3", "iocharset=utf8,umask=0"}, {"ntfs3", ""}, {"ntfs", ""}};
    } else {
        tries = {{d.fsType, ""}};
    }

    d.mountPath = kMnt + d.dev + "-" + std::to_string(++mountCounter_);
    if (mkdir(d.mountPath.c_str(), 0700) != 0) {
        d.note = "Arbeitsbereich im RAM ist voll.";
        return false;
    }

    unsigned long flags = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME;
    bool forceReadOnly = d.fsType == "hfsplus";
    int firstError = 0;
    for (int ro = forceReadOnly ? 1 : 0; ro < 2; ro++) {
        for (const Try& t : tries) {
            if (mount(node.c_str(), d.mountPath.c_str(), t.driver.c_str(), flags | (ro ? MS_RDONLY : 0),
                      t.options.empty() ? nullptr : t.options.c_str()) != 0) {
                if (!firstError) firstError = errno;
                continue;
            }
            d.root = open(d.mountPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (d.root < 0) {
                umount2(d.mountPath.c_str(), MNT_DETACH);
                continue;
            }
            // Manche Treiber schalten von sich aus auf "nur lesen".
            struct statvfs info{};
            d.readOnly = ro || (fstatvfs(d.root, &info) == 0 && (info.f_flag & ST_RDONLY));
            if (forceReadOnly) d.note = "Mac-Laufwerke werden nur zum Lesen geöffnet.";
            else if (d.readOnly && (firstError == EROFS || firstError == EACCES))
                d.note = "Das Laufwerk ist schreibgeschützt.";
            else if (d.readOnly)
                d.note = "Das Laufwerk wurde nicht sauber entfernt und ist nur lesbar. Einmal an "
                         "Windows anschließen, die Fehlerprüfung ausführen und dort auswerfen.";
            return true;
        }
    }
    rmdir(d.mountPath.c_str());
    d.mountPath.clear();
    if (firstError == ENODEV)
        d.note = "Der Raspberry Pi hat keinen Treiber für " + d.fsName + ".";
    else
        d.note = "Einbinden fehlgeschlagen (" + std::string(strerror(firstError)) + ").";
    return false;
}

// Fuer Laufwerke, die schon abgezogen sind oder nicht gebraucht werden.
void DriveManager::detach(Disk& disk) {
    for (DrivePtr& d : disk.drives) {
        d->closing = true;
        if (!d->mountPath.empty()) {
            umount2(d->mountPath.c_str(), MNT_DETACH);
            rmdir(d->mountPath.c_str());
        }
        unlink((kDev + d->dev).c_str());
    }
    if (!disk.name.empty()) unlink((kDev + disk.name).c_str());
    disk.drives.clear();
}

// Nach Loeschen, Umbenennen usw. alles zuegig auf das Laufwerk schreiben,
// damit ein gezogener Stick moeglichst selten beschaedigt ist.
void DriveManager::flushIdle() {
    for (const DrivePtr& d : list())
        if (d->state == "ok" && !d->closing && d->transfers == 0 && d->dirty.exchange(false))
            syncfs(d->root);
}

std::vector<DrivePtr> DriveManager::list() {
    std::vector<DrivePtr> out;
    std::lock_guard lock(mutex_);
    for (auto& [_, disk] : disks_)
        for (auto& d : disk.drives) out.push_back(d);
    return out;
}

DrivePtr DriveManager::find(const std::string& id) {
    std::lock_guard lock(mutex_);
    for (auto& [_, disk] : disks_)
        for (auto& d : disk.drives)
            if (d->id == id && d->state == "ok" && !d->closing) return d;
    return nullptr;
}

std::string DriveManager::eject(const std::string& id, bool force) {
    std::lock_guard scanLock(scanMutex_);
    std::vector<DrivePtr> drives;
    std::string name;
    {
        std::lock_guard lock(mutex_);
        for (auto& [n, disk] : disks_)
            for (auto& d : disk.drives)
                if (d->id == id && d->state == "ok") { name = n; drives = disk.drives; }
    }
    if (name.empty()) return "Das Laufwerk ist nicht mehr angeschlossen.";

    int active = 0;
    for (auto& d : drives) active += d->transfers;
    if (active && !force)
        return "Es laufen noch " + std::to_string(active) + " Übertragungen auf diesem Laufwerk.";

    // Zuerst Platzhalter in die Liste: Ab jetzt bekommt niemand mehr Zugriff auf
    // die Laufwerke. Laufende Anfragen brechen ab, sobald sie `closing` sehen.
    std::vector<DrivePtr> after;
    for (auto& d : drives) {
        after.push_back(placeholder(d, "ejecting", "Wird sicher entfernt …"));
    }
    auto publish = [&](const std::vector<DrivePtr>& v, bool ejected) {
        std::lock_guard lock(mutex_);
        auto it = disks_.find(name);
        if (it == disks_.end()) return;
        it->second.drives = v;
        it->second.ejected = ejected;
    };
    for (auto& d : drives) d->closing = true;
    publish(after, true);

    int64_t deadline = nowMs() + 20000;
    auto busy = [&] {
        return std::any_of(drives.begin(), drives.end(), [](auto& d) { return d.use_count() > 1; });
    };
    while (busy() && nowMs() < deadline) {
        timespec t{0, 50'000'000};
        nanosleep(&t, nullptr);
    }
    if (busy()) {
        for (auto& d : drives) d->closing = false;
        publish(drives, false);
        return "Das Laufwerk ist noch beschäftigt. Bitte gleich noch einmal versuchen.";
    }

    std::string error;
    for (auto& d : drives) {
        if (d->root >= 0) {
            if (syncfs(d->root) != 0)
                error = "Beim Schreiben auf das Laufwerk gab es einen Fehler. Bitte die zuletzt "
                        "hochgeladenen Dateien prüfen.";
            close(d->root);
            d->root = -1;
            if (umount2(d->mountPath.c_str(), 0) != 0) umount2(d->mountPath.c_str(), MNT_DETACH);
            rmdir(d->mountPath.c_str());
        }
        unlink((kDev + d->dev).c_str());
    }
    unlink((kDev + name).c_str());

    std::vector<DrivePtr> done;
    for (auto& e : after) {
        done.push_back(placeholder(e, "ejected", error.empty() ? "Kann jetzt abgezogen werden." : error));
    }
    publish(done, true);
    return error;
}

std::string DriveManager::remount(const std::string& id) {
    std::lock_guard scanLock(scanMutex_);
    std::lock_guard lock(mutex_);
    for (auto& [_, disk] : disks_)
        for (auto& d : disk.drives)
            if (d->id == id && disk.ejected) {
                disk.ejected = false;
                disk.ready = false;
                disk.drives.clear();
                return "";
            }
    return "Das Laufwerk ist nicht mehr angeschlossen.";
}

void DriveManager::shutdown() {
    stopping_ = true;
    std::lock_guard scanLock(scanMutex_);
    std::vector<DrivePtr> drives = list();
    for (auto& d : drives) d->closing = true;
    timespec t{0, 300'000'000};
    nanosleep(&t, nullptr);
    for (auto& d : drives) {
        if (d->root < 0) continue;
        syncfs(d->root);
        umount2(d->mountPath.c_str(), MNT_DETACH);
    }
}

}  // namespace qh
