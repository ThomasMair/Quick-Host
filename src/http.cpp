#include "http.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <string.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <exception>

#include "util.h"

namespace qh {

namespace {

constexpr size_t kMaxHead = 32 * 1024;
constexpr int kMaxConnections = 256;
constexpr int kTickSeconds = 5;           // So oft pruefen wartende Zugriffe `stop`
constexpr int kIdleMs = 150'000;          // Laenger als Caddys 2 Minuten
constexpr int kWriteStallMs = 600'000;    // Pausierter Download im Browser

std::atomic<int> connections{0};

const char* reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 206: return "Partial Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 416: return "Range Not Satisfiable";
        case 421: return "Misdirected Request";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default: return "Error";
    }
}

bool waiting(int err) { return err == EAGAIN || err == EWOULDBLOCK; }

}  // namespace

Params parseForm(std::string_view s) {
    Params out;
    for (const std::string& part : split(s, '&')) {
        if (part.empty()) continue;
        size_t eq = part.find('=');
        std::string_view key(part), value;
        if (eq != std::string::npos) {
            value = key.substr(eq + 1);
            key = key.substr(0, eq);
        }
        out.emplace(urlDecode(key, true), urlDecode(value, true));
    }
    return out;
}

ssize_t Conn::readSome(char* buf, size_t len, int stallMs, const std::function<bool()>& stop) {
    if (!pending_.empty()) {
        size_t n = std::min(len, pending_.size());
        memcpy(buf, pending_.data(), n);
        pending_.erase(0, n);
        return ssize_t(n);
    }
    int64_t deadline = nowMs() + stallMs;
    for (;;) {
        ssize_t n = recv(fd_, buf, len, 0);
        if (n >= 0) return n;
        if (errno != EINTR && !waiting(errno)) return -1;
        if ((stop && stop()) || nowMs() >= deadline) return -1;
    }
}

