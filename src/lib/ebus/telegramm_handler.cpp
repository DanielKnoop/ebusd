// SPDX-License-Identifier: GPL-3.0-or-later
// Vollständige Transaktionen über den Telegrammmodus des ttyebus-GPIO-Treibers.
// Kein Byte-Sendepfad und keine eigene SYN-Uhr. Lese- und Scanbefehle sowie
// die Einstellungen aus tg_schreiben.
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#include "lib/ebus/protocol.h"
#include "lib/utils/log.h"
#include "paket.h"
#include "freigabe.h"
#include "lesefilter.h"
#include "telegramm.h"
extern "C" {
#include "passiv.h"
}
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace ebusd {

static_assert(sizeof(tg_paket) == TG_PAKET_SIZE, "Telegramm-ABI");
// Länge von "tgdev:"
static constexpr size_t PREFIX_LEN = 6;
using Empfangsblock = tg_paket[TG_RX_BLOCK];

static uint64_t zeitUs() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<uint64_t>(t.tv_sec)*1000000 + static_cast<uint64_t>(t.tv_nsec)/1000;
}

// Nur der Protokollthread bedient den Deskriptor. Byte-Operationen bleiben
// gesperrt. Die Device-Basisklasse liefert Name und Format für 'info'.
class TelegrammDevice final : public Device {
 public:
  TelegrammDevice(const char* name, bool readOnly)
    : name_(name), readOnly_(readOnly) {}
  ~TelegrammDevice() override { trennen(); }

  const char* getName() const override { return name_.c_str(); }
  void formatInfo(ostringstream* out, bool, bool prefix) override {
    if (prefix) *out << name_ << ", telegram";
  }
  bool isValid() override { return fd_ >= 0; }
  result_t send(symbol_t) override { return RESULT_ERR_DEVICE; }
  result_t recv(unsigned int, symbol_t*, ArbitrationState*) override { return RESULT_ERR_DEVICE; }
  result_t startArbitration(symbol_t) override { return RESULT_ERR_DEVICE; }
  bool isArbitrating() const override { return false; }
  bool cancelRunningArbitration(ArbitrationState*) override { return false; }

  result_t open() override {
    trennen();
    // Auch beim Wiederöffnen bleibt der Deskriptor im Lesebetrieb schreibgeschützt.
    fd_ = ::open(name_.c_str() + PREFIX_LEN, (readOnly_ ? O_RDONLY : O_RDWR)
                 | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW);
    if (fd_ >= 0 && ioctl(fd_, TG_MODUS) == 0) return RESULT_OK;
    trennen();
    return RESULT_ERR_DEVICE;
  }

  void trennen() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  int senden(const tg_paket& auftrag) const {
    if (readOnly_) return -2;
    // Ein Teiltransfer ist ein Verbindungsfehler. Keine Restbytes senden.
    ssize_t n = ::write(fd_, &auftrag, sizeof auftrag);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n < 0 && errno == EACCES) return -2;
    return n == static_cast<ssize_t>(sizeof auftrag) ? 1 : -1;
  }

  int empfangen(Empfangsblock& block) const {
    pollfd fd{fd_, POLLIN, 0};
    int ret = poll(&fd, 1, 10);
    if (ret < 0 && errno == EINTR) return 0;
    if (ret <= 0) return ret;
    if (!(fd.revents & POLLIN)) return -1;
    ssize_t n = ::read(fd_, block, sizeof block);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n <= 0 || static_cast<size_t>(n) > sizeof block || n % TG_PAKET_SIZE) return -1;
    return static_cast<int>(n / TG_PAKET_SIZE);
  }

 private:
  const string name_;
  const bool readOnly_;
  int fd_ = -1;
};

