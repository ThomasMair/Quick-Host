// Quick Host: gibt jedes angesteckte USB-Laufwerk ueber den Browser frei.
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cstdlib>
#include <thread>

#include "api.h"
#include "auth.h"
#include "drives.h"
#include "http.h"

namespace {

constexpr uint16_t kPort = 8090;

std::string env(const char* name) {
    const char* v = getenv(name);
    return v ? v : "";
}

}  // namespace

int main() {
    umask(0);
    signal(SIGPIPE, SIG_IGN);
    // Im Container gibt es keine Zeitzonen-Dateien; dies ist die deutsche Regel.
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 0);
    tzset();

    // Alle Threads erben die Sperre, nur der Hauptthread wartet auf das Ende.
    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGINT);
    pthread_sigmask(SIG_BLOCK, &stop, nullptr);

    static qh::DriveManager drives;
    static qh::Auth auth(env("PASSWORD"));
    static qh::Api api(drives, auth, env("DOMAIN"));

    if (!auth.configured()) fprintf(stderr, "In der docker-compose.yml ist noch kein PASSWORD gesetzt.\n");
    drives.startError = drives.prepare();
    if (drives.startError.empty()) std::thread([] { drives.run(); }).detach();
    else fprintf(stderr, "%s\n", drives.startError.c_str());

    std::thread([] {
        int err = qh::serve(kPort, [](qh::Request& req, qh::Response& res) { api.handle(req, res); });
        fprintf(stderr, "Port %d laesst sich nicht oeffnen: %s\n", kPort, strerror(err));
        _exit(1);
    }).detach();
    fprintf(stderr, "Quick Host laeuft auf Port %d.\n", kPort);

    int sig = 0;
    sigwait(&stop, &sig);
    drives.shutdown();
    _exit(0);
}
