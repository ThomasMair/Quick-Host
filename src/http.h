// Schlanker HTTP/1.1-Server fuer den Betrieb hinter Caddy.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qh {

using Headers = std::vector<std::pair<std::string, std::string>>;
using Params = std::multimap<std::string, std::string>;

Params parseForm(std::string_view s);

class Conn {
public:
    explicit Conn(int fd) : fd_(fd) {}
    int fd() const { return fd_; }

    // Eingehend. Liefert >0 Bytes, 0 bei Verbindungsende, -1 bei Fehler oder Stillstand.
    ssize_t readSome(char* buf, size_t len, int stallMs, const std::function<bool()>& stop = {});
    bool readHead(std::string& head, int idleMs);

    // Ausgehend. false, wenn die Gegenseite weg ist.
    bool writeAll(std::string_view data, const std::function<bool()>& stop = {});
    bool sendFile(int file, uint64_t offset, uint64_t len, const std::function<bool()>& stop);

    void drain(uint64_t max);

private:
    int fd_;
    std::string pending_;  // Schon gelesene, noch nicht verarbeitete Bytes
};

struct Request {
    std::string method, path;
    Params query;
    std::map<std::string, std::string> headers;
    uint64_t length = 0;      // Groesse des Inhalts
    uint64_t consumed = 0;    // Davon bereits gelesen
    bool keepAlive = true;
    bool expectContinue = false;
    Conn* conn = nullptr;

    std::string header(const std::string& name) const;
    std::string param(const std::string& name) const;
    // Liest kleine Formulare vollstaendig ein und fuegt sie zu `query` hinzu.
    bool readForm(size_t max);
    ssize_t readBody(char* buf, size_t len, int stallMs, const std::function<bool()>& stop = {});
};

class Response {
public:
    Response(Request& req) : req_(req) {}

    void add(std::string name, std::string value) { extra_.emplace_back(std::move(name), std::move(value)); }
    void send(int status, std::string_view type, std::string_view body);
    void json(int status, std::string_view body) { send(status, "application/json; charset=utf-8", body); }
    void error(int status, std::string_view code, std::string_view message);

    // Nur Kopfzeilen; danach schreibt der Aufrufer genau `length` Bytes.
    bool head(int status, std::string_view type, uint64_t length);
    // Inhalt unbekannter Laenge.
    bool beginChunked(int status, std::string_view type);
    bool chunk(std::string_view data, const std::function<bool()>& stop = {});
    bool endChunked();

    void abort() { broken_ = true; }  // Verbindung nach dieser Antwort trennen
    bool started() const { return started_; }
    bool broken() const { return broken_; }

private:
    std::string start(int status, std::string_view type);
    Request& req_;
    Headers extra_;
    bool started_ = false;
    bool broken_ = false;
};

using Handler = std::function<void(Request&, Response&)>;

// Laeuft endlos; liefert nur zurueck, wenn der Port nicht geoeffnet werden kann.
int serve(uint16_t port, const Handler& handler);

}  // namespace qh
