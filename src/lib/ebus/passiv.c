/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "passiv.h"

enum phase {
    QUELLE, ZIEL, PB, SB, LAENGE, DATEN, PRUEFSUMME, QUITTUNG,
    ANTWORT_LAENGE, ANTWORT_DATEN, ANTWORT_CRC, ANTWORT_ACK, FERTIG, FEHLER
};

static int master(unsigned char adresse)
{
    /* Beide Halbbytes liegen in {0, 1, 3, 7, 15}. */
    return ((0x808bu >> (adresse & 15)) & 1) && ((0x808bu >> (adresse >> 4)) & 1);
}

static unsigned char crc_byte(unsigned char crc, unsigned char byte)
{
    for (unsigned int i = 0; i < 8; ++i)
        crc = (unsigned char)((crc << 1) ^ ((crc & 128) ? 0x9b : 0));
    return crc ^ byte;
}

static struct passiv_event *aktuell(struct passiv *p)
{
    return &p->ring[(p->kopf + p->anzahl) % (PASSIV_RING + 1)];
}

static void neu(struct passiv *p)
{
    struct passiv_event *e = aktuell(p);
    e->flags = e->n = 0;
    p->phase = QUELLE;
    p->zweiter_befehl = 0;
    p->crc = p->escape = p->falsch = p->wiederholt = 0;
}

void passiv_init(struct passiv *p)
{
    p->kopf = p->anzahl = p->stau = p->synchron = 0;
    neu(p);
}

static void quittung(struct passiv *p, struct passiv_event *e, unsigned char b)
{
    int antwort = p->phase == ANTWORT_ACK;

    if (b == 0xff) {
        e->flags |= PASSIV_NAK;
        if (p->wiederholt) {
            p->phase = FEHLER;
            return;
        }
        p->wiederholt = 1;
        if (!antwort)
            p->zweiter_befehl = e->n;
        p->phase = antwort ? ANTWORT_LAENGE : QUELLE;
    } else if (b != 0) {
        e->flags |= PASSIV_UNGUELTIG;
        p->phase = FEHLER;
    } else if (p->falsch) {
        p->phase = FEHLER;
    } else {
        p->phase = antwort || master(p->ziel) ? FERTIG : ANTWORT_LAENGE;
        p->wiederholt = 0;
    }
    p->crc = 0;
}

static void symbol(struct passiv *p, struct passiv_event *e, unsigned char b)
{
    switch (p->phase) {
    case QUELLE:
        if (!master(b) || (p->wiederholt && b != e->roh[0])) {
            e->flags |= PASSIV_UNGUELTIG;
            p->phase = FEHLER;
            return;
        }
        if (p->wiederholt)
            e->flags |= PASSIV_WIEDERHOLT;
        p->phase = ZIEL;
        break;
    case ZIEL:
        if (b == 0xaa || b == 0xa9 || (p->wiederholt && b != p->ziel)) {
            p->phase = FEHLER;
            e->flags |= PASSIV_UNGUELTIG;
            return;
        }
        p->ziel = b;
        p->phase = PB;
        break;
    case PB:
        p->phase = SB;
        break;
    case SB:
        p->phase = LAENGE;
        break;
    case LAENGE:
        p->rest = b;
        p->phase = b ? DATEN : PRUEFSUMME;
        break;
    case ANTWORT_LAENGE:
        if (p->wiederholt)
            e->flags |= PASSIV_WIEDERHOLT;
        p->rest = b;
        p->phase = b ? ANTWORT_DATEN : ANTWORT_CRC;
        break;
    case DATEN:
    case ANTWORT_DATEN:
        if (--p->rest == 0)
            p->phase = p->phase == DATEN ? PRUEFSUMME : ANTWORT_CRC;
        break;
    case PRUEFSUMME:
    case ANTWORT_CRC:
        p->falsch = b != p->crc;
        if (p->falsch)
            e->flags |= PASSIV_CRC;
        if (p->phase == ANTWORT_CRC)
            p->phase = ANTWORT_ACK;
        else if (p->ziel == 0xfe)
            p->phase = p->falsch ? FEHLER : FERTIG;
        else
            p->phase = QUITTUNG;
        break;
    case QUITTUNG:
    case ANTWORT_ACK:
        quittung(p, e, b);
        break;
    case FERTIG:
        e->flags |= PASSIV_UNGUELTIG;
        p->phase = FEHLER;
        break;
    case FEHLER:
        break;
    }
}

