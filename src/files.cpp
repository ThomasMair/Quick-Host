#include "files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "util.h"

namespace qh {

const std::string kWorkDir = ".quickhost";

void Fd::reset(int fd) {
    if (fd_ >= 0) close(fd_);
    fd_ = fd;
}

bool splitPath(const std::string& path, std::vector<std::string>& parts) {
    parts.clear();
    if (path.empty()) return true;
    if (path.size() > 8192 || path.find('\0') != std::string::npos) return false;
    parts = split(path, '/');
    for (const std::string& p : parts)
        if (p.empty() || p == "." || p == "..") return false;
    return lower(parts[0]) != kWorkDir;
}

std::string joinPath(const std::vector<std::string>& parts) {
    std::string out;
    for (const std::string& p : parts) out += (out.empty() ? "" : "/") + p;
    return out;
}

namespace {
bool forbidden(char c) {
    return uint8_t(c) < 0x20 || c == 0x7F || std::string_view("\\:*?\"<>|").find(c) != std::string_view::npos;
}
}  // namespace

std::string nameProblem(const Drive& d, const std::string& name) {
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos || !validUtf8(name))
        return "Dieser Name ist nicht erlaubt.";
    if (lower(name) == kWorkDir) return "Dieser Name ist reserviert.";
    if (d.windowsNames()) {
        for (char c : name)
            if (forbidden(c)) return "Der Name darf keines dieser Zeichen enthalten: \\ / : * ? \" < > |";
        if (name.back() == ' ' || name.back() == '.')
            return "Der Name darf nicht mit einem Punkt oder Leerzeichen enden.";
        if (utf16Length(name) > 255) return "Der Name ist zu lang.";
    } else if (name.size() > 255) {
        return "Der Name ist zu lang.";
    }
    return "";
}

std::string cleanName(const Drive& d, std::string name) {
    if (!d.windowsNames()) return name;
    for (char& c : name)
        if (forbidden(c)) c = '_';
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.back() = '_';
    return name;
}

Fd openDir(const Drive& d, const std::vector<std::string>& parts, bool create) {
    Fd dir(openat(d.root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (const std::string& p : parts) {
        if (!dir) break;
        // O_NOFOLLOW bei jedem Schritt: Eine Verknuepfung auf dem Stick kann nicht
        // aus dem Laufwerk herausfuehren.
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int next = openat(dir.get(), p.c_str(), flags);
        if (next < 0 && errno == ENOENT && create && nameProblem(d, p).empty()) {
            if (mkdirat(dir.get(), p.c_str(), 0777) == 0 || errno == EEXIST)
                next = openat(dir.get(), p.c_str(), flags);
        }
        dir.reset(next);
    }
    return dir;
}

Fd openFile(int dir, const std::string& name, struct stat& st) {
    // O_NONBLOCK: Eine Pipe auf dem Laufwerk darf den Server nicht anhalten.
    Fd f(openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (f && (fstat(f.get(), &st) != 0 || !S_ISREG(st.st_mode))) {
        f.reset();
        errno = ENOENT;
    }
    return f;
}

std::vector<std::string> listNames(int dir) {
    std::vector<std::string> out;
    int copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (copy < 0) return out;
    DIR* d = fdopendir(copy);
    if (!d) {
        close(copy);
        return out;
    }
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n != "." && n != "..") out.push_back(std::move(n));
    }
    closedir(d);
    return out;
}

bool hiddenInRoot(const std::string& name) {
    static const char* names[] = {".quickhost", "system volume information", "$recycle.bin", "lost+found",
                                  ".trashes", ".spotlight-v100", ".fseventsd"};
    std::string l = lower(name);
    for (const char* n : names)
        if (l == n) return true;
    return false;
}

int removeTree(int dir, const std::string& name, const std::function<bool()>& stop, int depth) {
    if (stop()) return ECANCELED;
    if (depth > 100) return ENAMETOOLONG;
    if (unlinkat(dir, name.c_str(), 0) == 0) return 0;
    int first = errno;
    Fd sub(openat(dir, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!sub) return first;
    for (const std::string& child : listNames(sub.get()))
        if (int err = removeTree(sub.get(), child, stop, depth + 1)) return err;
    sub.reset();
    return unlinkat(dir, name.c_str(), AT_REMOVEDIR) == 0 ? 0 : errno;
}

}  // namespace qh
