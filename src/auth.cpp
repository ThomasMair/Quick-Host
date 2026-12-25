#include "auth.h"

#include <time.h>

#include <algorithm>

#include "util.h"

namespace qh {

namespace {

constexpr int kFreeAttempts = 5;
constexpr size_t kMaxAddresses = 2048;

std::string text(const Digest& d) { return {reinterpret_cast<const char*>(d.data()), d.size()}; }

// Token: Ablaufzeit . Zufall . Signatur
bool expiry(const std::string& token, uint64_t& out) {
    return parseU64(std::string_view(token).substr(0, token.find('.')), out);
}

}  // namespace

Auth::Auth(std::string password) : password_(std::move(password)) {
    configured_ = !password_.empty() && password_ != "HIER_DEIN_PASSWORT";
    // Aus dem Passwort abgeleitet: Anmeldungen ueberleben einen Neustart, und ein
    // neues Passwort meldet alle ab. Die vielen Runden bremsen das Durchprobieren.
    key_ = text(pbkdf2(password_, "quickhost-session-v1", 100'000));
}

bool Auth::check(std::string_view password) const {
    return configured_ && equalConstantTime(password, password_);
}

std::string Auth::createToken() const {
    std::string body = std::to_string(time(nullptr) + kLifetime) + "." + randomHex(12);
    Digest sig = hmacSha256(key_, body);
    return body + "." + hex(sig.data(), sig.size());
}

bool Auth::validToken(const std::string& token) const {
    size_t dot = token.rfind('.');
    uint64_t until = 0;
    if (!configured_ || token.size() > 200 || dot == std::string::npos || !expiry(token, until)) return false;
    Digest sig = hmacSha256(key_, std::string_view(token).substr(0, dot));
    return equalConstantTime(hex(sig.data(), sig.size()), std::string_view(token).substr(dot + 1)) &&
           int64_t(until) > time(nullptr);
}

bool Auth::needsRenewal(const std::string& token) const {
    uint64_t until = 0;
    return expiry(token, until) && int64_t(until) - time(nullptr) < kLifetime - 24 * 3600;
}

int Auth::waitSeconds(const std::string& address) {
    std::lock_guard lock(mutex_);
    auto it = attempts_.find(address);
    if (it == attempts_.end()) return 0;
    int64_t left = it->second.blockedUntil - nowMs();
    return left > 0 ? int(left / 1000 + 1) : 0;
}

void Auth::failed(const std::string& address) {
    std::lock_guard lock(mutex_);
    int64_t now = nowMs();
    std::erase_if(attempts_, [&](auto& e) { return now - e.second.last > 3'600'000; });
    if (attempts_.size() >= kMaxAddresses && !attempts_.count(address)) {
        auto oldest = std::min_element(attempts_.begin(), attempts_.end(), [](auto& a, auto& b) {
            return a.second.last < b.second.last;
        });
        attempts_.erase(oldest);
    }
    Attempts& a = attempts_[address];
    a.last = now;
    if (++a.count >= kFreeAttempts) {
        int doublings = std::min(a.count - kFreeAttempts, 5);
        a.blockedUntil = now + std::min<int64_t>(15'000ll << doublings, 300'000);
    }
}

void Auth::succeeded(const std::string& address) {
    std::lock_guard lock(mutex_);
    attempts_.erase(address);
}

}  // namespace qh