bool Conn::readHead(std::string& head, int idleMs) {
    std::string data;
    std::swap(data, pending_);
    char buf[4096];
    for (;;) {
        size_t end = data.find("\r\n\r\n");
        if (end != std::string::npos) {
            pending_ = data.substr(end + 4);
            data.resize(end);
            head = std::move(data);
            return true;
        }
        if (data.size() > kMaxHead) {
            head.clear();
            return true;  // Leerer Kopf: Aufrufer antwortet mit 431
        }
        ssize_t n = readSome(buf, sizeof buf, data.empty() ? idleMs : 30'000);
        if (n <= 0) return false;
        data.append(buf, size_t(n));
    }
}

bool Conn::writeAll(std::string_view data, const std::function<bool()>& stop) {
    int64_t deadline = nowMs() + kWriteStallMs;
    while (!data.empty()) {
        ssize_t n = ::send(fd_, data.data(), data.size(), MSG_NOSIGNAL);
        if (n > 0) {
            data.remove_prefix(size_t(n));
            deadline = nowMs() + kWriteStallMs;
        } else if (errno != EINTR && !waiting(errno)) {
            return false;
        } else if ((stop && stop()) || nowMs() >= deadline) {
            return false;
        }
    }
    return true;
}

bool Conn::sendFile(int file, uint64_t offset, uint64_t len, const std::function<bool()>& stop) {
    // Der Kernel reicht die Daten direkt vom Laufwerk an die Verbindung weiter.
    int64_t deadline = nowMs() + kWriteStallMs;
    off_t pos = off_t(offset);
    while (len > 0) {
        if (stop()) return false;
        ssize_t n = sendfile(fd_, file, &pos, size_t(std::min<uint64_t>(len, 2 << 20)));
        if (n > 0) {
            len -= uint64_t(n);
            deadline = nowMs() + kWriteStallMs;
        } else if (n == 0) {
            return false;  // Datei wurde inzwischen kuerzer
        } else if (errno != EINTR && !waiting(errno)) {
            return false;
        } else if (nowMs() >= deadline) {
            return false;
        }
    }
    return true;
}

void Conn::drain(uint64_t max) {
    char buf[16384];
    int64_t deadline = nowMs() + 5000;
    while (max > 0 && nowMs() < deadline) {
        ssize_t n = recv(fd_, buf, sizeof buf, 0);
        if (n <= 0) return;
        max -= std::min<uint64_t>(max, uint64_t(n));
    }
}

std::string Request::header(const std::string& name) const {
    auto it = headers.find(name);
    return it == headers.end() ? "" : it->second;
}

std::string Request::param(const std::string& name) const {
    auto it = query.find(name);
    return it == query.end() ? "" : it->second;
}

ssize_t Request::readBody(char* buf, size_t len, int stallMs, const std::function<bool()>& stop) {
    uint64_t left = length - consumed;
    if (left == 0) return 0;
    if (expectContinue) {
        expectContinue = false;
        if (!conn->writeAll("HTTP/1.1 100 Continue\r\n\r\n")) return -1;
    }
    ssize_t n = conn->readSome(buf, size_t(std::min<uint64_t>(len, left)), stallMs, stop);
    if (n > 0) consumed += uint64_t(n);
    return n;
}

bool Request::readForm(size_t max) {
    if (length > max) return false;
    std::string body(size_t(length), '\0');
    size_t done = 0;
    while (done < body.size()) {
        ssize_t n = readBody(body.data() + done, body.size() - done, 30'000);
        if (n <= 0) return false;
        done += size_t(n);
    }
    query.merge(parseForm(body));
    return true;
}

std::string Response::start(int status, std::string_view type) {
    started_ = true;
    // Ein nicht gelesener Rest wuerde als naechste Anfrage missverstanden.
    if (req_.consumed < req_.length) broken_ = true;
    std::string h = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\n";
    if (!type.empty()) h += "Content-Type: " + std::string(type) + "\r\n";
    h += "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n";
    bool cache = false;
    for (auto& [k, v] : extra_) {
        h += k + ": " + v + "\r\n";
        cache |= k == "Cache-Control";
    }
    if (!cache) h += "Cache-Control: no-store\r\n";
    if (broken_ || !req_.keepAlive) h += "Connection: close\r\n";
    return h;
}

void Response::send(int status, std::string_view type, std::string_view body) {
    std::string h = start(status, type);
    if (status != 304) h += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    h += "\r\n";
    if (req_.method != "HEAD" && status != 304) h += body;
    if (!req_.conn->writeAll(h)) broken_ = true;
}

void Response::error(int status, std::string_view code, std::string_view message) {
    json(status, "{\"error\":" + jsonString(code) + ",\"message\":" + jsonString(message) + "}");
}

bool Response::head(int status, std::string_view type, uint64_t length) {
    std::string h = start(status, type) + "Content-Length: " + std::to_string(length) + "\r\n\r\n";
    if (!req_.conn->writeAll(h)) broken_ = true;
    return !broken_;
}

bool Response::beginChunked(int status, std::string_view type) {
    if (!req_.conn->writeAll(start(status, type) + "Transfer-Encoding: chunked\r\n\r\n")) broken_ = true;
    return !broken_;
}

bool Response::chunk(std::string_view data, const std::function<bool()>& stop) {
    if (data.empty()) return true;
    char size[24];
    int n = snprintf(size, sizeof size, "%zx\r\n", data.size());
    if (!req_.conn->writeAll({size, size_t(n)}, stop) || !req_.conn->writeAll(data, stop) ||
        !req_.conn->writeAll("\r\n", stop))
        broken_ = true;
    return !broken_;
}

bool Response::endChunked() {
    if (!req_.conn->writeAll("0\r\n\r\n")) broken_ = true;
    return !broken_;
}

namespace {

// Liefert 0 oder den HTTP-Fehlerstatus.
int parseHead(const std::string& head, Request& req) {
    if (head.empty()) return 431;
    std::vector<std::string> lines;
    for (size_t pos = 0; pos <= head.size();) {
        size_t end = head.find("\r\n", pos);
        if (end == std::string::npos) end = head.size();
        lines.push_back(head.substr(pos, end - pos));
        pos = end + 2;
    }
    auto first = split(lines[0], ' ');
    if (first.size() != 3 || first[1].empty() || first[1][0] != '/') return 400;
    if (first[2] != "HTTP/1.1" && first[2] != "HTTP/1.0") return 400;
    req.method = first[0];
    size_t q = first[1].find('?');
    req.path = urlDecode(first[1].substr(0, q), false);
    if (q != std::string::npos) req.query = parseForm(std::string_view(first[1]).substr(q + 1));

    for (size_t i = 1; i < lines.size(); i++) {
        size_t colon = lines[i].find(':');
        if (colon == 0 || colon == std::string::npos) return 400;
        std::string name = lower(std::string_view(lines[i]).substr(0, colon));
        if (name.find_first_of(" \t") != std::string::npos) return 400;
        std::string value = trim(std::string_view(lines[i]).substr(colon + 1));
        auto [it, fresh] = req.headers.emplace(name, value);
        if (fresh) continue;
        if (name == "content-length" || name == "host" || name == "transfer-encoding") return 400;
        it->second += (name == "cookie" ? "; " : ", ") + value;
    }
    if (req.headers.count("transfer-encoding")) return 411;
    if (req.headers.count("content-length") && !parseU64(req.header("content-length"), req.length)) return 400;
    std::string connection = lower(req.header("connection"));
    req.keepAlive = first[2] == "HTTP/1.1" ? connection != "close" : connection == "keep-alive";
    req.expectContinue = lower(req.header("expect")) == "100-continue";
    return 0;
}

struct Job {
    int fd;
    const Handler* handler;
};

void handleConnection(int fd, const Handler& handler) {
    timeval tick{kTickSeconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof tick);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tick, sizeof tick);
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);

    Conn conn(fd);
    std::string head;
    while (conn.readHead(head, kIdleMs)) {
        Request req;
        req.conn = &conn;
        Response res(req);
        int bad = parseHead(head, req);
        if (bad) {
            req.keepAlive = false;
            res.error(bad, "bad_request", "Ungültige Anfrage.");
        } else {
            try {
                handler(req, res);
            } catch (const std::exception&) {
                if (!res.started()) res.error(503, "internal", "Der Server ist gerade überlastet.");
                res.abort();
            }
            if (!res.started()) res.error(404, "not_found", "Nicht gefunden.");
        }
        if (res.broken() || !req.keepAlive) {
            // Antwort noch ankommen lassen, bevor die Verbindung endet.
            ::shutdown(fd, SHUT_WR);
            conn.drain(64 << 20);
            break;
        }
    }
}

void* connectionThread(void* arg) {
    Job* job = static_cast<Job*>(arg);
    handleConnection(job->fd, *job->handler);
    close(job->fd);
    delete job;
    connections--;
    return nullptr;
}

}  // namespace

int serve(uint16_t port, const Handler& handler) {
    int s = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int on = 1, off = 0;
    int bound = -1;
    if (s >= 0) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(port);
        bound = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    }
    if (bound != 0) {  // Docker ohne IPv6
        if (s >= 0) close(s);
        s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return errno;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return errno;
    }
    if (listen(s, 128) != 0) return errno;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    for (;;) {
        int fd = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM || errno == ENOBUFS) {
                timespec pause{0, 100'000'000};
                nanosleep(&pause, nullptr);
            }
            continue;
        }
        if (connections >= kMaxConnections) {
            static const char busy[] =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)!::send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
            close(fd);
            continue;
        }
        connections++;
        Job* job = new Job{fd, &handler};
        pthread_t t;
        if (pthread_create(&t, &attr, connectionThread, job) != 0) {
            connections--;
            close(fd);
            delete job;
        }
    }
}

}  // namespace qh
