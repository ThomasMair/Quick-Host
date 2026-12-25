#include "api.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>

#include "files.h"
#include "util.h"
#include "zip.h"

namespace qh {

namespace {

// Die Weboberflaeche steckt fertig im Programm.
const unsigned char kIndex[] = {
#embed "../web/index.html"
};
const unsigned char kScript[] = {
#embed "../web/app.js"
};
const unsigned char kStyle[] = {
#embed "../web/style.css"
};
const unsigned char kIcon[] = {
#embed "../web/icon.svg"
};

struct Asset {
    const char* path;
    const char* type;
    std::string_view body;
    std::string etag;
};

template <size_t N>
Asset makeAsset(const char* path, const char* type, const unsigned char (&data)[N]) {
    std::string_view body(reinterpret_cast<const char*>(data), N);
    return {path, type, body, "\"" + hex(sha256(body).data(), 8) + "\""};
}

const std::vector<Asset>& assets() {
    static const std::vector<Asset> all = {
        makeAsset("/", "text/html; charset=utf-8", kIndex),
        makeAsset("/app.js", "text/javascript; charset=utf-8", kScript),
        makeAsset("/style.css", "text/css; charset=utf-8", kStyle),
        makeAsset("/icon.svg", "image/svg+xml", kIcon),
    };
    return all;
}

constexpr const char* kCookie = "quickhost";

std::string cookie(const Request& req) {
    for (const std::string& part : split(req.header("cookie"), ';')) {
        std::string c = trim(part);
        if (c.rfind(std::string(kCookie) + "=", 0) == 0) return c.substr(strlen(kCookie) + 1);
    }
    return "";
}

// Caddy traegt die Adresse des Besuchers ein. Bei IPv6 zaehlt das /64-Netz.
std::string clientAddress(const Request& req) {
    auto hops = split(req.header("x-forwarded-for"), ',');
    std::string ip = trim(hops.back());
    if (ip.find(':') != std::string::npos) {
        size_t pos = 0;
        for (int i = 0; i < 4 && pos != std::string::npos; i++) pos = ip.find(':', pos + (i ? 1 : 0));
        if (pos != std::string::npos) ip.resize(pos);
    }
    return ip;
}

std::string httpDate(time_t t) {
    tm g{};
    gmtime_r(&t, &g);
    char buf[64];
    strftime(buf, sizeof buf, "%a, %d %b %Y %H:%M:%S GMT", &g);
    return buf;
}

std::string disposition(const std::string& name) {
    std::string plain;
    for (char c : name) plain += uint8_t(c) < 0x20 || uint8_t(c) > 0x7E || c == '"' || c == '\\' ? '_' : c;
    return "attachment; filename=\"" + plain + "\"; filename*=UTF-8''" + urlEncode(name);
}

struct Active {
    Drive& d;
    explicit Active(Drive& drive) : d(drive) { d.transfers++; }
    ~Active() { d.transfers--; }
};

void fileError(Response& res, int err) {
    switch (err) {
        case ENOENT: case ENOTDIR: case ELOOP:
            return res.error(404, "not_found", "Das gibt es nicht mehr. Vielleicht hat es jemand gelöscht.");
        case ENOSPC:
            return res.error(507, "full", "Auf dem Laufwerk ist kein Platz mehr.");
        case EROFS:
            return res.error(403, "read_only", "Dieses Laufwerk ist nur lesbar.");
        case EEXIST: case ENOTEMPTY:
            return res.error(409, "exists", "Diesen Namen gibt es hier schon.");
        case EACCES: case EPERM:
            return res.error(403, "forbidden", "Das Laufwerk erlaubt das nicht.");
        default:
            return res.error(503, "drive", "Das Laufwerk antwortet nicht mehr. Ist es noch eingesteckt?");
    }
}

// Ergebnis: 0 = ganze Datei, 1 = Bereich gueltig, -1 = Bereich ungueltig.
int parseRange(const std::string& header, uint64_t size, uint64_t& from, uint64_t& len) {
    if (header.rfind("bytes=", 0) != 0 || header.find(',') != std::string::npos) return 0;
    std::string spec = header.substr(6);
    size_t dash = spec.find('-');
    if (dash == std::string::npos) return 0;
    uint64_t a = 0, b = 0;
    bool hasA = parseU64(std::string_view(spec).substr(0, dash), a);
    bool hasB = parseU64(std::string_view(spec).substr(dash + 1), b);
    if (!hasA && !hasB) return 0;
    if (!hasA) {
        if (b == 0 || size == 0) return -1;
        from = b >= size ? 0 : size - b;
        len = size - from;
        return 1;
    }
    if (a >= size) return -1;
    if (hasB && b < a) return 0;
    from = a;
    len = (hasB ? std::min(b, size - 1) : size - 1) - a + 1;
    return 1;
}

}  // namespace

Api::Api(DriveManager& drives, Auth& auth, const std::string& domains)
    : drives_(drives), auth_(auth), uploads_(drives) {
    for (std::string d : split(domains, ',')) {
        d = lower(trim(d));
        if (size_t p = d.find("://"); p != std::string::npos) d = d.substr(p + 3);
        d = d.substr(0, d.find_first_of("/:"));
        if (!d.empty()) domains_.push_back(d);
    }
}

bool Api::hostAllowed(const std::string& header) const {
    if (domains_.empty()) return true;
    std::string host = lower(header);
    if (size_t p = host.rfind(':'); p != std::string::npos && host.find(']', p) == std::string::npos)
        host.resize(p);
    if (host == "localhost" || host == "127.0.0.1" || host == "[::1]") return true;
    return std::find(domains_.begin(), domains_.end(), host) != domains_.end();
}

void Api::setCookie(Request& req, Response& res, const std::string& value, int64_t age) const {
    std::string c = std::string(kCookie) + "=" + value + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
                    std::to_string(age);
    if (req.header("x-forwarded-proto") == "https") c += "; Secure";
    res.add("Set-Cookie", c);
}

void Api::handle(Request& req, Response& res) {
    if (!hostAllowed(req.header("host")))
        return res.send(421, "text/plain; charset=utf-8",
                        "Quick Host ist nur unter der Adresse erreichbar, die in der "
                        "docker-compose.yml bei DOMAIN steht.\n");

    const std::string& p = req.path;
    bool get = req.method == "GET" || req.method == "HEAD", post = req.method == "POST";
    if (p.rfind("/api/", 0) != 0) {
        if (!get) return res.error(405, "method", "Nicht erlaubt.");
        return asset(req, res);
    }
    // Andere Webseiten koennen diesen Kopf nicht mitschicken. Der ZIP-Download ist
    // ein normales Formular und liest nur.
    if (!get && p != "/api/zip" && req.header("x-quickhost") != "1")
        return res.error(403, "forbidden", "Anfrage abgelehnt.");

    if (get && p == "/api/state") return state(req, res);
    if (post && p == "/api/login") return login(req, res);
    if (post && p == "/api/logout") {
        setCookie(req, res, "", 0);
        return res.json(200, "{}");
    }

    if (!auth_.validToken(cookie(req))) return res.error(401, "login", "Bitte neu anmelden.");

    if (get && p == "/api/drives") return drives(res);
    if (req.method == "GET" && p == "/api/list") return list(req, res);
    if (get && p == "/api/download") return download(req, res);
    if (get && p == "/api/uploads") return uploads_.list(req, res);
    if (req.method == "PUT" && p == "/api/upload") return uploads_.data(req, res);
    if (!post) return res.error(404, "not_found", "Nicht gefunden.");

    if (!req.readForm(1 << 20)) return res.error(413, "too_big", "Zu viele Angaben auf einmal.");
    if (p == "/api/zip") return zip(req, res);
    if (p == "/api/upload/start") return uploads_.start(req, res);
    if (p == "/api/upload/finish") return uploads_.finish(req, res);
    if (p == "/api/upload/abort") return uploads_.abort(req, res);
    if (p == "/api/mkdir") return makeDir(req, res);
    if (p == "/api/rename") return rename(req, res);
    if (p == "/api/delete") return remove(req, res);
    if (p == "/api/eject" || p == "/api/mount") {
        std::string err = p == "/api/eject" ? drives_.eject(req.param("drive"), req.param("force") == "1")
                                            : drives_.remount(req.param("drive"));
        return err.empty() ? res.json(200, "{}") : res.error(409, "drive_busy", err);
    }
    res.error(404, "not_found", "Nicht gefunden.");
}

void Api::asset(Request& req, Response& res) {
    for (const Asset& a : assets()) {
        if (req.path != a.path) continue;
        res.add("Cache-Control", "no-cache");
        res.add("ETag", a.etag);
        res.add("X-Frame-Options", "DENY");
        res.add("Content-Security-Policy",
                "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; connect-src 'self'; "
                "form-action 'self'; frame-src 'self'; frame-ancestors 'none'; base-uri 'none'");
        return res.send(req.header("if-none-match") == a.etag ? 304 : 200, a.type, a.body);
    }
    res.send(404, "text/plain; charset=utf-8", "Nicht gefunden.\n");
}

void Api::state(Request& req, Response& res) {
    std::string token = cookie(req);
    bool in = auth_.validToken(token);
    if (in && auth_.needsRenewal(token)) setCookie(req, res, auth_.createToken(), Auth::kLifetime);
    res.json(200, std::string("{\"loggedIn\":") + (in ? "true" : "false") + ",\"configured\":" +
                      (auth_.configured() ? "true" : "false") + "}");
}

void Api::login(Request& req, Response& res) {
    if (!req.readForm(8192)) return res.error(400, "bad_request", "Ungültige Angaben.");
    std::string who = clientAddress(req);
    if (int wait = auth_.waitSeconds(who))
        return res.error(429, "wait", "Zu viele Versuche. Bitte " + std::to_string(wait) + " Sekunden warten.");
    if (!auth_.check(req.param("password"))) {
        auth_.failed(who);
        return res.error(403, "wrong", "Das Passwort stimmt nicht.");
    }
    auth_.succeeded(who);
    setCookie(req, res, auth_.createToken(), Auth::kLifetime);
    res.json(200, "{}");
}

void Api::drives(Response& res) {
    std::string out = "{\"problem\":" + jsonString(drives_.startError) + ",\"drives\":[";
    bool first = true;
    for (const DrivePtr& d : drives_.list()) {
        uint64_t total = d->size, free = 0;
        bool readOnly = d->readOnly;
        std::string note = d->note;
        if (d->state == "ok") {
            struct statvfs s{};
            if (fstatvfs(d->root, &s) != 0) continue;  // Gerade abgezogen
            total = uint64_t(s.f_blocks) * s.f_frsize;
            free = uint64_t(s.f_bavail) * s.f_frsize;
            if ((s.f_flag & ST_RDONLY) && !readOnly) {
                readOnly = true;
                note = "Wegen Fehlern auf dem Laufwerk ist nur noch Lesen möglich. Bitte an einem PC prüfen.";
            }
        }
        out += std::string(first ? "" : ",") + "{\"id\":" + jsonString(d->id) + ",\"label\":" +
               jsonString(d->label) + ",\"kind\":" + jsonString(d->kind) + ",\"model\":" + jsonString(d->model) +
               ",\"fs\":" + jsonString(d->fsName) + ",\"speed\":" + jsonString(d->speed) + ",\"state\":" +
               jsonString(d->state) + ",\"note\":" + jsonString(note) + ",\"readOnly\":" +
               (readOnly ? "true" : "false") + ",\"total\":" + std::to_string(total) + ",\"free\":" +
               std::to_string(free) + ",\"maxFile\":" + std::to_string(d->maxFile) + ",\"transfers\":" +
               std::to_string(d->transfers.load()) + "}";
        first = false;
    }
    res.json(200, out + "]}");
}

void Api::list(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts;
    if (!d) return fileError(res, EIO);
    if (!splitPath(req.param("path"), parts)) return fileError(res, ENOENT);
    Fd dir = openDir(*d, parts);
    if (!dir) return fileError(res, errno);
    if (!res.beginChunked(200, "application/json; charset=utf-8")) return;
    // Stueckweise senden, damit riesige Ordner keinen Speicher brauchen.
    std::string out = "[";
    bool first = true;
    for (const std::string& name : listNames(dir.get())) {
        struct stat st{};
        if (parts.empty() && hiddenInRoot(name)) continue;
        if (!validUtf8(name) || fstatat(dir.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
        out += std::string(first ? "" : ",") + "{\"n\":" + jsonString(name) + ",\"d\":" +
               (S_ISDIR(st.st_mode) ? "1" : "0") + ",\"s\":" + std::to_string(st.st_size) + ",\"t\":" +
               std::to_string(st.st_mtime) + "}";
        first = false;
        if (out.size() > 32768) {
            if (!res.chunk(out)) return;
            out.clear();
        }
    }
    if (d->closing) return res.abort();
    res.chunk(out + "]");
    res.endChunked();
}

void Api::download(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts;
    if (!d) return fileError(res, EIO);
    if (!splitPath(req.param("path"), parts) || parts.empty()) return fileError(res, ENOENT);
    std::string name = parts.back();
    parts.pop_back();
    Fd dir = openDir(*d, parts);
    if (!dir) return fileError(res, errno);
    struct stat st{};
    Fd file = openFile(dir.get(), name, st);
    if (!file) return fileError(res, errno);

    uint64_t size = uint64_t(st.st_size), from = 0, len = size;
    char tag[64];
    snprintf(tag, sizeof tag, "\"%llx-%llx\"", static_cast<unsigned long long>(size),
             static_cast<unsigned long long>(st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000));
    std::string modified = httpDate(st.st_mtime);
    res.add("ETag", tag);
    res.add("Last-Modified", modified);
    res.add("Accept-Ranges", "bytes");
    res.add("Cache-Control", "private, no-cache");
    res.add("Content-Disposition", disposition(name));
    res.add("Content-Security-Policy", "sandbox; default-src 'none'");
    if (req.header("if-none-match") == tag) return res.send(304, "", "");

    // Fortsetzen nur, wenn die Datei noch dieselbe ist.
    std::string condition = req.header("if-range");
    int range = condition.empty() || condition == tag || condition == modified
                    ? parseRange(req.header("range"), size, from, len) : 0;
    if (range < 0) {
        res.add("Content-Range", "bytes */" + std::to_string(size));
        return res.send(416, "text/plain", "");
    }
    if (range > 0)
        res.add("Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(from + len - 1) +
                                     "/" + std::to_string(size));
    if (!res.head(range ? 206 : 200, "application/octet-stream", len) || req.method == "HEAD") return;
    Active active(*d);
    posix_fadvise(file.get(), off_t(from), off_t(len), POSIX_FADV_SEQUENTIAL);
    if (!req.conn->sendFile(file.get(), from, len, [&] { return d->closing.load(); })) res.abort();
}

void Api::zip(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts, names;
    if (!d) return fileError(res, EIO);
    if (!splitPath(req.param("path"), parts)) return fileError(res, ENOENT);
    auto range = req.query.equal_range("name");
    for (auto it = range.first; it != range.second; ++it) {
        std::vector<std::string> one = parts;
        one.push_back(it->second);
        if (it->second.find('/') != std::string::npos || !splitPath(joinPath(one), one))
            return fileError(res, ENOENT);
        names.push_back(it->second);
    }
    if (names.empty()) return fileError(res, ENOENT);
    Fd dir = openDir(*d, parts);
    if (!dir) return fileError(res, errno);
    std::string title = names.size() == 1 ? names[0] : parts.empty() ? "Quick Host" : parts.back();
    res.add("Content-Disposition", disposition(title + ".zip"));
    if (!res.beginChunked(200, "application/zip")) return;
    Active active(*d);
    // Bei einem Fehler reisst die Verbindung ab, damit der Browser ihn anzeigt.
    if (!streamZip(res, *d, dir.get(), names)) res.abort();
}

void Api::makeDir(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts;
    if (!d) return fileError(res, EIO);
    if (!splitPath(req.param("path"), parts)) return fileError(res, ENOENT);
    std::string name = req.param("name"), problem = nameProblem(*d, name);
    if (!problem.empty()) return res.error(400, "bad_name", problem);
    std::lock_guard m(d->mutate);
    Fd dir = openDir(*d, parts);
    if (!dir || mkdirat(dir.get(), name.c_str(), 0777) != 0) return fileError(res, errno);
    d->dirty = true;
    res.json(200, "{}");
}

void Api::rename(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts, source;
    if (!d) return fileError(res, EIO);
    std::string from = req.param("name"), to = req.param("to"), problem = nameProblem(*d, to);
    if (!splitPath(req.param("path"), parts)) return fileError(res, ENOENT);
    source = parts;
    source.push_back(from);
    if (from.find('/') != std::string::npos || !splitPath(joinPath(source), source)) return fileError(res, ENOENT);
    if (!problem.empty()) return res.error(400, "bad_name", problem);
    std::lock_guard m(d->mutate);
    Fd dir = openDir(*d, parts);
    if (!dir) return fileError(res, errno);
    struct stat a{}, b{};
    if (fstatat(dir.get(), from.c_str(), &a, AT_SYMLINK_NOFOLLOW) != 0) return fileError(res, errno);
    std::string current = from;
    if (fstatat(dir.get(), to.c_str(), &b, AT_SYMLINK_NOFOLLOW) == 0) {
        if (a.st_ino != b.st_ino) return fileError(res, EEXIST);
        if (from == to) return res.json(200, "{}");
        // Nur Gross-/Kleinschreibung: FAT und exFAT halten beide Namen fuer gleich und
        // taeten nichts. Der Umweg ueber einen dritten Namen hilft.
        current = "quickhost-" + randomHex(8) + ".tmp";
        if (renameat(dir.get(), from.c_str(), dir.get(), current.c_str()) != 0) return fileError(res, errno);
    }
    if (renameat(dir.get(), current.c_str(), dir.get(), to.c_str()) != 0) {
        int err = errno;
        if (current != from) renameat(dir.get(), current.c_str(), dir.get(), from.c_str());
        return fileError(res, err);
    }
    d->dirty = true;
    res.json(200, "{}");
}

void Api::remove(Request& req, Response& res) {
    DrivePtr d = drives_.find(req.param("drive"));
    std::vector<std::string> parts;
    if (!d) return fileError(res, EIO);
    if (!splitPath(req.param("path"), parts)) return fileError(res, ENOENT);
    Fd dir = openDir(*d, parts);
    if (!dir) return fileError(res, errno);
    Active active(*d);
    auto range = req.query.equal_range("name");
    if (range.first == range.second) return fileError(res, ENOENT);
    for (auto it = range.first; it != range.second; ++it) {
        std::vector<std::string> one = parts;
        one.push_back(it->second);
        if (it->second.find('/') != std::string::npos || !splitPath(joinPath(one), one))
            return fileError(res, ENOENT);
        int err = removeTree(dir.get(), it->second, [&] { return d->closing.load(); });
        d->dirty = true;
        if (err && err != ENOENT) return fileError(res, err);
    }
    res.json(200, "{}");
}

}  // namespace qh
