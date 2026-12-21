// QR code minimal pour l'appairage des caméras : version 4 (33 x 33 modules), correction M, mode octet, 62 octets au plus.
// Contenu typique : « ZU:192.168.0.189:7401:7403:482917 ».
#pragma once
#include <string>
#include <vector>

namespace zu {

struct QrCode {
    int size = 0;
    std::vector<bool> modules;   // ligne par ligne, true = module noir
    bool at(int x, int y) const { return modules[size_t(y) * size_t(size) + size_t(x)]; }
};

// Vide si le texte dépasse 62 octets.
QrCode qrEncode(const std::string& text);

}  // namespace zu
