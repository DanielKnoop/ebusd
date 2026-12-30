// SPDX-License-Identifier: GPL-3.0-or-later
// Schreibfreigabe der Wache am Pi, frisch vor jedem Sendestart mit ff.
// Gleiche Bedingungen wie bei HA: 300 s beobachtet, kein fremdes ff.
// Die Datei schreibt eine eigene Buswache, die nicht zu ebusd gehört. Ohne
// sie bleibt jeder Schreibbefehl mit ff gesperrt.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace ebusd {

class Freigabe {
  static constexpr int64_t S = 1000000000LL;
  int64_t eigen_[16] = {};
  unsigned pos_ = 0;

  static int64_t uhr() {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    return static_cast<int64_t>(t.tv_sec)*S + t.tv_nsec;
  }

 public:
  // Eigene Aufträge erscheinen in der Wache als ff-Telegramm.
  void gesendet() { eigen_[pos_++ % 16] = uhr(); }

  // nullptr bei Freigabe, sonst der Grund für das Protokoll.
  const char* sperre(const char* pfad = "/run/wcmguard/state") const {
    char text[160];
    FILE* f = std::fopen(pfad, "re");
    if (!f) return "no guard state";
    const size_t n = std::fread(text, 1, sizeof text - 1, f);
    std::fclose(f);
    text[n] = 0;
    // [Stand, beobachtet seit, neuestes Telegramm, letztes ff], null als 0.
    int64_t w[4] = {};
    const char* p = text;
    for (int i = 0; i < 4; ++i) {
      while (*p == ' ') ++p;
      if (*p++ != (i ? ',' : '[')) return "bad guard state";
      while (*p == ' ') ++p;
      if (*p == 'n' && p[1] == 'u' && p[2] == 'l' && p[3] == 'l') {
        p += 4;
        continue;
      }
      char* ende;
      if (*p < '0' || *p > '9') return "bad guard state";
      w[i] = std::strtoll(p, &ende, 10);
      p = ende;
    }
    if (*p != ']') return "bad guard state";
    const int64_t jetzt = uhr();
    if (jetzt - w[0] > 2*S || w[0] - jetzt > 2*S) return "guard state too old";
    if (!w[1] || w[0] - w[1] < 300*S) return "observation too short";
    if (!w[2] || w[0] - w[2] > 120*S) return "no recent telegram";
    if (w[3] && w[0] - w[3] <= 300*S) {
      for (int64_t e : eigen_)
        if (e && llabs(w[3] - e) <= 5*S) return nullptr;
      return "service tool seen";
    }
    return nullptr;
  }
};

}  // namespace ebusd
