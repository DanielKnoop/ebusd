/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LIB_EBUS_LESEFILTER_H_
#define LIB_EBUS_LESEFILTER_H_

namespace ebusd {

// Die WTC beantwortet Lesungen ihres Speichers selten mit dem Inhalt eines
// anderen Puffers, etwa der Statusmeldung 500a oder dem vorigen Block. Die CRC
// stimmt dabei, die Antwort nennt weder Bank noch Adresse. Betrifft hier nur
// 31 f6 5000 mit d3b217 und e7b223 (Fachmann-Parameter, WTC 15-A SW0306).
// Am Muster erkannt, ein durchgehend plausibler falscher Block bleibt möglich.
template<class Anfrage, class Antwort>
static bool wtcVerwerfen(const Anfrage& m, const Antwort& a) {
  if (m.size() != 8 || m[0] != 0x31 || m[1] != 0xf6 || m[2] != 0x50
      || m[3] != 0x00 || m[4] != 3 || m[6] != 0xb2) {
    return false;
  }
  const bool erster = m[5] == 0xd3 && m[7] == 0x17;
  const bool zweiter = m[5] == 0xe7 && m[7] == 0x23;
  if (!erster && !zweiter) {
    return false;
  }
  // Gültige Blöcke haben 13 Byte und beginnen mit 0.
  if (a.size() != 14 || a[0] != 13 || a[1] != 0) {
    return true;
  }
  // Anfang der Statusmeldung.
  if (a[2] == 10 && a[3] == 13 && a[4] == 1) {
    return true;
  }
  // Rest der Statusmeldung, ff 82 00 an zwei beobachteten Stellen.
  if (erster) {
    return (a[9] == 0xff && a[10] == 0x82 && a[11] == 0)
        || (a[10] == 0xff && a[11] == 0x82 && a[12] == 0);
  }
  // P53 (Warmwasserabsenkung) geht von 5 bis 20.
  return a[10] < 5 || a[10] > 20;
}

}  // namespace ebusd

#endif  // LIB_EBUS_LESEFILTER_H_