static void abschliessen(struct passiv *p, unsigned long long us, unsigned int flags)
{
    struct passiv_event *e = aktuell(p);
    e->ende = us;
    if (!e->n)
        e->von = e->bis = us;
    if (p->stau) {
        e->flags |= flags & (PASSIV_UART | PASSIV_VERLUST);
        return;
    }
    e->flags |= flags;
    if (p->escape)
        e->flags |= PASSIV_ESCAPE;
    if (p->anzahl == PASSIV_RING) {
        e->flags |= PASSIV_RINGVOLL | PASSIV_VERLUST | PASSIV_FRAGMENT;
        p->stau = 1;
        p->synchron = 0;
        return;
    }
    if (p->phase == FERTIG && !p->escape && p->synchron && flags == PASSIV_SYN)
        e->flags |= PASSIV_OK;
    else if (p->phase != FEHLER)
        e->flags |= PASSIV_FRAGMENT;
    ++p->anzahl;
    neu(p);
}

void passiv_rx(struct passiv *p, unsigned long long us, unsigned char b, int uart_fehler)
{
    struct passiv_event *e = aktuell(p);

    if (b == 0xaa && !uart_fehler) {
        if (e->n)
            abschliessen(p, us, PASSIV_SYN);
        p->synchron = 1;
        return;
    }
    if (!e->n)
        e->von = us;
    e->bis = us;
    if (b == 0xff)
        e->flags |= e->n ? PASSIV_FF_INNEN : PASSIV_FF;
    if (p->stau) {
        /* Ein Pop mitten in einer verworfenen Folge darf deren Rest
         * nicht als neuen, synchronen Rahmen erscheinen lassen. */
        e->ende = us;
        p->synchron = 0;
    } else {
        if (e->n < PASSIV_MAX)
            e->roh[e->n++] = b;
        else {
            e->flags |= PASSIV_VERLUST | PASSIV_ZU_LANG;
            p->synchron = 0;
        }
    }
    if (uart_fehler) {
        abschliessen(p, us, PASSIV_UART | PASSIV_VERLUST);
        p->synchron = 0;
        return;
    }
    if (!p->synchron) {
        e->flags |= PASSIV_VERLUST;
        return;
    }
    if (p->phase == FEHLER)
        return;

    /* Nach Befehls-NAK reicht Gleichheit von QQ und ZZ nicht aus.
     * Auch PB, SB, Länge und Daten vor der CRC müssen identisch sein. */
    if (p->zweiter_befehl && p->phase <= DATEN &&
        b != e->roh[e->n - 1 - p->zweiter_befehl]) {
        e->flags |= PASSIV_UNGUELTIG;
        p->phase = FEHLER;
        return;
    }
    /* Die maskierten Bytes der Prüfsumme selbst gehören nicht zur CRC. */
    if (p->phase <= DATEN || p->phase == ANTWORT_LAENGE || p->phase == ANTWORT_DATEN)
        p->crc = crc_byte(p->crc, b);
    if (p->escape) {
        p->escape = 0;
        if (b > 1) {
            e->flags |= PASSIV_ESCAPE;
            p->phase = FEHLER;
            return;
        }
        b += 0xa9;
    } else if (b == 0xa9) {
        p->escape = 1;
        return;
    }
    symbol(p, e, b);
}

void passiv_verlust(struct passiv *p, unsigned long long us)
{
    abschliessen(p, us, PASSIV_VERLUST);
    p->synchron = 0;
}

void passiv_ende(struct passiv *p, unsigned long long us)
{
    if (aktuell(p)->n)
        passiv_verlust(p, us);
    p->synchron = 0;
}

int passiv_pop(struct passiv *p, struct passiv_event *e)
{
    const struct passiv_event *quelle;
    if (p->anzahl) {
        quelle = &p->ring[p->kopf];
        p->kopf = (p->kopf + 1) % (PASSIV_RING + 1);
        --p->anzahl;
    } else if (p->stau) {
        quelle = aktuell(p);
        p->stau = 0;
    } else {
        return 0;
    }
    e->von = quelle->von;
    e->bis = quelle->bis;
    e->ende = quelle->ende;
    e->flags = quelle->flags;
    e->n = quelle->n;
    for (unsigned int i = 0; i < e->n; ++i)
        e->roh[i] = quelle->roh[i];
    if (quelle == aktuell(p))
        neu(p);
    return 1;
}
