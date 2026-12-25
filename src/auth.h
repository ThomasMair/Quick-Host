// Anmeldung mit einem gemeinsamen Passwort. Speichert nichts auf der Platte.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace qh {

class Auth {
public:
    explicit Auth(std::string password);

    bool configured() const { return configured_; }
    bool check(std::string_view password) const;

    std::string createToken() const;
    bool validToken(const std::string& token) const;
    bool needsRenewal(const std::string& token) const;

    // Sekunden, die diese Adresse noch warten muss.
    int waitSeconds(const std::string& address);
    void failed(const std::string& address);
    void succeeded(const std::string& address);

    static constexpr int64_t kLifetime = 30 * 24 * 3600;

private:
    struct Attempts { int count = 0; int64_t blockedUntil = 0; int64_t last = 0; };

    std::string password_;
    std::string key_;
    bool configured_;
    std::mutex mutex_;
    std::map<std::string, Attempts> attempts_;
};

}  // namespace qh
