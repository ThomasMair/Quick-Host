// Verteilt Anfragen: Weboberflaeche, Anmeldung und Dateifunktionen.
#pragma once
#include <string>
#include <vector>

#include "auth.h"
#include "drives.h"
#include "http.h"
#include "uploads.h"

namespace qh {

class Api {
public:
    Api(DriveManager& drives, Auth& auth, const std::string& domains);
    void handle(Request& req, Response& res);

private:
    void asset(Request& req, Response& res);
    void state(Request& req, Response& res);
    void login(Request& req, Response& res);
    void drives(Response& res);
    void list(Request& req, Response& res);
    void download(Request& req, Response& res);
    void zip(Request& req, Response& res);
    void makeDir(Request& req, Response& res);
    void rename(Request& req, Response& res);
    void remove(Request& req, Response& res);

    bool hostAllowed(const std::string& host) const;
    void setCookie(Request& req, Response& res, const std::string& value, int64_t age) const;

    DriveManager& drives_;
    Auth& auth_;
    Uploads uploads_;
    std::vector<std::string> domains_;
};

}  // namespace qh