// passiv.c prüft Struktur, Escapes, beide CRC und Quittungen.
// Nur den letzten erfolgreichen Versuch in dekodierte Symbolfolgen übernehmen.
static bool zerlegen(const passiv_event& e, MasterSymbolString* master, SlaveSymbolString* slave) {
  size_t pos = 0;
  auto lesen = [&]() -> int {
    if (pos >= e.n) return -1;
    unsigned b = e.roh[pos++];
    if (b == ESC) {
      if (pos >= e.n || e.roh[pos] > 1) return -1;
      b += e.roh[pos++];
    }
    return static_cast<int>(b);
  };
  auto block = [&](SymbolString* ziel, size_t kopf) -> bool {
    ziel->clear();
    size_t n = kopf;
    for (size_t i = 0; i < n; ++i) {
      int b = lesen();
      if (b < 0) return false;
      ziel->push_back(static_cast<symbol_t>(b));
      if (i + 1 == kopf) n += static_cast<unsigned>(b);
    }
    return lesen() >= 0;  // Draht-CRC
  };
  for (int i = 0; i < 2; ++i) {
    if (!block(master, 5)) return false;
    if ((*master)[1] == BROADCAST) return pos == e.n;
    int ack = lesen();
    if (ack == 0xff && !i) continue;
    if (ack != 0) return false;
    if (isMaster((*master)[1])) return pos == e.n;
    for (int j = 0; j < 2; ++j) {
      if (!block(slave, 1)) return false;
      ack = lesen();
      if (ack == 0xff && !j) continue;
      return ack == 0 && pos == e.n;
    }
  }
  return false;
}

class TelegrammProtocolHandler final : public ProtocolHandler {
 public:
  TelegrammProtocolHandler(ebus_protocol_config_t config, ProtocolListener* listener)
    : ProtocolHandler(config, new TelegrammDevice(config.device, config.readOnly), listener),
      port_(*static_cast<TelegrammDevice*>(m_device)) {
    passiv_init(&decoder_);
  }

  ~TelegrammProtocolHandler() override { join(); }
  bool hasSignal() const override { return signal_.load(); }
  void reconnect() override { neu_.store(true); }

  // Nicht zwischen dem Einreihen und dem Warten abbrechen: synchrone
  // BusRequests liegen auf dem Stack des wartenden Threads.
  result_t addRequest(BusRequest* r, bool wait) override {
    {
      std::lock_guard<std::mutex> lock(einlass_);
      if (m_config.readOnly) return RESULT_ERR_DEVICE;
      if (!hasSignal()) return RESULT_ERR_NO_SIGNAL;
      m_nextRequests.push(r);
    }
    if (!wait || m_finishedRequests.remove(r, true)) return RESULT_OK;
    return RESULT_ERR_DEVICE;
  }

  void injectMessage(const MasterSymbolString& master, const SlaveSymbolString& slave) override {
    if (master.isComplete() && !wtcVerwerfen(master, slave))
      melden(md_recv, master, slave);
  }

  void run() override {
    uint64_t versuch = 0;
    Empfangsblock block;
    while (isRunning()) {
      uint64_t jetzt = zeitUs();
      if (neu_.exchange(false)) {
        trennen();
        versuch = 0;
      }
      if (!port_.isValid()) {
        if (jetzt < versuch) {
          Wait(0, 20);
          continue;
        }
        versuch = jetzt + 500000;
        if (port_.open() != RESULT_OK) continue;
      }
      if (!aktiv_ && hasSignal() && !m_config.readOnly) starten();
      if (offen_.id) uebergeben();
      if (!port_.isValid()) continue;
      int n = port_.empfangen(block);
      if (n < 0 || (n > 0 && !verarbeiten(block, n))) {
        trennen();
        continue;
      }
      jetzt = zeitUs();
      if (aktiv_ && jetzt >= frist_ + 500000) {
        logError(lf_bus, "tg: completion timeout");
        trennen();
      } else if (!aktiv_ && hasSignal() && jetzt > letztesRx_ + 1000000) {
        trennen();
      }
    }
    trennen();
  }

