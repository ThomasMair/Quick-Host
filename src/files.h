// Dateizugriffe, die ein Laufwerk nie verlassen und keinen Verknuepfungen folgen.
#pragma once
#include <sys/stat.h>

#include <functional>
#include <string>
#include <vector>

#include "drives.h"

namespace qh {

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(o.release()) {}
    Fd& operator=(Fd&& o) noexcept { reset(o.release()); return *this; }
    ~Fd() { reset(); }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    int release() { int f = fd_; fd_ = -1; return f; }
    void reset(int fd = -1);
private:
    int fd_;
};

// Verstecktes Verzeichnis fuer noch unvollstaendige Uploads.
extern const std::string kWorkDir;

// Zerlegt "a/b/c"; false bei "..", leeren Teilen oder dem Arbeitsverzeichnis.
bool splitPath(const std::string& path, std::vector<std::string>& parts);
std::string joinPath(const std::vector<std::string>& parts);

// Grund, warum ein Name auf diesem Laufwerk nicht geht, oder "".
std::string nameProblem(const Drive& d, const std::string& name);
// Ersetzt auf Windows-Dateisystemen verbotene Zeichen durch "_".
std::string cleanName(const Drive& d, std::string name);

Fd openDir(const Drive& d, const std::vector<std::string>& parts, bool create = false);
Fd openFile(int dir, const std::string& name, struct stat& st);

std::vector<std::string> listNames(int dir);
bool hiddenInRoot(const std::string& name);
// Liefert 0 oder errno.
int removeTree(int dir, const std::string& name, const std::function<bool()>& stop, int depth = 0);

}  // namespace qh
