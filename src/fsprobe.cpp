#include "fsprobe.h"

#include <string.h>
#include <unistd.h>

#include <vector>

#include "util.h"

namespace qh {

namespace {

bool readAt(int fd, uint64_t off, void* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, static_cast<char*>(buf) + done, len - done, off_t(off + done));
        if (n <= 0) return false;
        done += size_t(n);
    }
    return true;
}

uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return uint32_t(le16(p)) | uint32_t(le16(p + 2)) << 16; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

// FAT-Namen stehen in einer alten Codepage; nur ASCII ist eindeutig.
std::string oemLabel(const uint8_t* p, size_t n) {
    std::string s = trim({reinterpret_cast<const char*>(p), n});
    for (char& c : s)
        if (uint8_t(c) >= 0x80 || uint8_t(c) < 0x20) c = '_';
    return s == "NO NAME" ? "" : s;
}

std::string fatRootLabel(int fd, uint64_t off, size_t bytes) {
    std::vector<uint8_t> dir(bytes);
    if (!readAt(fd, off, dir.data(), bytes)) return "";
    for (size_t i = 0; i + 32 <= bytes; i += 32) {
        const uint8_t* e = &dir[i];
        if (e[0] == 0) break;
        if (e[0] != 0xE5 && (e[11] & 0x3F) == 0x08) return oemLabel(e, 11);
    }
    return "";
}

std::string exfatLabel(int fd, const uint8_t* b) {
    unsigned sectorShift = b[0x6C], clusterShift = sectorShift + b[0x6D];
    if (sectorShift < 9 || sectorShift > 12 || clusterShift > 25) return "";
    uint32_t root = le32(b + 0x60);
    if (root < 2) return "";
    uint64_t off = (uint64_t(le32(b + 0x58)) << sectorShift) + (uint64_t(root - 2) << clusterShift);
    uint8_t dir[512];
    if (!readAt(fd, off, dir, sizeof dir)) return "";
    for (size_t i = 0; i < sizeof dir; i += 32)
        if (dir[i] == 0x83 && dir[i + 1] <= 11) return utf16leToUtf8(dir + i + 2, dir[i + 1]);
    return "";
}

// Der Name steht in der Datei $Volume, dem vierten Eintrag der MFT.
std::string ntfsLabel(int fd, const uint8_t* b) {
    uint32_t sector = le16(b + 0x0B);
    uint32_t spc = b[0x0D];
    if (spc > 0x80) spc = 1u << (256 - spc);
    if (sector < 256 || sector > 4096 || spc == 0) return "";
    uint64_t cluster = uint64_t(sector) * spc;
    int8_t raw = int8_t(b[0x40]);
    uint64_t recSize = raw > 0 ? uint64_t(raw) * cluster : raw > -31 ? 1ull << -raw : 0;
    if (recSize < 512 || recSize > 65536) return "";
    std::vector<uint8_t> r(recSize);
    if (!readAt(fd, le64(b + 0x30) * cluster + 3 * recSize, r.data(), recSize)) return "";
    if (memcmp(r.data(), "FILE", 4) != 0) return "";
    size_t usa = le16(&r[4]), count = le16(&r[6]);
    if (usa + count * 2 > recSize) return "";
    for (size_t i = 1; i < count && i * 512 <= recSize; i++)
        memcpy(&r[i * 512 - 2], &r[usa + i * 2], 2);
    for (size_t p = le16(&r[0x14]); p + 24 <= recSize;) {
        uint32_t type = le32(&r[p]), len = le32(&r[p + 4]);
        if (type == 0xFFFFFFFF || len < 24 || p + len > recSize) break;
        if (type == 0x60 && r[p + 8] == 0) {
            uint32_t size = le32(&r[p + 16]), start = le16(&r[p + 20]);
            if (uint64_t(start) + size <= len) return utf16leToUtf8(&r[p + start], size / 2);
        }
        p += len;
    }
    return "";
}

}  // namespace