 private:
  TelegrammDevice& port_;
  std::atomic<bool> signal_{false}, neu_{false};
  std::mutex einlass_;
  struct passiv decoder_{};
  bool eigeneFahrt_ = false, luecke_ = false;
  BusRequest* aktiv_ = nullptr;
  // Nach einer Empfangslücke genau ein zweiter Versuch, vor der Warteschlange.
  BusRequest* nochmal_ = nullptr;
  bool zweiter_ = false;
  tg_paket offen_{};
  Freigabe freigabe_;
  bool schreibt_ = false;
  unsigned eigene_ = 0;  // empfangene Zeichen der eigenen Fahrt
  uint64_t nummer_ = 0, frist_ = 0, letztesRx_ = 0, pollAb_ = 0;

  void status(ProtocolState zustand, result_t fehler = RESULT_OK) {
    if (zustand != m_listenerState || fehler != RESULT_OK) {
      m_listenerState = zustand;
      m_listener->notifyProtocolStatus(zustand, fehler);
    }
  }

  void melden(MessageDirection richtung, const MasterSymbolString& m, const SlaveSymbolString& s) {
    if (m[0] == m[1] || !isMaster(m[0]) || !isValidAddress(m[1])) return;
    if (richtung == md_recv) addSeenAddress(m[0]);
    addSeenAddress(m[1]);
    m_listener->notifyProtocolMessage(richtung, m, s);
  }

  void luecke() {
    passiv_init(&decoder_);
    eigeneFahrt_ = false;
    luecke_ = true;
    if (m_dumpFile) m_dumpFile->markGap();
  }

  void trennen() {
    {
      std::lock_guard<std::mutex> lock(einlass_);
      signal_ = false;
    }
    port_.trennen();
    letztesRx_ = 0;
    luecke();
    status(ps_noSignal, RESULT_ERR_DEVICE);
    if (aktiv_) fertig(RESULT_ERR_DEVICE, SlaveSymbolString());
    if (nochmal_) {
      BusRequest* r = nochmal_;
      nochmal_ = nullptr;
      abschliessen(r, RESULT_ERR_DEVICE, SlaveSymbolString());
    }
    while (BusRequest* r = m_nextRequests.pop())
      abschliessen(r, RESULT_ERR_DEVICE, SlaveSymbolString());
  }

  void abschliessen(BusRequest* r, result_t rc, const SlaveSymbolString& antwort) {
    bool weiter = r->notify(rc, antwort);
    if (weiter && hasSignal()) {
      r->resetBusLostRetries();
      m_nextRequests.push(r);
    } else if (r->deleteOnFinish()) {
      delete r;
    } else {
      m_finishedRequests.push(r);
    }
  }

  void fertig(result_t rc, const SlaveSymbolString& antwort) {
    BusRequest* r = aktiv_;
    aktiv_ = nullptr;
    offen_.id = 0;
    schreibt_ = false;
    if (rc == RESULT_OK) melden(md_send, r->getMaster(), antwort);
    abschliessen(r, rc, antwort);
    status(hasSignal() ? ps_idle : ps_noSignal, rc);
  }

  void zurueckstellen() {
    nochmal_ = aktiv_;
    aktiv_ = nullptr;
    offen_.id = 0;
  }

