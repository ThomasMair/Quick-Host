// Erkennt das Dateisystem eines Blockgeraets anhand seiner ersten Bytes.
#pragma once
#include <string>

namespace qh {

struct FsInfo {
    std::string type;    // "exfat", "ntfs", "vfat", "ext4", "btrfs", "xfs", "hfsplus" oder ""
    std::string name;    // Anzeigename, z. B. "FAT32"
    std::string label;   // Name des Datentraegers, UTF-8
    std::string uuid;    // Kennung, damit ein Laufwerk nach dem Umstecken wiedererkannt wird
    std::string hint;    // Grund, falls das Format nicht unterstuetzt wird
};

FsInfo probeFs(int fd);

}  // namespace qh