FsInfo probeFs(int fd) {
    FsInfo f;
    std::vector<uint8_t> b(4096);
    if (!readAt(fd, 0, b.data(), b.size())) {
        f.hint = "Das Laufwerk lässt sich nicht lesen.";
        return f;
    }

    if (memcmp(&b[3], "EXFAT   ", 8) == 0) {
        f.type = "exfat";
        f.name = "exFAT";
        f.uuid = hex(&b[0x64], 4);
        f.label = exfatLabel(fd, b.data());
        return f;
    }
    if (memcmp(&b[3], "NTFS    ", 8) == 0) {
        f.type = "ntfs";
        f.name = "NTFS";
        f.uuid = hex(&b[0x48], 8);
        f.label = ntfsLabel(fd, b.data());
        return f;
    }
    if (memcmp(&b[3], "-FVE-FS-", 8) == 0) {
        f.name = "BitLocker";
        f.hint = "Das Laufwerk ist mit BitLocker verschlüsselt.";
        return f;
    }

    // ext2, ext3 und ext4 laufen alle ueber den ext4-Treiber.
    const uint8_t* s = &b[1024];
    if (le16(s + 56) == 0xEF53) {
        uint32_t compat = le32(s + 92), incompat = le32(s + 96);
        f.type = "ext4";
        f.name = (incompat & 0x40) ? "ext4" : (compat & 4) ? "ext3" : "ext2";
        f.uuid = hex(s + 104, 16);
        f.label = trim({reinterpret_cast<const char*>(s + 120), 16});
        return f;
    }

    if (b[510] == 0x55 && b[511] == 0xAA) {
        uint32_t sector = le16(&b[0x0B]), spc = b[0x0D], reserved = le16(&b[0x0E]), fats = b[0x10];
        bool sane = (sector == 512 || sector == 1024 || sector == 2048 || sector == 4096) && spc &&
                    (spc & (spc - 1)) == 0 && reserved && fats;
        if (sane && memcmp(&b[0x52], "FAT32   ", 8) == 0) {
            f.type = "vfat";
            f.name = "FAT32";
            f.uuid = hex(&b[0x43], 4);
            uint64_t data = (reserved + uint64_t(fats) * le32(&b[0x24])) * sector;
            uint64_t root = le32(&b[0x2C]);
            if (root >= 2) f.label = fatRootLabel(fd, data + (root - 2) * spc * sector, sector);
            if (f.label.empty()) f.label = oemLabel(&b[0x47], 11);
            return f;
        }
        if (sane && memcmp(&b[0x36], "FAT1", 4) == 0) {
            f.type = "vfat";
            f.name = b[0x3A] == '2' ? "FAT12" : "FAT16";
            f.uuid = hex(&b[0x27], 4);
            f.label = fatRootLabel(fd, (reserved + uint64_t(fats) * le16(&b[0x16])) * sector, sector);
            if (f.label.empty()) f.label = oemLabel(&b[0x2B], 11);
            return f;
        }
    }

    if (memcmp(&b[0], "XFSB", 4) == 0) {
        f.type = "xfs";
        f.name = "XFS";
        f.uuid = hex(&b[32], 16);
        f.label = trim({reinterpret_cast<const char*>(&b[108]), 12});
        return f;
    }
    if (memcmp(&b[1024], "H+", 2) == 0 || memcmp(&b[1024], "HX", 2) == 0) {
        f.type = "hfsplus";
        f.name = "HFS+ (Mac)";
        f.uuid = hex(&b[1024 + 104], 8);
        return f;
    }
    if (memcmp(&b[32], "NXSB", 4) == 0) {
        f.name = "APFS (Mac)";
        f.hint = "Das Mac-Format APFS wird nicht unterstützt.";
        return f;
    }
    if (memcmp(&b[0], "LUKS\xBA\xBE", 6) == 0) {
        f.name = "LUKS";
        f.hint = "Das Laufwerk ist verschlüsselt.";
        return f;
    }

    std::vector<uint8_t> t(1024);
    if (readAt(fd, 65536, t.data(), t.size()) && memcmp(&t[64], "_BHRfS_M", 8) == 0) {
        f.type = "btrfs";
        f.name = "Btrfs";
        f.uuid = hex(&t[32], 16);
        f.label = trim({reinterpret_cast<const char*>(&t[299]), 256});
        return f;
    }
    f.hint = "Kein bekanntes Dateisystem gefunden. Ist das Laufwerk formatiert?";
    return f;
}

}  // namespace qh