  void starten() {
    uint64_t jetzt = zeitUs();
    if (!nochmal_ && !m_nextRequests.peek() && jetzt >= pollAb_) {
      pollAb_ = jetzt + 100000;
      m_listener->notifyProtocolStatus(ps_empty, RESULT_OK);
    }
    zweiter_ = nochmal_ != nullptr;
    aktiv_ = zweiter_ ? nochmal_ : m_nextRequests.pop();
    nochmal_ = nullptr;
    if (!aktiv_) return;
    const auto& m = aktiv_->getMaster();
    if (m.size() < 5 || m.size() > TG_MAX_BEFEHL || m[4]+5u != m.size()
        || !isMaster(m[0]) || !isValidAddress(m[1])) {
      fertig(RESULT_ERR_SEND, SlaveSymbolString());
      return;
    }
    const unsigned int master = getMasterCount();
    if (m_config.lockCount > 25 || master > 25) {
      fertig(RESULT_ERR_SEND, SlaveSymbolString());
      return;
    }
    offen_ = tg_paket{};
    auto& a = offen_;
    a.version = TG_VERSION;
    a.art = TG_AUFTRAG;
    a.flags = m_config.lockCount | (master << 8);
    a.id = ++nummer_;
    a.frist_us = frist_ = jetzt + 1500000;
    a.n = static_cast<uint32_t>(m.size());
    for (size_t i = 0; i < m.size(); ++i)
      a.daten[i] = m[i];
    luecke_ = false;
    // Der Treiber lehnt alles außerhalb der Liste in paket.h ebenfalls ab.
    if (tg_geschuetzt(&a)) {
      fertig(RESULT_ERR_SEND, SlaveSymbolString());
      return;
    }
    schreibt_ = tg_schreiben(&a);
    eigene_ = 0;
    if (schreibt_ && m[0] == 0xff) {
      // Auch nach verlorener Arbitrierung erneut prüfen.
      if (const char* grund = freigabe_.sperre()) {
        logError(lf_bus, "tg: write refused, %s", grund);
        fertig(RESULT_ERR_SEND, SlaveSymbolString());
        return;
      }
    }
    status(ps_send);
  }

  void uebergeben() {
    // Bei Rückstau zuerst RX abholen und denselben vollständigen Datensatz
    // im nächsten Schleifendurchlauf erneut anbieten. Kein Fristaufschub.
    if (zeitUs() >= offen_.frist_us) {
      fertig(RESULT_ERR_SEND, SlaveSymbolString());
      return;
    }
    int rc = port_.senden(offen_);
    if (rc > 0) offen_.id = 0;
    if (rc == -2) fertig(RESULT_ERR_SEND, SlaveSymbolString());
    else if (rc < 0) trennen();
  }

  bool verarbeiten(const Empfangsblock& block, int n) {
    // Vor der ersten Meldung den gesamten Block prüfen. Kein Auftrag und
    // kein Retry darf eine bereits abgenommene RX-Folge unterbrechen.
    uint64_t vorher = letztesRx_;
    const uint64_t jetzt = zeitUs();
    for (int i = 0; i < n; ++i) {
      const auto& e = block[i];
      if (e.version != TG_VERSION || e.n > sizeof e.daten) return false;
      if (e.art != TG_RX) {
        if (n != 1) return false;
        if (e.art == TG_LUECKE && (e.id || e.n || e.flags)) return false;
        return eingang(e);
      }
      if (e.n != 1 || (e.flags & ~(TG_EIGEN | TG_RX_FEHLER | TG_SYN_GESPERRT)) ||
          ((e.flags & TG_SYN_GESPERRT) && e.daten[0] != SYN) ||
          !e.zeit_us || e.zeit_us < vorher || e.zeit_us > jetzt) return false;
      if (e.flags & TG_EIGEN ? !aktiv_ || offen_.id || e.id != nummer_ : e.id != 0)
        return false;
      vorher = e.zeit_us;
    }
    for (int i = 0; i < n; ++i)
      if (!eingang(block[i])) return false;
    return true;
  }

