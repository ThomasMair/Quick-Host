// Packt Ordner waehrend des Herunterladens, ohne Zwischendatei und ohne Kompression.
#pragma once
#include <string>
#include <vector>

#include "drives.h"
#include "http.h"

namespace qh {

// Schreibt die Eintraege `names` aus `dir` als ZIP in die begonnene Antwort.
bool streamZip(Response& res, const Drive& drive, int dir, const std::vector<std::string>& names);

}  // namespace qh
