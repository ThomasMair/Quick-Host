// Kleine Helfer ohne externe Bibliotheken: SHA-256, Kodierungen, Zeit.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qh {

using Digest = std::array<uint8_t, 32>;

Digest sha256(std::string_view data);
Digest hmacSha256(std::string_view key, std::string_view data);
Digest pbkdf2(std::string_view password, std::string_view salt, int rounds);
bool equalConstantTime(std::string_view a, std::string_view b);

std::string hex(const uint8_t* data, size_t len);
std::string randomHex(size_t bytes);

// Liefert `s` als JSON-String mit Anfuehrungszeichen.
std::string jsonString(std::string_view s);
bool validUtf8(std::string_view s);
std::string utf16leToUtf8(const uint8_t* data, size_t units);
// Laenge in UTF-16-Einheiten; so zaehlen FAT, exFAT und NTFS.
size_t utf16Length(std::string_view s);

// `plusIsSpace` gilt fuer Formulardaten und Query-Strings.
std::string urlDecode(std::string_view s, bool plusIsSpace);
std::string urlEncode(std::string_view s);

std::string lower(std::string_view s);
std::string trim(std::string_view s);
std::vector<std::string> split(std::string_view s, char sep);
bool parseU64(std::string_view s, uint64_t& out);

// Monotone Uhr in Millisekunden; springt nicht, wenn der Pi die Uhrzeit stellt.
int64_t nowMs();

// CRC-32 wie in ZIP-Dateien.
uint32_t crc32(uint32_t crc, const uint8_t* data, size_t len);

}  // namespace qh