  bool eingang(const tg_paket& e) {
    if (e.art == TG_LUECKE) {
      luecke();
      return true;
    }
    if (e.art == TG_ENDE) {
      if (!aktiv_ || offen_.id || e.id != nummer_) return false;
      return ergebnis(e);
    }
    if (e.art != TG_RX) return false;
    const bool eigen = (e.flags & TG_EIGEN) != 0;
    const bool fehler = (e.flags & TG_RX_FEHLER) != 0;
    if (fehler) {
      luecke();
      return true;
    }
    // Der Dump sieht jedes RX-Zeichen, insbesondere FF bei verlorener
    // Arbitrierung. Die Zuordnung zum Auftrag gilt nur für den Sendepfad.
    notifyDeviceData(e.daten, 1, true);
    // Die Signalüberwachung bezieht sich auf die tatsächliche Empfangszeit.
    // Nach einer Pause verlängert das Auslesen alter Daten kein Busleben.
    letztesRx_ = e.zeit_us;
    eigeneFahrt_ |= eigen;
    eigene_ += eigen;
    passiv_rx(&decoder_, e.zeit_us, e.daten[0], 0);
    passiv_event roh;
    while (passiv_pop(&decoder_, &roh)) {
      if (roh.flags & PASSIV_VERLUST) {
        if (roh.flags & (PASSIV_RINGVOLL | PASSIV_ZU_LANG)) luecke();
        continue;
      }
      if (!eigeneFahrt_ && (roh.flags & PASSIV_OK)) {
        MasterSymbolString master;
        SlaveSymbolString slave;
        if (zerlegen(roh, &master, &slave) && !wtcVerwerfen(master, slave))
          melden(md_recv, master, slave);
      }
    }
    if (e.daten[0] == SYN) {
      eigeneFahrt_ = false;
      if (!signal_.exchange(true)) status(ps_idle);
    }
    return true;
  }

