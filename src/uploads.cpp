#include "uploads.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <vector>

#include "files.h"
#include "util.h"

namespace qh {

namespace {

constexpr uint64_t kPiece = 64ull << 20;        // Groesstes Stueck pro Anfrage
constexpr size_t kBuffer = 512 * 1024;
constexpr uint64_t kWriteback = 8ull << 20;     // So oft wird das Schreiben angestossen
constexpr uint64_t kSmall = 8ull << 20;         // Darunter lohnt sich kein Fortsetzen
constexpr int kStallMs = 60'000;
constexpr int64_t kKeepSeconds = 7 * 24 * 3600; // Danach werden Reste geloescht

struct Transfer {
    Drive& d;
    explicit Transfer(Drive& drive) : d(drive) { d.transfers++; }
    ~Transfer() { d.transfers--; }
};

Fd workDir(const Drive& d, bool create) {
    if (create) mkdirat(d.root, kWorkDir.c_str(), 0777);
    return Fd(openat(d.root, kWorkDir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

// Verzeichniseintraege sichern. Nicht jeder Treiber kann das einzeln.
void syncDir(const Drive& d, int dir) {
    if (fsync(dir) != 0) syncfs(d.root);
}

bool validId(const std::string& id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

void removeParts(const Drive& d, const std::string& id) {
    Fd w = workDir(d, false);
    if (!w) return;
    unlinkat(w.get(), (id + ".part").c_str(), 0);
    unlinkat(w.get(), (id + ".info").c_str(), 0);
    w.reset();
    unlinkat(d.root, kWorkDir.c_str(), AT_REMOVEDIR);  // Klappt nur, wenn leer
}

bool writeAt(int fd, const char* buf, size_t len, uint64_t off) {
    while (len > 0) {
        ssize_t n = pwrite(fd, buf, len, off_t(off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        buf += n;
        len -= size_t(n);
        off += uint64_t(n);
    }
    return true;
}

bool exists(int dir, const std::string& name, struct stat& st) {
    return fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
}

// "Bild.jpg" -> "Bild (2).jpg"
std::string freeName(int dir, const std::string& name) {
    struct stat st{};
    if (!exists(dir, name, st)) return name;
    size_t dot = name.rfind('.');
    if (dot == 0 || dot == std::string::npos) dot = name.size();
    for (int i = 2; i < 10000; i++) {
        std::string n = name.substr(0, dot) + " (" + std::to_string(i) + ")" + name.substr(dot);
        if (!exists(dir, n, st)) return n;
    }
    return "";
}

void writeError(Response& res, int err) {
    if (err == ENOSPC || err == EDQUOT)
        res.error(507, "full", "Auf dem Laufwerk ist kein Platz mehr.");
    else if (err == EFBIG)
        res.error(413, "too_big", "Die Datei ist für das Dateisystem dieses Laufwerks zu groß.");
    else
        res.error(503, "drive", "Das Laufwerk antwortet nicht mehr. Ist es noch eingesteckt?");
}

const char* kGone = "Das Laufwerk ist nicht eingesteckt.";

}  // namespace

Uploads::UploadPtr Uploads::get(const std::string& id) {
    std::lock_guard g(mutex_);
    auto it = uploads_.find(id);
    return it == uploads_.end() ? nullptr : it->second;
}

// Eine abgerissene Verbindung kann noch offen sein, wenn der Browser es neu
// versucht. Die neue Anfrage gewinnt.
bool Uploads::lock(Upload& u, std::unique_lock<std::mutex>& guard) {
    guard = std::unique_lock(u.io, std::try_to_lock);
    int64_t deadline = nowMs() + 15'000;
    while (!guard.owns_lock()) {
        if (nowMs() > deadline) return false;
        u.cancel = true;
        timespec t{0, 20'000'000};
        nanosleep(&t, nullptr);
        guard.try_lock();
    }
    u.cancel = false;
    return true;
}

void Uploads::start(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    if (!d) return res.error(503, "drive", kGone);
    if (d->readOnly) return res.error(403, "read_only", "Dieses Laufwerk ist nur lesbar.");

    std::vector<std::string> parts;
    uint64_t size = 0, mtime = 0;
    std::string conflict = req.param("conflict");
    if (!splitPath(req.param("dir"), parts) || !parseU64(req.param("size"), size))
        return res.error(400, "bad_request", "Ungültige Angaben.");
    parseU64(req.param("mtime"), mtime);
    bool create = req.param("create") == "1";
    // Nur Ordner, die der Browser neu anlegt, duerfen umbenannt werden.
    if (create)
        for (std::string& p : parts) p = cleanName(*d, p);
    std::string name = cleanName(*d, req.param("name"));
    std::string problem = nameProblem(*d, name);
    if (!problem.empty()) return res.error(400, "bad_name", problem);
    if (d->maxFile && size > d->maxFile)
        return res.error(413, "too_big",
                         "Auf " + d->fsName + "-Laufwerken darf eine Datei höchstens 4 GB groß sein. "
                         "Mit exFAT formatiert gibt es diese Grenze nicht.");

    Fd dir;
    {
        std::lock_guard m(d->mutate);
        dir = openDir(*d, parts, create);
    }
    if (!dir) {
        if (errno == ENOENT || errno == ENOTDIR)
            return res.error(404, "no_dir", "Der Zielordner existiert nicht.");
        return writeError(res, errno);
    }
    struct stat st{};
    if (conflict != "keep" && exists(dir.get(), name, st)) {
        if (!S_ISREG(st.st_mode))
            return res.error(409, "is_dir", "Es gibt hier schon einen Ordner mit diesem Namen.");
        if (conflict != "replace")
            return res.json(409, "{\"error\":\"exists\",\"message\":\"Die Datei gibt es schon.\",\"size\":" +
                                     std::to_string(st.st_size) + ",\"mtime\":" +
                                     std::to_string(st.st_mtime) + "}");
    }

    std::string where = joinPath(parts);
    Digest key = sha256(d->id + "\n" + where + "\n" + name + "\n" + std::to_string(size) + "\n" +
                        std::to_string(mtime));
    std::string id = hex(key.data(), 16);

    UploadPtr u;
    {
        std::lock_guard g(mutex_);
        int64_t now = nowMs();
        std::erase_if(uploads_, [&](auto& e) {
            return e.second.use_count() == 1 && now - e.second->lastActive > 24 * 3'600'000;
        });
        UploadPtr& slot = uploads_[id];
        if (!slot) {
            slot = std::make_shared<Upload>();
            slot->id = id;
            slot->client = req.param("client");
        } else if (slot->client != req.param("client")) {
            if (now - slot->lastActive < 10'000)
                return res.error(409, "busy", "Diese Datei wird gerade schon hochgeladen.");
            slot->client = req.param("client");
        }
        slot->lastActive = now;
        u = slot;
    }
    std::unique_lock<std::mutex> io;
    if (!lock(*u, io)) return res.error(409, "busy", "Diese Datei wird gerade schon hochgeladen.");

    Transfer active(*d);
    std::lock_guard m(d->mutate);
    Fd work = workDir(*d, true);
    if (!work) return writeError(res, errno);
    Fd part(openat(work.get(), (id + ".part").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0666));
    if (!part || fstat(part.get(), &st) != 0) return writeError(res, errno);

    // Wie viel vom letzten Versuch ist sicher angekommen?
    uint64_t present = uint64_t(st.st_size), offset;
    bool known = u->finalName.empty() && !u->drive.expired();
    if (known && u->drive.lock() == d) offset = std::min(u->written, present);
    else if (known || u->durable) offset = std::min(u->durable, present);
    else offset = present > kPiece ? present - kPiece : 0;  // Neustart: letztes Stueck neu
    if (!u->finalName.empty() || offset > size) offset = 0;
    if (present != offset && ftruncate(part.get(), off_t(offset)) != 0) return writeError(res, errno);

    struct statvfs fs{};
    if (fstatvfs(part.get(), &fs) == 0) {
        uint64_t free = uint64_t(fs.f_bavail) * fs.f_frsize;
        if (size - offset > free) {
            if (offset == 0) {
                part.reset();
                removeParts(*d, id);
            }
            return res.error(507, "full", "Die Datei passt nicht mehr auf das Laufwerk.");
        }
    }

    std::string info = "dir=" + urlEncode(where) + "&name=" + urlEncode(name) + "&size=" +
                       std::to_string(size);
    Fd meta(openat(work.get(), (id + ".info").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666));
    if (!meta || !writeAt(meta.get(), info.data(), info.size(), 0)) return writeError(res, errno);
    if (size > kSmall) {
        // Damit der Upload das Abziehen uebersteht, muss auch der Weg zur Datei auf
        // dem Laufwerk stehen. Bei kleinen Dateien wuerde das nur bremsen.
        fsync(meta.get());
        if (fsync(part.get()) != 0) return writeError(res, errno);
        syncDir(*d, work.get());
        syncDir(*d, d->root);
    }

    u->drive = d;
    u->dir = where;
    u->name = name;
    u->mode = conflict == "replace" ? "replace" : "keep";
    u->size = size;
    u->mtime = mtime;
    u->written = u->durable = offset;
    u->finalName.clear();
    res.json(200, "{\"id\":\"" + id + "\",\"offset\":" + std::to_string(offset) + ",\"piece\":" +
                      std::to_string(kPiece) + "}");
}

void Uploads::data(Request& req, Response& res) {
    UploadPtr u = get(req.param("id"));
    uint64_t offset = 0;
    if (!u || !parseU64(req.param("offset"), offset))
        return res.error(409, "restart", "Der Upload muss neu angemeldet werden.");
    std::unique_lock<std::mutex> io;
    if (!lock(*u, io)) return res.error(409, "busy", "Der vorige Versuch läuft noch.");
    DrivePtr d = u->drive.lock();
    if (!d || d->closing) return res.error(503, "drive", kGone);
    if (!u->finalName.empty()) return res.error(409, "restart", "Der Upload ist schon abgeschlossen.");
    if (offset != u->written)
        return res.json(409, "{\"error\":\"offset\",\"message\":\"Falsche Stelle.\",\"offset\":" +
                                 std::to_string(u->written) + "}");
    if (req.length > kPiece || offset + req.length > u->size)
        return res.error(413, "too_big", "Das Stück ist zu groß.");

    Transfer active(*d);
    Fd work = workDir(*d, false);
    Fd part(work ? openat(work.get(), (u->id + ".part").c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC) : -1);
    if (!part) {
        if (errno == ENOENT) return res.error(409, "restart", "Der Upload muss neu angemeldet werden.");
        return writeError(res, errno);
    }

    std::vector<char> buf(kBuffer);
    auto stop = [&] { return u->cancel.load() || d->closing.load(); };
    uint64_t kicked = offset, end = offset + req.length;
    int err = 0;
    bool cut = false;
    while (u->written < end && !err && !cut) {
        size_t have = 0, want = size_t(std::min<uint64_t>(buf.size(), end - u->written));
        while (have < want) {
            ssize_t n = stop() ? -1 : req.readBody(buf.data() + have, want - have, kStallMs, stop);
            if (n <= 0) { cut = true; break; }
            have += size_t(n);
            u->lastActive = nowMs();
        }
        // Auch nach einem Abriss zaehlt, was schon hier ist.
        if (have && !writeAt(part.get(), buf.data(), have, u->written)) {
            err = errno;
            break;
        }
        u->written += have;
        if (u->written - kicked >= kWriteback) {
            // Laufend auf das Laufwerk schreiben, statt den RAM zu fuellen.
            sync_file_range(part.get(), off_t(kicked), off_t(u->written - kicked), SYNC_FILE_RANGE_WRITE);
            kicked = u->written;
        }
    }
    if (d->closing && !err) err = ENODEV;
    // Erst nach fdatasync gilt ein Stueck als angekommen.
    if (!err && fdatasync(part.get()) != 0) err = errno;
    if (err) {
        u->written = u->durable;
        return writeError(res, err);
    }
    posix_fadvise(part.get(), off_t(offset), off_t(u->written - offset), POSIX_FADV_DONTNEED);
    u->durable = u->written;
    if (cut) {
        res.abort();
        return res.error(400, "cut", "Die Verbindung ist abgerissen.");
    }
    res.json(200, "{\"offset\":" + std::to_string(u->written) + "}");
}

void Uploads::finish(Request& req, Response& res) {
    UploadPtr u = get(req.param("id"));
    if (!u) return res.error(409, "restart", "Der Upload muss neu angemeldet werden.");
    std::unique_lock<std::mutex> io;
    if (!lock(*u, io)) return res.error(409, "busy", "Der vorige Versuch läuft noch.");
    // Ging nur die Antwort verloren, ist die Datei laengst fertig.
    if (!u->finalName.empty()) return res.json(200, "{\"name\":" + jsonString(u->finalName) + "}");
    DrivePtr d = u->drive.lock();
    if (!d || d->closing) return res.error(503, "drive", kGone);
    if (u->written != u->size)
        return res.json(409, "{\"error\":\"offset\",\"message\":\"Es fehlen noch Daten.\",\"offset\":" +
                                 std::to_string(u->written) + "}");

    Transfer active(*d);
    std::lock_guard m(d->mutate);
    std::vector<std::string> parts;
    splitPath(u->dir, parts);
    Fd dir = openDir(*d, parts, true);
    Fd work = workDir(*d, false);
    Fd part(work ? openat(work.get(), (u->id + ".part").c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC) : -1);
    if (!dir) return writeError(res, errno);
    if (!part) return res.error(409, "restart", "Der Upload muss neu angemeldet werden.");
    if (u->mtime) {
        timespec t[2] = {{0, UTIME_OMIT}, {time_t(u->mtime), 0}};
        futimens(part.get(), t);
    }
    if (u->size > kSmall && fsync(part.get()) != 0) return writeError(res, errno);
    part.reset();

    std::string target = u->mode == "replace" ? u->name : freeName(dir.get(), u->name);
    if (target.empty() ||
        renameat(work.get(), (u->id + ".part").c_str(), dir.get(), target.c_str()) != 0)
        return writeError(res, target.empty() ? EEXIST : errno);
    if (u->size > kSmall) syncDir(*d, dir.get());
    work.reset();
    removeParts(*d, u->id);
    d->dirty = true;  // Den Rest schreibt flushIdle() gleich danach
    u->finalName = target;
    u->lastActive = nowMs();
    res.json(200, "{\"name\":" + jsonString(target) + "}");
}

void Uploads::abort(Request& req, Response& res) {
    std::string id = req.param("id");
    DrivePtr d = drives_.find(req.param("drive"));
    if (!validId(id)) return res.error(400, "bad_request", "Ungültige Angaben.");
    if (!d) return res.error(503, "drive", kGone);
    std::unique_lock<std::mutex> io;
    UploadPtr u = get(id);
    if (u && !lock(*u, io)) return res.error(409, "busy", "Der Upload läuft noch.");
    if (!u || u->finalName.empty()) {
        std::lock_guard m(d->mutate);
        removeParts(*d, id);
        d->dirty = true;
    }
    if (u) {
        u->drive.reset();
        u->written = u->durable = 0;
        std::lock_guard g(mutex_);
        uploads_.erase(id);
    }
    res.json(200, "{}");
}

// Unterbrochene Uploads, damit man sie fortsetzen oder verwerfen kann.
void Uploads::list(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    if (!d) return res.error(503, "drive", kGone);
    std::string out = "[";
    Fd work = workDir(*d, false);
    time_t now = time(nullptr);
    for (const std::string& file : work ? listNames(work.get()) : std::vector<std::string>()) {
        if (file.size() != 37 || file.compare(32, 5, ".info") != 0) continue;
        std::string id = file.substr(0, 32);
        if (!validId(id)) continue;
        struct stat info{}, part{};
        Fd f = openFile(work.get(), file, info);
        if (!f || !exists(work.get(), id + ".part", part)) continue;
        UploadPtr u = get(id);
        bool active = u && nowMs() - u->lastActive < 15'000;
        if (!active && !d->readOnly && now - part.st_mtime > kKeepSeconds && now - info.st_mtime > kKeepSeconds) {
            f.reset();
            std::lock_guard m(d->mutate);
            removeParts(*d, id);
            continue;
        }
        char buf[16384];
        ssize_t n = read(f.get(), buf, sizeof buf);
        if (n <= 0) continue;
        Params p = parseForm({buf, size_t(n)});
        auto field = [&](const char* k) { auto it = p.find(k); return it == p.end() ? std::string() : it->second; };
        uint64_t size = 0;
        parseU64(field("size"), size);
        if (out.size() > 1) out += ",";
        out += "{\"id\":\"" + id + "\",\"dir\":" + jsonString(field("dir")) + ",\"name\":" +
               jsonString(field("name")) + ",\"size\":" + std::to_string(size) + ",\"done\":" +
               std::to_string(part.st_size) + ",\"active\":" + (active ? "true" : "false") + "}";
    }
    res.json(200, out + "]");
}

}  // namespace qh
