#include "zip.h"

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>

#include "files.h"
#include "util.h"

namespace qh {

namespace {

constexpr uint32_t kBig = 0xFFFFFFFF;

void put(std::string& s, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) s += char(v >> (8 * i));
}

class Zip {
public:
    Zip(Response& res, const Drive& drive) : res_(res), drive_(drive), buf_(512 * 1024) {}

    bool add(int dir, const std::string& name, const std::string& prefix, int depth) {
        if (depth > 100) return true;
        struct stat st{};
        if (fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return !drive_.closing;
        std::string full = prefix + name;
        if (S_ISDIR(st.st_mode)) {
            Fd sub(openat(dir, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!sub) return false;
            if (!entry(full + "/", st, -1)) return false;
            std::vector<std::string> names = listNames(sub.get());
            std::sort(names.begin(), names.end());
            for (const std::string& n : names)
                if (!add(sub.get(), n, full + "/", depth + 1)) return false;
            return true;
        }
        if (!S_ISREG(st.st_mode)) return true;
        Fd f = openFile(dir, name, st);
        return f && entry(full, st, f.get());
    }

    bool finish() {
        uint64_t start = offset_, size = central_.size();
        std::string end;
        if (count_ >= 0xFFFF || start >= kBig || size >= kBig) {
            put(end, 0x06064b50, 4); put(end, 44, 8); put(end, 45, 2); put(end, 45, 2);
            put(end, 0, 4); put(end, 0, 4); put(end, count_, 8); put(end, count_, 8);
            put(end, size, 8); put(end, start, 8);
            put(end, 0x07064b50, 4); put(end, 0, 4); put(end, start + size, 8); put(end, 1, 4);
        }
        uint64_t n = std::min<uint64_t>(count_, 0xFFFF);
        put(end, 0x06054b50, 4); put(end, 0, 4); put(end, n, 2); put(end, n, 2);
        put(end, std::min<uint64_t>(size, kBig), 4); put(end, std::min<uint64_t>(start, kBig), 4);
        put(end, 0, 2);
        return write(central_) && write(end) && res_.endChunked();
    }

private:
    bool write(std::string_view s) {
        offset_ += s.size();
        return res_.chunk(s, [this] { return drive_.closing.load(); });
    }

    bool entry(const std::string& name, const struct stat& st, int fd) {
        uint64_t size = fd >= 0 ? uint64_t(st.st_size) : 0, at = offset_;
        bool big = size >= kBig;
        // Bit 3: Pruefsumme folgt nach den Daten. Bit 11: Name ist UTF-8.
        uint16_t flags = uint16_t((fd >= 0 ? 8 : 0) | 0x800), version = big ? 45 : 20;
        tm t{};
        localtime_r(&st.st_mtime, &t);
        int year = std::clamp(t.tm_year - 80, 0, 127);
        uint32_t stamp = uint32_t(year << 9 | (t.tm_mon + 1) << 5 | t.tm_mday) << 16 |
                         uint32_t(t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec / 2);

        std::string h;
        put(h, 0x04034b50, 4); put(h, version, 2); put(h, flags, 2); put(h, 0, 2); put(h, stamp, 4);
        put(h, 0, 4); put(h, big ? kBig : 0, 4); put(h, big ? kBig : 0, 4);
        put(h, name.size(), 2); put(h, big ? 20 : 0, 2);
        h += name;
        if (big) { put(h, 1, 2); put(h, 16, 2); put(h, 0, 8); put(h, 0, 8); }
        if (!write(h)) return false;

        uint32_t crc = 0;
        for (uint64_t left = size; left > 0;) {
            ssize_t n = read(fd, buf_.data(), size_t(std::min<uint64_t>(left, buf_.size())));
            if (n <= 0) return false;  // Lieber abbrechen als eine kaputte ZIP liefern
            crc = crc32(crc, buf_.data(), size_t(n));
            if (!write({reinterpret_cast<char*>(buf_.data()), size_t(n)})) return false;
            left -= uint64_t(n);
        }
        if (fd >= 0) {
            std::string d;
            put(d, 0x08074b50, 4); put(d, crc, 4); put(d, size, big ? 8 : 4); put(d, size, big ? 8 : 4);
            if (!write(d)) return false;
        }

        std::string extra;
        if (big) { put(extra, size, 8); put(extra, size, 8); }
        if (at >= kBig) put(extra, at, 8);
        put(central_, 0x02014b50, 4); put(central_, 45, 2); put(central_, extra.empty() ? version : 45, 2);
        put(central_, flags, 2); put(central_, 0, 2); put(central_, stamp, 4); put(central_, crc, 4);
        put(central_, std::min<uint64_t>(size, kBig), 4); put(central_, std::min<uint64_t>(size, kBig), 4);
        put(central_, name.size(), 2); put(central_, extra.empty() ? 0 : extra.size() + 4, 2);
        put(central_, 0, 2); put(central_, 0, 2); put(central_, 0, 2);
        put(central_, fd < 0 ? 0x10 : 0, 4); put(central_, std::min<uint64_t>(at, kBig), 4);
        central_ += name;
        if (!extra.empty()) { put(central_, 1, 2); put(central_, extra.size(), 2); central_ += extra; }
        count_++;
        return true;
    }

    Response& res_;
    const Drive& drive_;
    std::vector<uint8_t> buf_;
    std::string central_;
    uint64_t offset_ = 0, count_ = 0;
};

}  // namespace

bool streamZip(Response& res, const Drive& drive, int dir, const std::vector<std::string>& names) {
    Zip zip(res, drive);
    for (const std::string& n : names)
        if (!zip.add(dir, n, "", 0)) return false;
    return zip.finish();
}

}  // namespace qh
