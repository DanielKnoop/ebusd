/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TELEGRAMMMODUS_PASSIV_H
#define TELEGRAMMMODUS_PASSIV_H

/* Zwei Versuche je Teil mit je 32 Datenbytes passen auch voll maskiert.
 * Längere Rohfolgen bleiben bis zur Grenze erhalten. */
#define PASSIV_MAX 320
#define PASSIV_RING 4

enum passiv_flags {
    PASSIV_OK = 1u,
    PASSIV_FF = 2u,         /* FF am Anfang, auch bei nur einem Byte */
    PASSIV_FF_INNEN = 4u,   /* FF nach anderem QQ, bei Fehlern Guard beachten */
    PASSIV_SYN = 8u,        /* durch gültiges SYN beendet */
    PASSIV_FRAGMENT = 16u,
    PASSIV_CRC = 32u,       /* mindestens eine falsche CRC, auch vor Wiederholung */
    PASSIV_UART = 64u,
    PASSIV_VERLUST = 128u,  /* ungesicherter Anfang, Abbruch oder Überlauf */
    PASSIV_ESCAPE = 256u,
    PASSIV_UNGUELTIG = 512u,
    PASSIV_NAK = 1024u,
    PASSIV_ZU_LANG = 2048u,
    PASSIV_RINGVOLL = 4096u,
    PASSIV_WIEDERHOLT = 8192u
};

struct passiv_event {
    unsigned long long von, bis, ende; /* µs erstes/letztes Rohbyte, Abschluss */
    unsigned int flags, n;
    unsigned char roh[PASSIV_MAX];     /* ohne SYN, mit Escapes, CRC und ACK */
};

/* Ein zusätzlicher Platz für das laufende Fragment. Aufrufer serialisiert
 * Zugriffe. Der Empfänger schließt ohne Kopie ab, der Leser kopiert beim Pop.
 * Bei Stau folgt eine Verlustmarke hinter den älteren Ereignissen.
 * Zeit monoton in µs. Bei Gerätewechsel erst passiv_ende und Ereignisse
 * abholen. Nach Verlust bis zum nächsten SYN keine gültige Dekodierung.
 *
 * Guard-Auswertung in Empfangsreihenfolge:
 * - VERLUST unterbricht die sichere Beobachtung auch bei leerem Rohblock.
 * - FF allein unterbricht sie und lässt den alten FF-Zeitpunkt bestehen.
 * - Führendes FF mit Folgebytes zum Zeitpunkt des ersten Bytes melden,
 *   auch bei Fehlern.
 * - Inneres FF nur bei fehlendem OK als verdeckten Absender werten.
 * Die 600-s-Sperre und ihre Veröffentlichung bleiben beim Guard. */
struct passiv {
    struct passiv_event ring[PASSIV_RING + 1];
    unsigned int kopf, anzahl, phase, rest, zweiter_befehl;
    unsigned char crc, ziel, escape, synchron, falsch, wiederholt, stau;
};

void passiv_init(struct passiv *p);
void passiv_rx(struct passiv *p, unsigned long long us, unsigned char byte,
               int uart_fehler);
void passiv_verlust(struct passiv *p, unsigned long long us);
void passiv_ende(struct passiv *p, unsigned long long us);
int passiv_pop(struct passiv *p, struct passiv_event *e);

#endif
