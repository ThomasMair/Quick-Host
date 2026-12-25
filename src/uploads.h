// Uploads in Stuecken, die nach einem Abbruch an derselben Stelle weitergehen.
//
// Eine unvollstaendige Datei liegt im Ordner .quickhost auf demselben Laufwerk und
// wird erst nach dem letzten Byte an ihren Platz verschoben.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "drives.h"
#include "http.h"

namespace qh {

class Uploads {
public:
    explicit Uploads(DriveManager& drives) : drives_(drives) {}

    void start(Request& req, Response& res);
    void data(Request& req, Response& res);
    void finish(Request& req, Response& res);
    void abort(Request& req, Response& res);
    void list(Request& req, Response& res);

private:
    struct Upload {
        std::string id, client;
        std::mutex io;                    // Haelt, wer gerade an der Datei arbeitet
        std::atomic<bool> cancel{false};  // Neuere Verbindung uebernimmt
        std::atomic<int64_t> lastActive{0};
        // Ab hier durch io geschuetzt:
        std::weak_ptr<Drive> drive;
        std::string dir, name, mode;
        uint64_t size = 0, mtime = 0;
        uint64_t written = 0;             // Angekommen
        uint64_t durable = 0;             // Sicher auf dem Laufwerk
        std::string finalName;            // Gesetzt, sobald fertig
    };
    using UploadPtr = std::shared_ptr<Upload>;

    UploadPtr get(const std::string& id);
    static bool lock(Upload& u, std::unique_lock<std::mutex>& guard);

    DriveManager& drives_;
    std::mutex mutex_;
    std::map<std::string, UploadPtr> uploads_;
};

}  // namespace qh