  bool ergebnis(const tg_paket& e) {
    if (e.fehler > TG_VERLUST || e.abschluss > TG_FEHLT ||
        e.flags & ~(TG_QUITTIERT | TG_GUELTIG)) return false;
    // Erst nach TG_ENDE. Monotone Zeit der letzten Prüfung vor dem
    // ersten QQ aus dem Treiber übernehmen, nie die Logzeit verwenden.
    logDebug(lf_bus, "tg timing id=%llu tx_us=%llu error=%u",
             static_cast<unsigned long long>(e.id),
             static_cast<unsigned long long>(e.tx_us), static_cast<unsigned>(e.fehler));
    const bool quittiert = (e.flags & TG_QUITTIERT) != 0;
    // Bei bereits gepuffertem Folgebyte unterdrückt tg_rx_puffer das
    // Abschluss-SYN noch vor der Ausgabe. TG_BUS ist hier keine verlorene
    // Arbitrierung. Auch sendAndWait darf diesen Auftrag nicht wiederholen.
    const bool unterdrueckt = e.abschluss == TG_OFFEN && e.fehler == TG_BUS && quittiert;
    if (unterdrueckt || e.abschluss == TG_FEHLT)
      logError(lf_bus, "tg: final SYN %s, request %llu",
               (unterdrueckt || !e.syn_us) ? "suppressed" : "missing echo",
               static_cast<unsigned long long>(nummer_));
    SlaveSymbolString antwort;
    // Beispielsweise bei gescheiterter UART-Ausgabe kann auch das
    // Ergebnis allein einen Verlust enthalten, ohne eigenes RX-Ereignis.
    if (!luecke_ && (e.fehler == TG_VERLUST || e.fehler == TG_UART)) luecke();
    const auto& m = aktiv_->getMaster();
    // Ein verlorenes erstes Zeichen hat noch keinen Schreibbefehl begonnen.
    // Danach nie wiederholen, der Aufrufer liest den Wert zurück.
    const bool begonnen = schreibt_ && e.tx_us && !(e.fehler == TG_BUS && eigene_ <= 1);
    if (begonnen && m[0] == 0xff) freigabe_.gesendet();
    // Zwei Nullbytes nach dem ACK sind eine CRC-gültige leere Antwort.
    // Alle freigegebenen Lesungen erwarten Daten, also wie eine Lücke werten.
    // Ein Schreibbefehl bekommt dagegen immer eine leere Antwort.
    const bool leer = !schreibt_ && e.flags & TG_GUELTIG && e.n == 1 && !e.daten[0];
    if (luecke_ || leer) {
      // Lesungen und nicht begonnene Schreibbefehle einmal wiederholen. Ein
      // Rundruf wird trotzdem nicht wiederholt, wenn er gesendet wurde.
      if (!zweiter_ && !begonnen && !(m[1] == BROADCAST && e.tx_us)) {
        logNotice(lf_bus, "tg: %s, repeat read to %2.2x once",
                  leer ? "empty response" : e.tx_us ? "receive gap after start"
                       : "receive gap before start", m[1]);
        zurueckstellen();
        status(ps_idle);
      } else {
        fertig(begonnen ? RESULT_ERR_SEND : RESULT_ERR_DEVICE, antwort);
      }
      return true;
    }
    bool bc = m[1] == BROADCAST, ms = !bc && !isMaster(m[1]);
    // Der Abschluss ist unabhängig vom bereits quittierten Nutzblock.
    // Ein fehlendes SYN-Echo darf keinen erneuten Auftrag auslösen.
    bool abgeschlossen = e.abschluss == TG_BESTAETIGT && e.fehler == TG_OK;
    if (!abgeschlossen && !unterdrueckt && !(quittiert && e.abschluss == TG_FEHLT)) {
      if (quittiert) return false;  // Widersprüchlicher Abschluss: kein Retry.
      // Nach dem ersten Sendestart kann auch ein Rundruf bereits gewirkt
      // haben. RESULT_ERR_SEND beendet die äußere Retry-Schleife.
      if (begonnen || (bc && e.tx_us)) {
        fertig(RESULT_ERR_SEND, antwort);
        return true;
      }
      result_t rc = RESULT_ERR_SEND;
      switch (e.fehler) {
        case TG_BUS: rc = RESULT_ERR_BUS_LOST; break;
        case TG_CRC: rc = RESULT_ERR_CRC; break;
        case TG_NAK: rc = RESULT_ERR_NAK; break;
        case TG_ACK: rc = RESULT_ERR_ACK; break;
        case TG_SYN: case TG_FRIST: case TG_TIMEOUT: rc = RESULT_ERR_TIMEOUT; break;
        default: break;
      }
      if (rc == RESULT_ERR_BUS_LOST && aktiv_->getBusLostRetries() < m_config.busLostRetries) {
        aktiv_->incrementBusLostRetries();
        if (zweiter_) {
          // Bleibt der zweite Versuch, sonst wäre ein dritter möglich.
          zurueckstellen();
        } else {
          m_nextRequests.push(aktiv_);
          aktiv_ = nullptr;
        }
        status(ps_idle, rc);
      } else {
        fertig(rc, antwort);
      }
      return true;
    }
    if ((!bc && !quittiert) || (bc && !abgeschlossen))
      return false;
    if (ms) {
      if (!(e.flags & TG_GUELTIG) || e.n < 1 || e.n > TG_MAX_DATEN+1 ||
          e.n != 1u + e.daten[0]) return false;
      for (uint32_t i = 0; i < e.n; ++i) antwort.push_back(e.daten[i]);
      if (wtcVerwerfen(m, antwort)) {
        fertig(RESULT_ERR_RESPONSE_CONTENT, SlaveSymbolString());
        return true;
      }
    } else if (e.n || (e.flags & TG_GUELTIG)) {
      return false;
    }
    fertig(RESULT_OK, antwort);
    return true;
  }
};

ProtocolHandler* createTelegramm(ebus_protocol_config_t config, ProtocolListener* listener) {
  const char* path = config.device + PREFIX_LEN;
  if (*path != '/' || !path[1] || config.answer || config.generateSyn || config.initialSend)
    return nullptr;
  return new TelegrammProtocolHandler(config, listener);
}

}  // namespace ebusd
