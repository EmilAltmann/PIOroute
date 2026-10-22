# PIO-Wuerfel: Aufbau, Protokoll, Werkzeuge

Stand: 2026-10-15. Dieses Dokument haelt fest, wie der Aufbau
aussieht, wie die Knoten miteinander sprechen, welche Annahmen dabei
getroffen wurden und wo die Grenzen liegen. Es ist zum Erweitern
gedacht -- neue Befunde bitte in den passenden Abschnitt, offene
Fragen nach [Abschnitt 11](#11-offene-punkte).

Einstieg und Schnellstart: [README.md](README.md).

---

## Inhalt

1. [Ueberblick](#1-ueberblick)
2. [Hardware-Aufbau](#2-hardware-aufbau)
3. [Link-Protokoll](#3-link-protokoll)
4. [Knotenaufbau in PIO](#4-knotenaufbau-in-pio)
5. [Pakete und Routing](#5-pakete-und-routing)
6. [Gemeinsame Zeitbasis und Slots](#6-gemeinsame-zeitbasis-und-slots)
7. [Tests](#7-tests)
8. [Werkzeuge](#8-werkzeuge)
9. [Annahmen und Einschraenkungen](#9-annahmen-und-einschraenkungen)
10. [Ergebnisse und Befunde](#10-ergebnisse-und-befunde)
11. [Offene Punkte](#11-offene-punkte)
12. [Planung: naechste Benchmarks](#12-planung-naechste-benchmarks)

---

## 1. Ueberblick

Sechzehn Raspberry Pi Pico (RP2040) bilden einen **gerichteten
4D-Hyperwuerfel**. Jeder Knoten hat eine 4-Bit-Adresse; eine Kante
fuehrt immer von einer Adresse zu einer, in der **genau ein weiteres
Bit gesetzt** ist. Der Graph ist dadurch zyklenfrei:

| Rolle   | Adresse      | Eingaenge | Ausgaenge | Firmware            |
|---------|--------------|----------:|----------:|---------------------|
| Quelle  | `0000`       |         0 |         4 | `source/`           |
| Transit | 14 Knoten    |       1-3 |       3-1 | `transit/` (1 Code) |
| Senke   | `1111`       |         4 |         0 | `sink/`             |

32 gerichtete Kanten insgesamt, 24 verschiedene Wege von der Quelle
zur Senke. Ein Knoten mit k gesetzten Bits hat k Eingaenge und 4-k
Ausgaenge.

Die gesamte Datenuebertragung laeuft in den **PIO-Bloecken**, die CPU
erzeugt und verbraucht nur Pakete. Es gibt **keinen Steuerkanal**
zwischen den Boards ausser einer gemeinsamen RUN-Leitung.

### Verzeichnisstruktur

```
common/        gemeinsame Header und PIO-Programme
  packet.h       Paketgeometrie, Token, Pinbelegung, Hilfsfunktionen
  link_config.h  PIO-Taktteiler (LINK_CLKDIV)
  link_tx.pio    Link-Sender (Quelle)
  link_rx.pio    Link-Empfaenger (Senke)
  slot.h         gemeinsamer Zeitplan: Uhr, Slots, Sendefenster
  bericht.h      Uebergabe der Slotberichte an Kern 1, Konsole
  bench.h        Einzelpfad-Benchmark: Pfade
  workload.h     Lastbetrieb: Laststufen, Routentabellen, Nutzlast
  nodetest.h     Knotentest: Konfigurationen, Zubringer-/Abflusswege
source/        Firmware Quelle 0000
  main.c           Start
  quelle.c/.h      Hardware: vier Sende-SMs, RUN-Leitung
  modus_*.c        je Testmodus eine Datei
transit/       Firmware Transitknoten (ein Code, Adresse per Define)
  main.c           Start
  knoten.c/.h      Hardware: Router, Eingangsstufen, Einspeiser
  modus_*.c        je Testmodus eine Datei
  input_stage.pio  Eingangsstufe (PIO0)
  injector.pio     Einspeiser / Token-Weiterreicher (PIO0)
  cube_router.pio  Router (PIO1)
sink/          Firmware Senke 1111
  main.c, senke.c/.h, modus_*.c   wie oben
tools/         Flashen, Mitschneiden, Auswerten
messungen/     Rohprotokolle und Auswertungen je Lauf (lokal)
README.md      Einstieg und Schnellstart
DOKUMENTATION.md  dieses Dokument
```

### Konventionen im Code

**Sprache.** Kommentare, Docstrings und Bezeichner der Werkzeuge sind
deutsch, Umlaute als ae/oe/ue/ss. Ausgabeformate der Firmware
(`BENCH ...`, `WLNODE ...`) sind Schnittstellen zu den Werkzeugen und
werden nicht nebenbei geaendert.

**Python (`tools/*.py`): Docstrings nach PEP 257 im Google-Stil.**
Jedes Modul, jede Klasse und jede Funktion hat einen Docstring. Die
erste Zeile ist ein kurzer Satz; danach bei Bedarf Erlaeuterung und
die Abschnitte `Args:`, `Returns:`, `Yields:`, `Raises:` (die
Abschnittsnamen englisch, damit Werkzeuge wie pydoc oder Sphinx sie
erkennen; der Inhalt deutsch):

```python
def flashen(adressen, uf2=None, log=print):
    """Boards nacheinander flashen, die Quelle zuletzt.

    Args:
        adressen: Liste von Adressen.
        uf2: Ein Image fuer alle; None nimmt je Board das aus dem Build.
        log: Ausgabefunktion.

    Returns:
        Liste der Adressen, die fehlgeschlagen sind; leer bei Erfolg.
    """
```

**C (Firmware): Doxygen-Kommentare.** Jede Datei beginnt mit einem
Block mit `@file` und `@brief`. Jede Funktion, jedes funktionsartige
Makro und jeder `typedef` hat einen Kommentar `/** ... */` mit
`@brief`, bei Bedarf `@param` und `@return`. Felder von Structs werden
mit `/**< ... */` beschrieben. Oeffentliche Funktionen werden am
Prototyp im Header dokumentiert, `static`-Funktionen an ihrer
Definition. Laengere Begruendungen ("warum so und nicht anders")
gehoeren weiterhin in normale Kommentare an die Stelle im Code, um die
es geht.

```c
/**
 * @brief Hat ein Link Platz fuer ein Paket?
 *
 * @param dim Dimension des Links = SM-Nummer.
 * @return true, wenn hoechstens zwei der vier Plaetze belegt sind.
 */
static inline bool quelle_link_frei(uint dim);
```

**Pruefen:** `python3 tools/doku_pruefen.py` meldet jede Stelle, an der
etwas fehlt, und endet dann mit Rueckgabewert 1. Vor jedem Commit
ausfuehren.

---

## 2. Hardware-Aufbau

### Verkabelung eines Links

Jede gerichtete Kante belegt **vier Leitungen** plus gemeinsame
Masse. Kanonischer Pinblock je Dimension d (`packet.h`):

| Offset | Signal   | Richtung               | GPIO bei d=0..3   |
|-------:|----------|------------------------|-------------------|
|     +0 | `DATA`   | Sender -> Empfaenger   | 2, 6, 10, 14      |
|     +1 | `STROBE` | Sender -> Empfaenger   | 3, 7, 11, 15      |
|     +2 | `SELECT` | Sender -> Empfaenger   | 4, 8, 12, 16      |
|     +3 | `READY`  | Empfaenger -> Sender   | 5, 9, 13, 17      |

**Empfangsseite** (Transit-Eingang, Senke): immer der kanonische Block
der Dimension.

**Sendeseite der Quelle**: ebenfalls der kanonische Block, Quelle und
Nachbar sind also GPIO-gleich verbunden (z.B. Quell-Link D3: GP14-17
<-> GP14-17 am Knoten `1000`).

**Sendeseite eines Transitknotens**: Die Ausgaenge teilen sich DATA
und STROBE, nur SELECT ist je Ausgang eigen, READY bleibt auf dem
kanonischen Pin:

```
A.GP28 (OUT_DATA)      -> B.LINK_DATA(d)
A.GP27 (OUT_STROBE)    -> B.LINK_STROBE(d)
A.GP18+i (SELECT_i)    -> B.LINK_SELECT(d)   i = Index von d unter As Ausgaengen
B.LINK_READY(d)        -> A.LINK_READY(d)    beidseitig dieselbe Pinnummer
```

### Weitere Pins am Transitknoten

| GPIO  | Verwendung                                         |
|-------|----------------------------------------------------|
| 0, 1  | UART0 fuer Debug-Ausgabe (1 MBaud, optional)       |
| 18-20 | SELECT je Ausgang (SET-Gruppe des Routers)         |
| 21    | `INT_DATA` -- interner Link, **nicht beschalten**  |
| 22    | `INT_STROBE` -- interner Link, **nicht beschalten**|
| 25    | Onboard-LED, Dummy-Side-Set des Einspeisers        |
| 26    | `INT_READY` -- interner Link, **nicht beschalten** |
| 27    | `OUT_STROBE` (gemeinsam)                           |
| 28    | `OUT_DATA` (gemeinsam)                             |

Der interne Link verbindet Eingangsstufen und Router **innerhalb des
Chips** ueber die GPIO-Eingangssynchronisierung. Die Pins tragen
dabei echte Pegel und duerfen deshalb nirgends angeschlossen sein.

### RUN-Leitung (Wuerfel-Reset)

- Quelle **GP22**, Open-Drain (Wert fest 0, geschaltet wird die
  Richtung), an den RUN-Pins aller 15 anderen Boards.
- Die Quelle haengt **nicht** selbst an der Leitung, sonst wuerde sie
  sich mit zuruecksetzen.
- Impuls 20 ms (`RESET_PULSE_MS`). Slot 0 beginnt `SLOT_EPOCH_MS`
  = 8 s nach dem Loslassen (Zeit fuer die USB-Neuanmeldung am PC).
- Ausgeloest durch ein `r` auf der USB-Konsole der Quelle
  (`tools/cube reset`, automatisch durch `tools/bench` und
  `tools/langzeit.py`).

Verdrahtung: Quelle GP22 (physischer Pin 29) an RUN (Pin 30) der 15
anderen Boards. Dazu verbindet eine gemeinsame Masse alle 16 Boards.

### Stromversorgung und USB

- Alle 16 Boards haengen per USB am Mess-PC (mehrere Hubs, einer mit
  externer Versorgung). USB dient zugleich der Versorgung, dem
  Flashen und dem Mitschnitt.
- Masse wurde zusaetzlich verteilt (zuletzt 2026-10-14 verbessert);
  Kontaktwiderstaende der Steckbruecken liegen ueberwiegend bei
  1-8 Ohm, Leitungslaenge etwa 10 cm.
- Identifikation laeuft ueber zwei Tabellen:
  - `tools/boards.map` -- Adresse -> Flash-Seriennummer (laufende
    Firmware).
  - `tools/ports.map` -- Adresse -> USB-Port (BOOTSEL-Modus, dort ist
    die Seriennummer **nicht** eindeutig).

  **Ein Board an einen anderen Port zu stecken, macht `ports.map`
  ungueltig.**

### Vollstaendige Kabelliste

Eine Zeile je Kante, vier Adern plus Masse. In Klammern stehen die
physischen Pins des Pico. Die Liste folgt aus denselben Regeln wie die
Firmware (`packet.h`, `transit/knoten.c`) und deckt sich mit dem
Aufbauplan, nach dem verkabelt wurde.

Zwei Stolperfallen beim Stecken:
- **READY** ist die einzige Ader, die rueckwaerts laeuft, und liegt an
  beiden Enden auf derselben GPIO-Nummer. Ein READY an DATA sieht auf
  dem Steckbrett voellig plausibel aus.
- **SELECT** ist die einzige asymmetrische Ader: am Sender GP18, GP19
  oder GP20 (Index des Ausgangs), am Empfaenger der SELECT-Pin seiner
  Eingangsdimension.

**Quelle -> Ebene 1 (vier Kanten, Quelle quittiert jedes Bit)**

| Kante | Dim. | DATA | STROBE | SELECT | READY (rueckwaerts) |
|-------|------|------|--------|--------|---------------------|
| `0000 -> 0001` | D0 | GP2 -> GP2 (4 -> 4) | GP3 -> GP3 (5 -> 5) | GP4 -> GP4 (6 -> 6) | GP5 <-> GP5 (7) |
| `0000 -> 0010` | D1 | GP6 -> GP6 (9 -> 9) | GP7 -> GP7 (10 -> 10) | GP8 -> GP8 (11 -> 11) | GP9 <-> GP9 (12) |
| `0000 -> 0100` | D2 | GP10 -> GP10 (14 -> 14) | GP11 -> GP11 (15 -> 15) | GP12 -> GP12 (16 -> 16) | GP13 <-> GP13 (17) |
| `0000 -> 1000` | D3 | GP14 -> GP14 (19 -> 19) | GP15 -> GP15 (20 -> 20) | GP16 -> GP16 (21 -> 21) | GP17 <-> GP17 (22) |

**Ebene 1 -> Ebene 2 (zwoelf Kanten, ab hier Router-Ausgaenge)**

| Kante | Dim. | DATA | STROBE | SELECT | READY (rueckwaerts) |
|-------|------|------|--------|--------|---------------------|
| `0001 -> 0011` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `0001 -> 0101` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `0001 -> 1001` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `0010 -> 0011` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0010 -> 0110` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `0010 -> 1010` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `0100 -> 0101` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0100 -> 0110` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |
| `0100 -> 1100` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP20 -> GP16 (26 -> 21) | GP17 <-> GP17 (22) |
| `1000 -> 1001` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1000 -> 1010` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |
| `1000 -> 1100` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP20 -> GP12 (26 -> 16) | GP13 <-> GP13 (17) |

**Ebene 2 -> Ebene 3 (zwoelf Kanten)**

| Kante | Dim. | DATA | STROBE | SELECT | READY (rueckwaerts) |
|-------|------|------|--------|--------|---------------------|
| `0011 -> 0111` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP18 -> GP12 (24 -> 16) | GP13 <-> GP13 (17) |
| `0011 -> 1011` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `0101 -> 0111` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `0101 -> 1101` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `0110 -> 0111` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `0110 -> 1110` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP19 -> GP16 (25 -> 21) | GP17 <-> GP17 (22) |
| `1001 -> 1011` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `1001 -> 1101` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `1010 -> 1011` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1010 -> 1110` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP19 -> GP12 (25 -> 16) | GP13 <-> GP13 (17) |
| `1100 -> 1101` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |
| `1100 -> 1110` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP19 -> GP8 (25 -> 11) | GP9 <-> GP9 (12) |

**Ebene 3 -> Senke (vier Kanten, je Knoten nur ein Ausgang)**

| Kante | Dim. | DATA | STROBE | SELECT | READY (rueckwaerts) |
|-------|------|------|--------|--------|---------------------|
| `0111 -> 1111` | D3 | GP28 -> GP14 (34 -> 19) | GP27 -> GP15 (32 -> 20) | GP18 -> GP16 (24 -> 21) | GP17 <-> GP17 (22) |
| `1011 -> 1111` | D2 | GP28 -> GP10 (34 -> 14) | GP27 -> GP11 (32 -> 15) | GP18 -> GP12 (24 -> 16) | GP13 <-> GP13 (17) |
| `1101 -> 1111` | D1 | GP28 -> GP6 (34 -> 9) | GP27 -> GP7 (32 -> 10) | GP18 -> GP8 (24 -> 11) | GP9 <-> GP9 (12) |
| `1110 -> 1111` | D0 | GP28 -> GP2 (34 -> 4) | GP27 -> GP3 (32 -> 5) | GP18 -> GP4 (24 -> 6) | GP5 <-> GP5 (7) |

---

## 3. Link-Protokoll

Alle Links benutzen dieselbe Leitungsbelegung (DATA, STROBE, SELECT,
READY). Es gibt jedoch **zwei Sendeformen**, je nachdem wer sendet.

### 3.1 Paketrahmen

- `SELECT` rahmt ein Paket: hoch fuer die ganze Dauer, danach wieder
  low. Es ist die einzige Leitung, die genau **einen** Empfaenger
  meint -- noetig, weil Transitknoten DATA/STROBE an alle Nachfolger
  gleichzeitig ausgeben.
- `READY` ist eine **Zusage**: "ich stehe in der Empfangsschleife und
  verliere kein Bit". Es geht erst hoch, wenn der Empfaenger SELECT
  gesehen und den Empfang beschlossen hat (bei Transitknoten: und den
  Arbitrierungs-Token haelt).
- Jedes Paket hat auf jedem Link **genau 32 Bit**, LSB zuerst (das
  Routing-Token MSB zuerst, siehe 5.1).

### 3.2 Quelle -> Transit: 4-Phasen-Handshake je Bit (`link_tx.pio`)

```
Sender                         Empfaenger
SELECT=1
warte READY=1      <---------  READY=1  (bereit fuer Bit)
DATA=bit, STROBE=1 --------->  warte STROBE=1
                               lese DATA, READY=0
warte READY=0      <---------
STROBE=0           --------->  warte STROBE=0
... 32x ...
SELECT=0
```

Vollstaendig verriegelt: Jede Seite wartet auf eine Flanke der
anderen, die Pulsbreite regelt sich selbst. Die Bitanzahl kommt je
Paket aus der FIFO (`Anzahl-1`, dann Datenwort).

### 3.3 Transit -> Nachfolger: Flusskontrolle je Paket (`cube_router.pio`)

```
Router                         Eingangsstufe des Nachfolgers
SELECT_i=1
warte READY_i=1    <---------  READY=1 (Token + SELECT gesehen)
je Bit: DATA=bit, STROBE=1 fuer 4 Takte, dann 0
... 32x, ohne Quittung je Bit ...
SELECT_i=0
```

Der Router wartet **einmal** je Paket auf READY und schiebt dann mit
festem 4-Takt-Strobe (`nop side 2 [3]`). Das Tempo gibt der interne
Link vor, ueber den das Bit vom eigenen Eingang hereinkommt. Der
Empfaenger quittiert zwar je Bit (READY faellt), der Router sieht
sich das aber nicht an.

Diese Form ist noetig, weil die gemeinsame Bitschleife fuer alle
Ausgaenge sonst nicht in 32 Instruktionen passt. Sie setzt voraus,
dass der Empfaenger jedes Bit innerhalb der Strobe-Breite abtastet
(siehe Annahmen, Abschnitt 9).

### 3.4 Interner Link (Eingangsstufe/Einspeiser -> Router)

3-Draht-Link (`INT_DATA`, `INT_STROBE`, `INT_READY`) mit Handshake je
Bit. Die arbitrierte Stufe schiebt 32 Paketbits plus 2 Fuellbits
(`RELAY_BITS` = 34). Der Router liest zuerst 2 Bit Token, danach 32
Bit Nutzdaten, die er weiterleitet oder lokal zustellt.

### 3.5 Takt

`LINK_CLKDIV 1.0` (`common/link_config.h`), alle PIO-SMs laufen also
im Systemtakt (8 ns je Zyklus bei 125 MHz). **Alle Boards muessen
denselben Wert haben**, sonst faellt der feste Strobe unter die
Abtastschwelle der Gegenseite.

---

## 4. Knotenaufbau in PIO

### Quelle (`0000`)

- PIO0, 4 SMs mit `link_tx`, eine je Dimension. Keine geteilte
  Ressource, keine Arbitrierung.
- Die CPU verbraucht das erste Routing-Token selbst (sie waehlt ja den
  Link) und schiebt das Wort um 2 Bit nach rechts.
- Kern 1 uebernimmt Ausgabe und Konsole (`r` = Wuerfel-Reset).

### Transitknoten

```
       Eingang D_a ─► Eingangsstufe ─┐
       Eingang D_b ─► Eingangsstufe ─┤   Token-Ring (PIO0, 4 SMs)
            CPU    ─► Einspeiser    ─┤──► interner Link ──► Router (PIO1)
  (frei)           ─► Einspeiser    ─┘                      │
                                              ┌─────────────┼───────────┐
                                           Ausgang i     Ausgang j    LOCAL
                                        (DATA/STROBE gemeinsam,       -> RX-FIFO
                                         SELECT_i eigen)              -> CPU
```

| Block | Inhalt                                       | Instruktionen |
|-------|----------------------------------------------|--------------:|
| PIO0  | k Eingangsstufen + (4-k) Einspeiser, Ring    | 24 + 7 = 31/32|
| PIO1  | Router                                       |         32/32 |

**Token-Ring:** Die vier SMs in PIO0 reichen ein einziges IRQ-Flag
reihum weiter (`wait 1 irq 0 rel` / `irq set 1 rel`). Nur wer den
Token haelt, darf den internen Link benutzen. Eine Stufe ohne Arbeit
(SELECT low bzw. FIFO leer) reicht ihn sofort weiter. Eine Stufe mit
Paket haelt ihn **fuer Empfang und Weitergabe** des ganzen Pakets.

**Einspeiser:** nimmt wie eine Eingangsstufe am Ring teil, holt sein
Paket aber aus der TX-FIFO der CPU (`mov x, status` statt
blockierendem `pull`). Den Relay-Teil teilt er sich mit der
Eingangsstufe, die Sprungadresse patcht die CPU zur Laufzeit. Freie
Ring-Plaetze bekommen ebenfalls dieses Programm; ungefuettert ist es
ein reiner Token-Weiterreicher. Eingespeist wird ueber die SM mit
Index `input_count`.

**Router:** liest 2 Bit Token, springt per `out pc, 2` in eine
4-Eintraege-Sprungtabelle und leitet weiter oder stellt lokal zu
(`push block`, Rueckstau bei voller FIFO). Sprungtabelle und die
READY-GPIO-Nummern in den `wait`-Instruktionen patcht die CPU vor
dem Laden aus der Knotenadresse -- **ein Image fuer alle 14
Transitknoten**. Ungueltige Tokens zeigen auf LOCAL, damit die
32 Bit trotzdem verbraucht werden und die Rahmung erhalten bleibt.

### Senke (`1111`)

PIO0, 4 SMs mit `link_rx`, je Eingang eine, jede mit eigener FIFO.
Keine Arbitrierung; die CPU liest reihum.

### Neuaufsetzen (`quelle_rearm`, `knoten_rearm`, `senke_rearm`)

Zu Beginn jedes Slots setzt jeder Knoten alle SMs neu auf: deaktivieren,
FIFOs leeren, Restart, Pins in Ruhelage, Einsprung setzen, **alle acht
PIO0-IRQ-Flags loeschen**, genau einen Token setzen, wieder starten.
Das ist gefahrlos, weil im Schutzfenster davor niemand sendet.

---

## 5. Pakete und Routing

### 5.1 Knotenrelatives Token

2 Bit je Hop reichen nicht fuer 4 Dimensionen **plus** LOCAL, aber fuer
die Ziele eines einzelnen Knotens: hoechstens 3 Ausgaenge + LOCAL.
Das Token indiziert deshalb die Zielliste **dieses** Knotens:
aufsteigend die Dimensionen mit Adressbit 0, danach LOCAL.

| Knoten | Ausgaenge  | Token 0 | 1  | 2     | 3     |
|--------|------------|---------|----|-------|-------|
| 0000   | D0-D3      | D0      | D1 | D2    | D3    |
| 0001   | D1,D2,D3   | D1      | D2 | D3    | LOCAL |
| 0011   | D2,D3      | D2      | D3 | LOCAL | (LOCAL) |
| 0111   | D3         | D3      | LOCAL | (LOCAL) | (LOCAL) |

Das Token laeuft **MSB zuerst** (`reverse_token()`), damit es beim
shift-left des Routers in den unteren Bits landet. Jeder Knoten
verbraucht 2 Bit und haengt hinten 2 Nullen an; die Nutzlast rueckt
je Hop um einen Slot nach vorn. Lokal zugestellte Pakete kommen
bitverkehrt bei der CPU an (`bench_reverse32`).

Die Senke hat keinen Router und verbraucht **kein** Token.

### 5.2 Paketformate

**Einzelpfad-Benchmark** -- immer vier Tokenslots:

```
[T0:2][T1:2][T2:2][T3:2][KENNUNG:4][ZAEHLER:20]
KENNUNG = Adresse des Senders, ZAEHLER beginnt je Slot bei 0
```

**Lastbetrieb** -- kompakt: genau so viele Tokenslots wie
verbraucht werden, die Nutzlast liegt am Ziel **immer bei Bit 0**
(sonst muesste die Senke die Hop-Zahl kennen, bevor sie die Kennung
lesen kann):

```
[Token...][ADRESSE:4][ART:1][NUMMER:19]
Anfrage:  ADRESSE = Zielknoten,        ART = 1
Antwort:  ADRESSE = antwortender Knoten, ART = 0, NUMMER = die der Anfrage
```

**Knotentest:**

```
[Token...][ART:2][EINGANG:2][AUSGANG:2][NUMMER:18]
ART 0 = lokal bei X, 1 = durch X zur Senke, 2 = von X eingespeist
```

### 5.3 Routing

- **Quellrouting, statisch.** Der Absender legt alle Tokens fest,
  Router entscheiden nichts selbst.
- **e-cube**: Bits aufsteigend setzen.
- **ausgeglichen**: Tabellen `wl_bal_req` / `wl_bal_resp` in
  `workload.h` (per lokaler Suche gegen das Kapazitaetsmodell
  erzeugt). `tools/last_auswertung.py` liest sie direkt aus der Datei.
- Anfrage (`0000 -> X`, popcount(X) Hops) plus Antwort
  (`X -> 1111`, 4-popcount(X) Hops) sind **immer genau 4 Kanten**.

---

## 6. Gemeinsame Zeitbasis und Slots

- Alle 15 Knoten verlassen den Reset ueber die RUN-Leitung gemeinsam;
  `time_us_64()` ist damit eine gemeinsame Uhr. Die Quelle merkt sich
  t0 beim Loslassen der Leitung.
- Der Zeitplan ist reine Arithmetik: Uhr -> Slot -> Konfiguration.
  Jeder Knoten weiss daraus selbst, was er im Slot zu tun hat.

```
|<-- START 100 ms -->|<---- Senden 1500 ms ---->|<-- GUARD 400 ms -->|
     neu aufsetzen          Messfenster              leerlaufen
```

| Konstante        | Wert    | Datei      |
|------------------|---------|------------|
| `SLOT_MS`        | 2000    | `slot.h`   |
| `SLOT_START_MS`  | 100     | `slot.h`   |
| `SLOT_GUARD_MS`  | 400     | `slot.h`   |
| `SLOT_EPOCH_MS`  | 8000    | `slot.h`, Vorlauf nach Reset fuer den Host |

Alle sind per `#ifndef` ueberschreibbar. `tools/bench` und
`tools/langzeit.py` lesen sie aus `slot.h`.

`slot_pos()` liefert die Slotnummer, `slot_window()` die Grenzen des
Slots als absolute Zeitpunkte. Diese werden je Slot einmal berechnet,
weil der Cortex-M0+ keinen Dividierer hat; in den Schleifen steht dann
nur noch ein Vergleich (`slot_sending()`).

---

## 7. Tests

Welcher Test laeuft, entscheidet die Firmware zur Uebersetzungszeit.
**Alle 16 Boards muessen mit denselben Optionen gebaut und geflasht
sein** -- jeder leitet den Zeitplan unabhaengig ab, ein Board im
falschen Modus zeigt keinen Fehler, sondern nur Leere.

Jede Firmware hat je Modus eine Datei `modus_bench.c`,
`modus_workload.c`, `modus_nodetest.c`; `cube_firmware()` in
`CMakeLists.txt` bindet nur die des gewaehlten Modus ein. Die Modi
sprechen ueber eine kleine Hardware-Schicht (`quelle.h`, `knoten.h`,
`senke.h`) mit den PIO-Bloecken und geben ihre Slotberichte ueber
`bericht.h` an Kern 1.

**Firmware-Kennung.** CMake ermittelt beim Konfigurieren den Commit
(`git describe --always --dirty`; `-dirty` heisst: mit uncommitteten
Aenderungen gebaut) und die Testmodus-Optionen. Jede Firmware schreibt
beides vor ihrem ersten Slotbericht nach jedem Start bzw. Reset und
danach bei jedem 32. Bericht als Zeile in ihr Protokoll (die
Wiederholung ersetzt Zeilen, die beim Neuverbinden eines
USB-Anschlusses verloren gehen):

```
VERSION knoten=0110 commit=1ea0af9 modus=workload ziele=0x7FFE route=beide rot=0
```

Die Auswertungen und `langzeit.py` geben die Kennung aus und warnen,
wenn nicht alle Boards denselben Stand melden. Nach jedem Commit
konfiguriert CMake beim naechsten Bauen von selbst neu, damit die
Kennung nicht veraltet.

Vorrang in `cube_firmware()`: `CUBE_NODETEST` -> `CUBE_WORKLOAD` ->
Einzelpfad-Benchmark (Standard, wenn nichts gesetzt ist).

### 7.1 CMake-Optionen

| Option                  | Standard  | Wirkung |
|-------------------------|-----------|---------|
| `CUBE_WORKLOAD`         | `OFF`     | Lastbetrieb Anfrage -> Antwort |
| `CUBE_WL_ROT`           | `0`       | Dimensionen um 0..3 rotieren (Symmetrietest) |
| `CUBE_WL_TARGETS`       | `0x7FFE`  | Ziele der Anfragen als Bitmaske ueber die Adresse |
| `CUBE_WL_ECUBE_ONLY`    | `OFF`     | nur e-cube |
| `CUBE_WL_BALANCED_ONLY` | `OFF`     | nur ausgeglichene Tabelle |
| `CUBE_NODETEST`         | leer      | Knotentest: Adresse (`1110`), `alle` oder leer = aus |
| `CUBE_LOG_USB`          | `ON`      | Debug-Ausgabe ueber USB-CDC |
| `CUBE_LOG_UART`         | `ON`      | Debug-Ausgabe ueber UART0 (GP0/GP1) |
| `CUBE_LOG_BAUD`         | `1000000` | Baudrate der UART-Ausgabe |

> **Achtung, CMake-Cache:** Optionen bleiben im Cache stehen. Beim
> Wechsel des Tests alle relevanten Optionen **ausdruecklich** setzen,
> z.B. `-DCUBE_NODETEST=` beim Zurueckwechseln zum Lastbetrieb.

Bauen und auf alle 16 Boards bringen geht in einem Schritt
(`tools/firmware.py`, siehe 8.4). Es setzt immer alle Optionen
ausdruecklich, die Cache-Falle oben kann also nicht zuschlagen:

```bash
python3 tools/firmware.py aufspielen                       # Einzelpfad-Benchmark
python3 tools/firmware.py aufspielen --workload            # Lastbetrieb
python3 tools/firmware.py aufspielen --workload --ziele 0x1800 --route e-cube
python3 tools/firmware.py aufspielen --nodetest 1110       # Knotentest
```

Nur bauen: `firmware.py bauen ...`, nur flashen: `firmware.py flashen
[alle|ADR ...]`. Images: `build/source/cube_source.uf2`,
`build/sink/cube_sink.uf2`, `build/transit/cube_transit_XXXX.uf2`.
Knotentest und Langzeittest bauen und flashen selbst
(`tools/bench knoten`, `tools/langzeit.py --flashen`).

### 7.2 Einzelpfad-Benchmark (Standard)

Misst jeden der **152 gerichteten Pfade** einzeln, ohne Fremdverkehr.
Ein Pfad ist ein Startknoten plus eine *Reihenfolge* von Dimensionen:
`0001 -> 0011 -> 0111` und `0001 -> 0101 -> 0111` verbinden dieselben
Knoten ueber verschiedene Kanten und sind verschiedene Messobjekte.

| Startknoten   | freie Dim. | Pfade                  |
|---------------|-----------:|-----------------------:|
| `0000`        |          4 | `4+12+24+24` = **64**  |
| je 1 Bit (x4) |          3 | `3+6+6` = 15 -> **60** |
| je 2 Bit (x6) |          2 | `2+2` = 4 -> **24**    |
| je 3 Bit (x4) |          1 | 1 -> **4**             |
|               |            | **152**                |

Darin stecken die 24 Wege Quelle -> Senke, und jede der 32 Kanten
kommt vor. Ein Slot = ein Pfad, ein Durchlauf = 152 x 2 s = 304 s.

- Der Sender speist so schnell ein, wie der Link abnimmt.
- Der Empfaenger zaehlt empfangen, gesendet (= hoechster Zaehler + 1),
  Luecken und die erste Nummer. `erste=0` heisst: Der Strom begann
  lueckenlos, was fehlt, ging unterwegs verloren. Alles andere heisst,
  der Empfaenger hat den Slotanfang verpasst -- ein Problem der
  Synchronisation, nicht der Uebertragung.
- Jeder andere Knoten meldet abgegriffenen Fremdverkehr mitsamt der
  Absenderkennung.

```
BENCH      slot=41 durchlauf=0 von=0000 nach=1111 weg=0000>0010>0011>0111>1111
           hops=4 empfangen=83112 gesendet=83112 luecken=0 erste=0
BENCHTX    slot=41 ... gesendet=83112 stau=1808389 takte=1920724
BENCHSTRAY slot=41 knoten=1001 weg=... n=17 kennungen=0010
```

`stau` zaehlt, wie oft die Sende-FIFO voll war. Liegt `stau` nahe an
`takte`, ist der **Link** der Engpass -- so soll es sein. Bleibt
`stau` klein, hat die CPU nicht nachgeliefert, und die gemessene Rate
ist nicht die des Netzes; die Auswertung warnt dann.

Bedienung: Firmware ohne Optionen bauen und flashen, dann
`tools/bench lauf [durchlaeufe]`. Auswertung -> `benchmark.csv`,
Slot-Zuordnung mit `tools/bench plan`.

**Fallstricke der Auswertung:**
- Vor dem Reset laufen die Uhren nicht synchron; solche Zeilen saehen
  aus wie Fremdverkehr. `tools/bench` verwirft deshalb alles bis
  5 s nach dem Reset.
- Ein Pfad ist nur messbar, wenn sein **Ziel** mitschneidet. Haengt
  ein Board nicht am USB, fehlen seine Messungen; das Skript sagt,
  welche.

### 7.3 Lastbetrieb (`CUBE_WORKLOAD=ON`)

Die Quelle schickt Anfragen (Poisson-Abstaende) an zufaellig
gewaehlte Ziele aus `CUBE_WL_TARGETS`. Jeder Knoten antwortet nach
gleichverteilter Bearbeitungszeit 0..`WL_DELAY_MAX_US` (100 us) an
die Senke, **in Reihenfolge der Anfragen**.

| Parameter         | Wert | Bedeutung |
|-------------------|------|-----------|
| `WL_LEVELS`       | 12   | Laststufen: 10k, 20k, 40k, 60k, 80k, 100k, 120k, 140k, 160k, 200k, 250k Anfragen/s, 0 = so schnell es geht |
| `WL_STRATEGIES`   | 2    | e-cube, ausgeglichen (verschraenkt, nicht nacheinander) |
| `WL_SLOTS`        | 24   | ein Durchlauf = 48 s |
| `WL_DELAY_MAX_US` | 100  | maximale Bearbeitungszeit |
| `WL_QUEUE`        | 256  | offene Anfragen je Knoten, Ueberlauf = `verworfen` |

Die Quelle blockiert je Link (Head-of-Line): Ist die FIFO des
gewaehlten Links voll, wartet die naechste Anfrage. Das wird als
`stau` und `rueckstand_us` gemeldet.

Dreifache Buchfuehrung je Slot:
- `WLTX` (Quelle): Angebot, gesendet, stau, Rueckstand, je Ziel.
- `WLNODE` (Knoten): Anfragen, Luecken, erste Nummer, Antworten,
  verworfen, offen, Wartezeit (Mittel/Max), Schlangenlaenge, fremd,
  fremde Ziele. Bei Fehlern zusaetzlich `erster_fehler_us`, das rohe
  Wort und die PCs aller SMs (6 Bit je SM, Router in Bit 24-29).
- `WLRX` (Senke): Antworten je Knoten, Luecken, erste Nummern,
  Ankunft je Eingang, fremd.

Auswertung -> Lastkurven je Strategie, Tabelle je Knoten bei Volllast,
Fehlerereignisse, `lastbetrieb.csv`.

### 7.4 Knotentest (`CUBE_NODETEST=<adr>|alle`)

Prueft einen Knoten X isoliert unter Volllast. Jeder Eingang von X
bekommt einen eigenen Zubringerstrom von der Quelle, alle
gleichzeitig. Die Wege sind **knotendisjunkt** (zyklische
Konstruktion: Eingang b0 ueber b1, b2, dann b0 usw.), ebenso die
Abfluesse zur Senke ueber die Null-Bits. Was schiefgeht, geht also
bei X oder an seinen Kanten schief.

Konfigurationen je Pruefling:

| Achse        | Werte |
|--------------|-------|
| Eingaenge    | jeder einzeln, dann alle zusammen (bei >1 Eingang) |
| Lokalanteil  | 0 %, 50 %, 100 % |
| Einspeisen   | aus, an |

`alle` = 14 Pruefling nacheinander, 228 Slots je Durchlauf.

Ausgabe: `NTTX` (Quelle je Strom), `NTDUT` (Pruefling: lokal
empfangen, eingespeist), `NTSTRAY` (Fremdzustellung an Unbeteiligte),
`NTRX` (Senke je Strom, prueft auch den Ankunftseingang).

---

## 8. Werkzeuge

Alle Skripte liegen in `tools/` und finden das Projektverzeichnis
selbst.

### 8.1 `tools/bench` -- Mitschneiden und Auswerten

| Aufruf                              | Wirkung |
|-------------------------------------|---------|
| `bench lauf [n] [verz]`             | Einzelpfad-Benchmark, n Durchlaeufe (Std. 1) |
| `bench last [n] [verz]`             | Lastbetrieb, n Durchlaeufe (Std. 5) |
| `bench knoten <adr\|alle> [n]`      | Knotentest **bauen, alle 16 flashen**, messen (Std. 5) |
| `bench auswerten <verz>`            | erkennt den Modus an den Protokollzeilen und wertet aus |
| `bench plan [von] [bis]`            | welcher Slot welcher Pfad ist |

Umgebungsvariable `KEIN_FLASH=1` -- bei `knoten` nur bauen, nicht
flashen (Boards haben die passende Firmware schon).

Ablauf eines Laufs:
1. Fuer **jedes** Board aus `boards.map` startet ein Leser, gebunden
   an die Seriennummer (`/dev/serial/by-id/...`), mit
   Selbst-Wiederverbindung.
2. `r` an die Quelle -> Wuerfel-Reset, gemeinsame Uhr.
3. 5 s spaeter werden alle Protokolle geleert (vorher laufen die Uhren
   nicht synchron).
4. Nach Ablauf: Auswertung. Ablage unter `messungen/<datum>`,
   `messungen/last-<datum>` bzw. `messungen/knoten-<adr>-<datum>`.

`lauf` und `last` setzen voraus, dass die Boards die passende
Firmware tragen (`firmware.py aufspielen` bzw. `aufspielen
--workload`).

### 8.2 `tools/cube` -- Boards mit laufender Firmware

| Aufruf                     | Wirkung |
|----------------------------|---------|
| `cube list`                | angeschlossene Boards, Abgleich mit `boards.map`, neue werden vermerkt |
| `cube read <adr> [sek]`    | Konsole eines Knotens mitlesen (Std. 8 s) |
| `cube flash <adr> [ser]`   | ein Board flashen (ueber `firmware.py`); mit Seriennummer erzwungen |
| `cube reset`               | Wuerfel-Reset ueber die Quelle |

### 8.3 `tools/bootsel` -- Boards im BOOTSEL-Modus

| Aufruf                      | Wirkung |
|-----------------------------|---------|
| `bootsel list`              | Zustand je Port aus `ports.map` |
| `bootsel flash <adr> <uf2>` | ein Board mit beliebigem Image flashen |
| `bootsel loeschen-alle`     | alle mit `tools/flash_nuke.uf2` loeschen (GPIOs danach hochohmig) |
| `bootsel flash-alle`        | alle mit dem aktuellen Build, danach Pruefung per `cube list` |

Geflasht wird auch hier ueber `firmware.py`; `bootsel` ist nur noch
eine bequeme Kurzform.

### 8.4 `tools/firmware.py` -- Bauen und sicheres Flashen

Der **einzige** Weg, Firmware zu bauen und auf Boards zu bringen; alle
anderen Werkzeuge rufen ihn auf.

| Aufruf | Wirkung |
|---|---|
| `firmware.py bauen [Optionen]` | bauen, alle CMake-Optionen ausdruecklich gesetzt |
| `firmware.py flashen [alle\|ADR ...]` | Boards mit dem aktuellen Build flashen |
| `firmware.py flashen --uf2 DATEI ADR ...` | ein bestimmtes Image, z.B. `tools/flash_nuke.uf2` |
| `firmware.py flashen --ser SER --erzwingen ADR` | bewusst ein bestimmtes Board, ohne Pruefung des Produktnamens |
| `firmware.py aufspielen [Optionen]` | bauen und alle 16 flashen |

Optionen: `--workload`, `--nodetest ADR|alle`, `--ziele MASKE`,
`--route beide|e-cube|ausgeglichen`, `--rot N`.

**`picotool load` wird nicht benutzt.** Ein abgebrochener
Schreibvorgang hinterliess bei `0011` und `0100` halbe Images, mit
denen die Boards nicht mehr bis zum USB kamen (Rettung nur per
flash_nuke von Hand). Ablauf je Board:

1. Board ueber die Flash-Seriennummer finden; der USB-Produktname muss
   zur Adresse passen.
2. In den BOOTSEL-Modus schicken: USB-Konsole kurz auf **1200 Baud**
   stellen (das Pico SDK startet daraufhin den Boot-ROM). Das trifft
   genau dieses Board. `picotool reboot -u -f` nur als Rueckfall --
   es sucht das Board im zweiten Schritt ueber die Boot-ROM-Seriennummer,
   und die ist bei mehreren Boards gleich.
3. BOOTSEL-Laufwerk ueber den USB-Port zuordnen (`ports.map`); ohne
   `ports.map` darf es nur ein BOOTSEL-Geraet geben.
4. Auf das Laufwerk warten und einhaengen. Das Blockgeraet erscheint
   erst ~1 s nach dem Moduswechsel, udisks nimmt es noch etwas spaeter
   an; die Desktop-Oberflaeche haengt es oft selbst ein.
5. UF2 kopieren. Der Boot-ROM startet erst, wenn alle Bloecke da
   sind; eine abgebrochene Kopie laesst das Board im BOOTSEL-Modus.
6. Warten, bis das Board mit Seriennummer und richtigem Produktnamen
   zurueck ist (nach flash_nuke: wieder im BOOTSEL-Modus).

**Die Quelle wird immer zuletzt geflasht.** Nach dem Start setzt sie den
Wuerfel ueber die RUN-Leitung zurueck -- sobald sie eine Konsole hat,
spaetestens nach 8 s. Ein Knoten, der in diesem Moment im BOOTSEL-Modus
steht, startet dabei seine alte Firmware. Das war die Ursache dafuer,
dass `0010` (drei Boards nach der Quelle an der Reihe) beim
Sammelflashen regelmaessig scheiterte. Nach der Quelle oeffnet
`firmware.py` kurz deren Konsole, damit der Reset sofort kommt, und
wartet, bis alle Knoten wieder da sind. Verlaesst ein Board trotzdem
den BOOTSEL-Modus vorzeitig, beginnt sein Vorgang von vorn.

Alle 16 Boards zu flashen dauert rund 90 s.

### 8.5 Zuordnungstabellen

| Datei                     | Inhalt |
|---------------------------|--------|
| `tools/boards.map`        | Adresse -> Flash-Seriennummer |
| `tools/ports.map`         | Adresse -> USB-Port (sysfs-Pfad, z.B. `1-2.3`) |
| `tools/boards.ausgemustert` | ausgetauschte Boards mit Grund |

Alle drei haengen am physischen Aufbau und werden **nicht versioniert**.
Im Repository liegen Vorlagen (`tools/boards.map.example`,
`tools/ports.map.example`): je Zeile Adresse und Wert, durch ein
Leerzeichen getrennt, ohne Kommentare. Einrichten:

- `boards.map`: Boards mit beliebiger Wuerfel-Firmware anstecken,
  `tools/cube list` traegt sie ein. Die Seriennummer stammt aus dem
  Flash-Chip und bleibt beim Umflashen gleich.
- `ports.map`: je Board der sysfs-Port, z.B. aus
  `ls -l /dev/serial/by-id/` und `udevadm info`. Wer ein Board
  umsteckt, muss die Zeile anpassen.

### 8.6 `tools/langzeit.py` -- Langzeittest ueber Nacht

Faehrt den Lastbetrieb (alle Laststufen, beide Routings, zufaellige
Bearbeitungszeit) endlos, wertet jeden Slot sofort aus und setzt den
Wuerfel bei Stoerungen selbst zurueck.

```bash
systemd-inhibit --what=sleep:idle python3 tools/langzeit.py
```

| Option             | Standard | Wirkung |
|--------------------|----------|---------|
| `--stunden H`      | 0        | geplante Dauer, 0 = bis Strg+C |
| `--fehler-reset N` | 2        | Reset nach N Fehlerslots in Folge |
| `--max-epoche MIN` | 30       | planmaessiger Reset (Vorsorge gegen Drift) |
| `--max-versatz-ms` | 75       | groesste Spanne der Slotgrenzen aller Boards |
| `--flashen`        | aus      | vorher Lastbetrieb-Firmware bauen und alle flashen |
| `--ziele MASKE`    | `0x7FFE` | Ziele der Anfragen, wird gegen die Firmware geprueft |
| `--route R`        | `beide`  | `beide`, `e-cube` oder `ausgeglichen`, ebenfalls geprueft |
| `--verz DIR`       | `messungen/langzeit-<datum>` | Ablage |

Reset-Ausloeser:
- N Fehlerslots in Folge
- ein Knoten liefert 6 Slots lang keinen Bericht (ein stummer
  USB-Anschluss wird nach 5 s zuerst neu verbunden)
- die Quelle schweigt
- ein Board startet unerwartet neu oder verschwindet vom USB
- der Uhrversatz wird zu gross
- die Epoche ist abgelaufen

Bestaetigt die Quelle den Reset nicht, wird sie per picotool neu
gestartet.

Ablage:
- `bericht.md` -- alles auf einen Blick, nach jedem Slot neu
  geschrieben
- `ereignisse.log`
- `slots.csv`
- `roh/XXXX.log` -- Rohzeilen mit Epoche und Uhrzeit

**Uhrversatz:** Gemessen wird die Ankunftszeit der Slotberichte am PC.
Direkt nach dem Reset liegen alle Knoten rund 33 ms hinter der Quelle
(Spanne 32-36 ms): Ihre Uhr beginnt erst nach dem Hochfahren, die der
Quelle beim Loslassen von RUN. Damit ist ein Drittel des
100-ms-START-Fensters schon verbraucht. Die gemessene Drift ist aber
klein (10.5): Bis zur Grenze von 75 ms reicht es fuer mehr als 3 h.

**ModemManager** probiert neu angemeldete serielle Geraete aus. Danach
blieb ein Anschluss (0011) gelegentlich offen, aber stumm. Abhilfe:
`sudo systemctl disable --now ModemManager`. Das Programm verbindet
stumme Anschluesse ohnehin neu.

**Gezielter Kantentest:** `tools/kante_test.sh [stunden]` faehrt drei
Phasen mit `langzeit.py --flashen`, jede baut und flasht ihre Firmware
selbst:

| Phase | Ziele | Routing | Dauer | Zweck |
|-------|-------|---------|-------|-------|
| 1 | 1100 + 1011 | e-cube | H | viel Verkehr auf den Verdachtskanten `0100 -> 1100` und `0011 -> 1011`, Rest still |
| 2 | 1100 + 1011 | ausgeglichen | H | dieselben Ziele ueber andere Kanten (Kante oder Zielknoten?) |
| 3 | alle | e-cube | 2H | wenig Verkehr auf den Kanten, volle Aktivitaet ringsum |

Danach ruft es `tools/kante_auswertung.py` auf. Das Skript nimmt
beliebige Langzeit-Verzeichnisse und zeigt je Routing und Ziel:
Weg, Anfragen, Ereignisse, verlorene Anfragen, Rate je Paket. Ohne
Verlust steht dort die 95-%-Obergrenze.

### 8.7 Auswerteskripte

Aufruf jeweils `python3 tools/<skript> <verz> [messfenster_ms]`; ohne
Angabe gilt das Messfenster aus `common/slot.h`. Alle lesen auch die
Rohprotokolle von `langzeit.py` (`<verz>/roh/`) und trennen dann nach
Epochen. Gemeinsame Bausteine (Pfade, Konstanten aus den Headern,
Board-Zuordnung, Zerlegen der Protokollzeilen) liegen in
`tools/cubelog.py`.

| Skript                  | Test | Ausgabe |
|-------------------------|------|---------|
| `bench_auswertung.py`   | Einzelpfad | Raten je Pfad, Verlust, Warnung bei CPU-limitiertem Sender, `benchmark.csv` |
| `last_auswertung.py`    | Lastbetrieb | Modell aus den Tabellen, Lastkurven, Knotentabelle, Fehlerereignisse, `lastbetrieb.csv` |
| `knoten_auswertung.py`  | Knotentest | Durchsatz je Konfiguration, Zufluss je Eingang, gestoerte Slots |
| `doku_pruefen.py`      | Code | prueft Docstrings und Doxygen-Kommentare (Abschnitt 1, Konventionen) |

Jede Protokollzeile ist fuer sich lesbar (`schluessel=wert`), die
Auswertung braucht keinen Zustand aus anderen Zeilen.

---

## 9. Annahmen und Einschraenkungen

### 9.1 Annahmen

| Annahme | Begruendung / Folge |
|---------|---------------------|
| Alle Boards verlassen den Reset gleichzeitig | einzige Synchronisation; Slotgrenzen reine Arithmetik |
| Uhren laufen nach dem Reset synchron genug | angenommen waren ~100 ppm Drift; gemessen -2,0 bis +2,5 ppm (10.5). Massgeblich ist das START-Fenster von 100 ms: Nach dem Reset liegen die Knoten schon ~33 ms hinter der Quelle, die Spanne waechst um ~4 ms je 30 min |
| Empfaenger tastet ein Bit innerhalb des 4-Takt-Strobes (32 ns) ab | Router-Ausgang hat keine Quittung je Bit; gilt fuer 10 cm Kabel und gleiche `LINK_CLKDIV` |
| Leitungen sind elektrisch sauber | kein Fehlerschutz im Protokoll; ein verlorenes Bit verschiebt die Rahmung |
| Alle Boards haben dieselbe Testfirmware | Zeitplan wird nicht ausgetauscht |
| Interne-Link-Pins (21, 22, 26) unbeschaltet | sie tragen echte Pegel |
| Im Schutzfenster sendet niemand | Neuaufsetzen am Slotanfang zerreisst kein Paket |
| Ein USB-Port gehoert dauerhaft einer Adresse | BOOTSEL-Zuordnung ueber `ports.map` |

### 9.2 Einschraenkungen des Protokolls

- **Keine Fehlererkennung, keine Neusynchronisation.** Keine
  Pruefsumme. Geht ein Bit verloren, zaehlt die Empfangsstufe stur
  32 Bit ab und bleibt bis zum naechsten Neuaufsetzen falsch gerahmt.
  Sichtbar wird das als Fremdzustellung und Luecken (Signatur:
  Versatz um 1, 3, 5 ... Bit entlang des Weges, weil jeder Hop 2 Bit
  verbraucht).
- **Keine Zeitueberschreitungen in PIO.** Ein haengender Handshake
  bleibt haengen, bis der Slot neu aufsetzt; der Rueckstau
  verbreitet sich rueckwaerts durch das Netz.
- **Feste Paketlaenge 32 Bit**, Nutzlast hoechstens 24 Bit (bei
  4 Hops), kompakte Pakete auf kurzen Wegen entsprechend mehr.
- **Gerichtet:** Ein Knoten erreicht nur Adressen, die seine Bits
  enthalten. Es gibt keinen Rueckweg; Antworten gehen nur zur Senke.
- **Statisches Quellrouting**, keine adaptive Wegwahl, keine
  Umgehung gestoerter Kanten.

### 9.3 Einschraenkungen der Implementierung

- **Instruktionsbudget voll:** Router 32/32 (PIO1), PIO0 31/32. Jede
  Erweiterung des Routers kostet erst Platz an anderer Stelle.
- **Hoechstens 3 Ausgaenge + LOCAL je Transitknoten** (2-Bit-Token,
  4-Eintraege-Sprungtabelle).
- **Ein Paket gleichzeitig je Transitknoten.** Die Eingangsstufe
  haelt den Ring-Token waehrend Empfang **und** Weitergabe; die
  Eingaenge empfangen also nacheinander. Gemessen: ~75k Pakete/s je
  Knoten gesamt, egal ob 1 oder 3 Eingaenge (bei 2 Eingaengen je
  ~33,75k). Nur der Einspeiser kommt ohne externen Empfang aus und
  erreicht ~145k/s.
- **Head-of-Line-Blockierung** an der Quelle je Link im Lastbetrieb.
- **Antworten in Reihenfolge** (FIFO je Knoten), keine
  Umsortierung; maximal 256 offene Anfragen je Knoten.
- **Zaehlerbreiten:** 20 Bit (Benchmark), 19 Bit (Lastbetrieb),
  18 Bit (Knotentest) -- reicht je Slot, wird aber zwischen Slots
  zurueckgesetzt.
- **Board-Vergleich ueber die Uhr nur grob:** Boards haben
  unterschiedliche Boot-Versaetze. "Wer hatte zuerst einen Fehler"
  laesst sich zwischen Boards nicht im Millisekundenbereich
  entscheiden (fuehrte einmal zur falschen Spur `1110`).
- **Unverbundenes READY an der Quelle** (Pulldown) -> SM sendet nie,
  FIFO laeuft voll, `pio_sm_put_blocking` blockiert die CPU.
- **Ausgabe ueber USB blockiert** nicht die PIO, wohl aber die CPU
  des Knotens; Berichte werden deshalb auf Kern 1 ausgegeben.

### 9.4 Einschraenkungen der Messumgebung

- 16 USB-CDC-Geraete gleichzeitig; nach dem Reset brauchen sie
  Sekunden zum Wiederanmelden (`SLOT_EPOCH_MS` = 8 s).
- BOOTSEL-Seriennummer nicht eindeutig (dieselbe bei mehreren
  Boards) -> Zuordnung nur ueber den Port.
- Ein Pfad ist nur messbar, wenn sein **Ziel** mitschneidet.

---

## 10. Ergebnisse und Befunde

### 10.1 Einzelpfad-Benchmark (`messungen/20261013-142006`, 3 Durchlaeufe)

152/152 Pfade, kein Verlust, keine Luecke.

| Pfadtyp                     | Pfade | Rate (Pakete/s) |
|-----------------------------|------:|----------------:|
| Quelle -> Nachbar (lokal)   |     4 |          ~77 900 |
| Quelle -> 2-3 Hops (lokal)  |    36 |  74 600 - 75 200 |
| Quelle -> Senke (4 Hops)    |    24 |          ~74 600 |
| Transit -> Transit (lokal)  |    48 |  74 600 - 75 200 |
| Transit -> Senke, 1 Hop     |     4 |         ~145 200 |
| Transit -> Senke, 2-3 Hops  |    36 |  74 500 - 74 800 |

Die Pfadrate ist fast unabhaengig von der Laenge: Engpass ist die
Empfangsstufe eines Transitknotens (~75k/s). Ohne sie
(Einspeiser -> Senke) verdoppelt sich die Rate.

Modellkapazitaeten (`last_auswertung.py`): Quelle -> Transit 78k,
Transit -> Transit 75k, Transit -> Senke 145k, interner Link 145k.

### 10.2 Knotentest (`messungen/knoten-alle-20261013-170242`)

Alle 14 Knoten in allen Konfigurationen sauber, ohne Verlust und
ohne Fremdzustellung. Durchsatz je Knoten ~75-78k/s ohne
Einspeisung, ~88-104k/s mit Einspeisung.

### 10.3 Lastbetrieb (`messungen/last-20261014-164249`, 8 Durchlaeufe)

200/200 Slots vollstaendig, 24 974 197 Transaktionen, 0 Verlust,
0 Luecken, 0 Fremdzustellungen, kein Ueberlauf.

| Strategie    | Saettigung (Transaktionen/s) | Modell  | Anteil |
|--------------|-----------------------------:|--------:|-------:|
| e-cube       |                      103 100 | 156 000 |   66 % |
| ausgeglichen |                      138 800 | 273 000 |   51 % |

Die ausgeglichene Tabelle bringt +35 %. Die Abweichung vom Modell
erklaert sich aus der seriellen Eingangsstufe (9.3): Unter gemischter
Last traegt ein Knoten weniger, als das Modell aus Einzelkanten
annimmt. Laengste Wartezeit einer faelligen Antwort: 119 us.

### 10.4 Fehlersuche Lastbetrieb (2026-10-13/14)

**Symptom:** in ~86-101 von 200 Slots Fremdzustellungen und Luecken,
Schwerpunkt im Bereich `1000`/`1110`.

**Ursache:** Bitverlust auf **Quell-Link D3** (Quelle GP14-17 <->
`1000` GP14-17), vermutlich falsche READY-Quittung an der Quelle ->
stiller Verlust eines Bits.

**Belege:**
- Bitversatz-Signaturen: Jedes Fremdwort war eine Anfrage an `1000`,
  verschoben um 1 Bit an `1000`, 3 an `1100`, 4 an `1010`/`1001`,
  5 an `1110`/`1101`, 6 an `1011` -- genau die Reihe, die ein
  verlorenes Bit auf der Kante Quelle -> `1000` erzeugt.
- Jeder Lauf mit `1000` als Ziel war gestoert, jeder ohne sauber.
- Lauf, in dem `1000` nur weiterleitet: ~782k Fremdzustellungen bei
  `1000`, obwohl dort nichts lokal zuzustellen war.
- Rotationstest (`CUBE_WL_ROT=3`): Die Last auf D3 stieg von 1 auf 7
  der 14 Ziele, die baugleiche Kante D0 -> `0001` trug weniger. Der
  Bitverlust blieb trotzdem nur an `1000`. Er wanderte also nicht mit
  dem Verkehrsmuster, sondern hing an der Kante.
- Abstufung nach gleichzeitig aktiven Quell-Links: D3 allein, mit
  einem oder mit zwei weiteren Links sauber. Erst mit allen vier
  Links traten Fehler auf (wenige, ab 140k/s), mit Verkehr in der
  oberen Haelfte viele (25-127 von 200).
- Der Knotentest von `1000` (lueckenloser Strom, ein Link) war sauber.
- Ein frueher Verdacht auf `1110` ("kippt zuerst") war ein Artefakt
  der Boot-Versaetze.

**Abhilfe:**
- `1000` getauscht -> weiterhin 144/200 gestoert.
- D3-Kabel **und** Quell-Pico getauscht -> 0/200.

Beides wurde gleichzeitig getauscht und laesst sich nicht mehr
trennen. Wahrscheinlich war es die alte Quelle: Sie hatte schon
frueher einen sporadischen Deadlock auf Link `0000 -> 0001`.

**Verworfene Erklaerungen:**
- Hub-Topologie -- die Ports waren unveraendert.
- Entprellen -- die Treiber sind stark genug fuer 10 cm Kabel.
- Statischer Pinfehler -- Einzelpfad- und Knotentest hatten jeden Pin
  unter Volllast fehlerfrei bedient. Der Fehler trat nur bei
  gleichzeitiger Aktivitaet im uebrigen Wuerfel auf.

### 10.5 Langzeittest (`messungen/langzeit-20261014-182405`)

Laufzeit 15 h 20 min vom 14. auf den 15.10.2026. Lastbetrieb
mit allen Laststufen und beiden Routings, Reset alle 30 min.

| | |
|---|---:|
| Slots | 27 452, davon 11 fehlerhaft (99,960 % fehlerfrei) |
| Transaktionen | 3 495 840 898 korrekt beantwortet |
| Pakete | 6 991 681 810 gesendet, 14 verfaelscht (alles Anfragen), Paketfehlerrate 2,0e-9 |
| Daten ueber die Board-Links | 55,93 GB (je Transaktion 4 Hops x 4 Byte), davon 56 Byte verfaelscht |
| Nutzdaten (24 Bit je Paket) | 20,98 GB, davon 42 Byte verfaelscht |
| Selbstheilung | 11 von 11 -- jeder Fehlerslot war Einzelfall, kein Reset noetig |
| Resets | 28 planmaessig, 1 Start, 1 wegen USB-Trennung von 0111 |
| Durchsatz Median | e-cube 102 800/s, ausgeglichen 138 000/s (stabil ueber die Nacht) |
| laengste Wartezeit | 199 us |

**Alle 11 Fehler** traten bei **e-cube ab 100k/s** auf, also in
Saettigung. Im ausgeglichenen Routing gab es keinen, ebenso bei
e-cube unter 100k/s.

| Ereignisse | Kante (letzter Hop, Dimension D3) | Befund |
|---:|---|---|
| 10 | `0100 -> 1100` | 1-2 Anfragen an 1100 fehlen (13 insgesamt); Fremdpakete bei 1100, 1101, 1110 und an der Senke sind um Bits verschobene Anfragen an 1100 |
| 1 | `0011 -> 1011` | eine Anfrage an 1011 fehlt |

Beide Kanten sind Router-Ausgaenge (fester 4-Takt-Strobe ohne
Quittung je Bit) in den D3-Eingang. Im ausgeglichenen Routing
fuehren genau diese Kanten keine Anfragen, das erklaert dort die
Fehlerfreiheit. Eine Anfrage, die vor dem Router von 1100 verrutscht,
landet bei 1100 selbst oder bei seinen Nachfolgern -- genau so ist
es beobachtet. Auf 0100 selbst (Anfragen an 0100) und auf seinen
anderen Ausgaengen trat nichts auf.

Fehlerrate auf `0100 -> 1100`: 10 Ereignisse bei 113 Mio. Paketen
(3,6e9 Bit), also ~2,8e-9 je Bit. Auf `0011 -> 1011`: 1 Ereignis bei
113 Mio. Paketen. Ueber alle Links gemittelt (4,5e11 Bit): ~2,5e-11.
Die "verlorenen Antworten" (2) sind keine: Es sind verfaelschte
Anfragen, die an der Senke als Antwort gezaehlt wurden.

Die Rahmung erholt sich innerhalb des Slots: SELECT und READY je
Paket begrenzen einen Bitschlupf auf 1-2 Pakete. Das Neuaufsetzen am
Slotanfang war nicht noetig.

**Uhrdrift:** gemessene Drift aller Boards zwischen -2,0 und
+2,5 ppm, weit unter den angenommenen 100 ppm. Die Versatzspanne
waechst um ~4 ms je 30 min (Start ~35 ms, Spitzen bis 46,8 ms).
Bis zur Grenze von 75 ms reicht das fuer mehr als 3 h; Epochen von
1-2 h waeren unkritisch.

**USB:** 0011 musste nach jedem Reset einmal neu verbunden werden
(ModemManager war noch aktiv), 0111 trennte sich einmal um 05:36.
Beides hat das Programm ohne Messverlust abgefangen.

---

## 11. Offene Punkte

- [ ] Alten Quell-Pico (vermerkt in `tools/boards.ausgemustert`) an einem Testplatz pruefen,
      um Board und Kabel als Ursache zu trennen.
- [ ] Eingangsstufe entkoppeln (Token nach dem Empfang abgeben statt
      danach), um die ~75k/s-Grenze je Knoten anzuheben -- scheitert
      bisher am Instruktionsbudget von PIO0.
- [ ] Fehlererkennung im Paket (z.B. Paritaet/Kennung) und
      Neusynchronisation der Rahmung ohne Slotwechsel.
- [x] Alten Kantendurchlauf und die Zwei-Board-Vorstufen entfernt
      (2026-10-15). Die Sicherung des Stands davor liegt ausserhalb des
      Projekts.
- [x] Code-Ueberarbeitung, Teil 1 (2026-10-22): je Modus eine Datei,
      Hardware-Schicht je Firmware, gemeinsamer Zeitplan (`slot.h`) und
      Berichtsuebergabe (`bericht.h`). Baut ohne Warnung mit `-Wall
      -Wextra`.
- [ ] Knotentest, Einzeleingang mit 0 % lokal und Einspeisen: Der
      Durchsatz springt von Slot zu Slot zwischen zwei stabilen Werten
      (Werkzeug: ~101 400 oder ~89 700 Pakete/s), unabhaengig von der
      Firmware-Version (alte und neue Firmware am 2026-10-22 verglichen,
      ebenso schon in den Laeufen vom 13.10.). Vermutlich rastet die
      Reihenfolge von Einspeiser und Eingangsstufe im Token-Ring in einer
      von zwei Phasen ein. Ungeklaert.
- [x] Sammelflashen: 0010 scheiterte regelmaessig. Ursache war der
      Start-Reset der zuerst geflashten Quelle (8.4). Flash-Wege in
      `tools/firmware.py` vereinheitlicht (2026-10-22).
- [ ] Seltene Bitschlupfe auf Router-Kanten in D3 (`0100 -> 1100`,
      `0011 -> 1011`, ~1e-9, nur in Saettigung) eingrenzen, siehe 10.5.
- [x] Langzeitlauf mit periodischem Reset: `tools/langzeit.py` (8.6).
- [ ] Startversatz der Knoten (~33 ms) in der Quelle ausgleichen, damit
      das START-Fenster wieder voll als Driftreserve zur Verfuegung steht.

---

## 12. Planung: naechste Benchmarks

Stand der Planung: 2026-10-14. Ziel sind zwei Arten von Benchmarks:
ein **realistischer Workload** mit echter Rechenarbeit und ein
**Cleanroom-Test** auf reinen Maximaldurchsatz. Beide sollen auf der
heutigen PIO-Architektur und auf alternativen Umsetzungen laufen.

### 12.1 Grundlagen fuer alle Vorhaben

**Transportschicht abtrennen.** Das Netz kommt hinter eine kleine
Schnittstelle:

```c
void     net_init(void);
void     net_rearm(void);                 /* Slotanfang */
bool     net_send(uint dim, uint32_t w);  /* false = voll */
bool     net_recv(uint32_t *w, uint *in); /* false = leer */
```

Darauf laufen alle Tests unveraendert (Einzelpfad, Lastbetrieb,
Hashing, Cleanroom). Darunter wird nur die Umsetzung getauscht: PIO,
CPU-Bitbanging, UART, SPI, I2C. Slotplan, RUN-Synchronisation,
dreifache Buchfuehrung und Auswertung bleiben identisch -- erst das
macht die Varianten vergleichbar, und jede neue kostet nur die
Transportschicht.

**Versionierung.** Git ist seit 2026-10-22 eingerichtet (ohne Messdaten
und geraetespezifische Dateien, siehe `.gitignore`). Jede Firmware
schreibt Commit und Testmodus-Optionen als Zeile `VERSION` in ihr
Protokoll (7.1), damit jede Messung einem Stand des Codes zugeordnet
werden kann.

**Uhrabgleich ueber eine SYNC-Leitung.** Ende-zu-Ende-Latenz ist bisher
nicht messbar, weil die Boot-Versaetze im Millisekundenbereich liegen
(siehe 9.3). Abhilfe: eine zusaetzliche Leitung von der Quelle an alle
Knoten. Jeder stempelt die Flanke per Interrupt und kennt danach seinen
Versatz auf etwa 1 us. Kandidaten sind GP0/GP1, weil die
UART-Ausgabe nicht genutzt wird (`CUBE_LOG_UART=OFF`). Damit werden
Latenzperzentile (p50/p99/p99.9) moeglich.

### 12.2 Realistischer Workload: ganzzahliges Hashing

Die zufaellige Bearbeitungszeit wird durch echte Rechenarbeit ersetzt.

- **Hashfunktion:** Murmur3 oder xxHash32. Der RP2040 multipliziert
  32 Bit in einem Takt, beide sind dort billig. SHA-256 waere auf dem
  M0+ sehr teuer -- hoechstens als eigene Laststufe.
- **Steuerbare Arbeit:** Die Anfrage traegt Schluessel und
  Iterationszahl k, der Knoten hasht k-mal. Die Verteilung von k ist
  der Workload:
  - konstant
  - bimodal
  - Pareto (heavy tail: wenige sehr lange Auftraege)
  - Proof-of-Work (Nonce suchen): ergibt von selbst eine geometrisch
    verteilte Bearbeitungszeit
- **Nutzlast reicht nicht:** Neben Adresse und Nummer bleiben 24 Bit.
  Auswege:
  - Hash auf 8-12 Bit kuerzen
  - Nummer verkleinern
  - mehrteilige Nachrichten. Das geht, weil deterministisches Routing
    die Reihenfolge je Strom erhaelt; die Senke setzt je Absender
    zusammen.
- **Pruefung:** Rechnet die Senke jeden Hash nach, traegt sie die
  ganze Rechenlast und wird zum Engpass. Deshalb stichprobenartig
  (z.B. jede 64. Antwort) oder offline pruefen.
- **Wer rechnet:** Blockiert Kern 0 beim Rechnen, laeuft die RX-FIFO
  des Routers voll und der Rueckstau geht ins Netz. Das ist
  realistisch, muss aber bewusst entschieden werden. Alternative:
  auf Kern 1 rechnen.
- **Code im RAM:** Hash- und Transportcode mit `__not_in_flash_func`,
  sonst verfaelschen XIP-Cache-Fehlgriffe die Zeiten.

**Vergleich mit einem Einzelboard -- Mindestgranularitaet.** Ein Pico
mit zwei Kernen schafft 2/t Auftraege je Sekunde, wenn ein Auftrag
t dauert. Der Wuerfel schafft hoechstens min(139k/s, 14/t).

| Arbeit je Auftrag t | Einzelboard | Wuerfel        | Gewinner              |
|---------------------|-------------|----------------|-----------------------|
| < ~14 us            | 2/t         | Netz begrenzt  | Einzelboard           |
| ~14-100 us          | 2/t         | 139k/s         | Wuerfel, wachsend     |
| >> 100 us           | 2/t         | 14/t           | Wuerfel, Faktor -> 7  |

Ab etwa 1800 Takten je Auftrag lohnt sich der Wuerfel. Zu messen:
Speedup ueber t, und starke Skalierung mit 2, 4, 8, 14 Arbeitsknoten.
Die Quelle muss die Anfragen dabei schnell genug erzeugen koennen.

### 12.3 Cleanroom: Maximaldurchsatz

- **Definition nach RFC 2544:** hoechste Rate ohne Verlust, per
  binaerer Suche statt fester Laststufen.
- **CPU herausnehmen:** Pakete per DMA aus einem vorberechneten Puffer
  in die TX-FIFOs, an der Senke per DMA in einen Ringpuffer. So wird
  das Netz gemessen, nicht die CPU.
- **Verkehrsmuster** nach Dally & Towles:
  - gleichverteilt
  - Hotspot
  - Permutationen
  - Nachbarn

  Im gerichteten Wuerfel anpassen, weil nur Ziele erreichbar sind,
  deren Adresse die eigenen Bits enthaelt.
- **Kurven je Muster:** angebotene gegen getragene Last, Latenz gegen
  Last.
- **Engpaesse getrennt ausweisen:** Linkkapazitaet,
  Knotenkapazitaet, Bisektionsbandbreite.
- **Erwartung:** Ein Transitknoten braucht ~25 Takte je Bit fuer den
  Empfang und ~25 fuer die Weitergabe ueber den internen Link,
  nacheinander. Das ergibt die ~75k/s. Ein Hardware-UART (~7,8 MBaud)
  kaeme rechnerisch auf ~190k Pakete/s je Link, ein SPI-Slave
  (~10 MHz) noch hoeher.

  PIO gewinnt hier vermutlich nicht, seine Staerken liegen woanders:
  - Routing ganz ohne CPU
  - freie Pinwahl
  - beliebig viele Links

  Bekannte Hebel fuer die PIO-Variante:
  - Empfang und Weitergabe entkoppeln (doppelt puffern)
  - Zwei-Phasen- statt Vier-Phasen-Handshake (jede Flanke zaehlt,
    halbiert die Rundlaeufe)
  - mehrere Datenleitungen je Link

### 12.4 Vergleich: CPU-Umsetzung ohne PIO

- Ein Interrupt je Bit ist chancenlos: Allein der Eintritt kostet mit
  SDK-Overhead 50-100 Takte. Realistisch ist ein Kern 1, der die Pins
  in einer Schleife abfragt, und Kern 0 fuer die Anwendung.
- **Falle: Der Router-Ausgang strobt nur 4 Takte (32 ns) ohne Quittung
  je Bit.** Das tastet keine Polling-Schleife zuverlaessig ab. Ein
  gemischtes Netz (CPU-Knoten empfaengt vom PIO-Router) geht deshalb
  nicht ohne Weiteres. Entweder bekommt die CPU-Variante auf allen
  Links den verriegelten Handshake, oder der Vergleich laeuft bei
  groesserem `LINK_CLKDIV`.
- Bewertungsrahmen: das **LogP-Modell**.
  - L: Latenz
  - o: CPU-Overhead je Nachricht
  - g: Mindestabstand zwischen Nachrichten
  - P: Anzahl Prozessoren

  PIO senkt vor allem o -- genau diesen Unterschied soll der
  Vergleich zeigen.

### 12.5 Nachbau auf UART, SPI und I2C

Je zwei Hardware-Instanzen pro Schnittstelle, weitere ueber PIO.

- **UART passt am besten.** Unsere Kanten sind gerichtet, eine
  UART-Instanz bedient also zugleich einen Eingang (RX) und einen
  Ausgang (TX). Jeder Knoten hat genau vier Kanten. Zwei
  Hardware-UARTs decken damit 2 Eingaenge + 2 Ausgaenge ab; Knoten mit
  3 Eingaengen oder 3 Ausgaengen brauchen eine PIO-UART. RTS/CTS
  entspricht READY. Bonus: UART synchronisiert je Byte neu, ein
  verlorenes Bit zerstoert die Rahmung nicht dauerhaft.
- **SPI:** Ein Master mit mehreren CS-Leitungen ist praktisch unser
  Transit-Ausgang (geteiltes DATA/STROBE plus SELECT). Mehrere
  Eingaenge an einen Slave gehen aber nicht, weil mehrere Master auf
  einem Bus kollidieren -- jeder Eingang braucht eine eigene
  Slave-Instanz. Eigenheiten des RP2040-Slaves:
  - Takt hoechstens etwa clk_peri/12
  - bei CPHA=0 muss CS je Frame wechseln
- **I2C** ist ein Gegenentwurf: Bus mit Adressierung und Arbitrierung
  statt Punkt-zu-Punkt, hoechstens 1 MHz, Flusskontrolle durch
  Clock-Stretching. Gut fuer den Vergleich "Bus gegen
  Punkt-zu-Punkt", beim Durchsatz um Groessenordnungen darunter.
- **Falle Verkabelung:** Die Hardware-Funktionen liegen auf festen
  Pins, Ein- und Ausgang derselben Funktion auf verschiedenen (z.B.
  UART0 TX auf GP0/12/16/28, RX auf GP1/13/17/29). Die Quell- und
  Eingangsbloecke sind heute pin-gleich verdrahtet (GP14 <-> GP14),
  das passt dazu nicht. Vorher eine Belegung planen, die moeglichst
  viele Varianten mit denselben Kabeln abdeckt, statt fuer jede neu
  zu stecken.

### 12.6 Weitere Messungen

- **Bitfehlerraten-Test (BERT) je Link** mit PRBS-Mustern
  (PRBS7/PRBS31). Null Fehler in N Bit heisst nach der Dreierregel
  BER < 3/N bei 95 % Konfidenz -- aus "lief sauber" wird eine
  belastbare Zahl. Die Erfahrung mit Quell-Link D3 (10.4) zeigt, wie
  noetig das ist.
- **Reserve ausloten:** Systemtakt, Strobe-Breite oder `LINK_CLKDIV`
  verschieben, bis Fehler auftreten. Dann ist bekannt, wie weit der
  Betriebspunkt von der Grenze entfernt ist.
- **Energie je Transaktion:** INA219 je Board oder Strommessung in der
  Versorgung. Zweite Vergleichsachse fuer PIO, CPU und
  Hardware-Schnittstellen.

### 12.7 Messmethodik

- Offener Lastgenerator (Poisson, wie jetzt) und geschlossener
  (N offene Anfragen) sind verschiedene Experimente -- immer angeben,
  welcher lief.
- Latenz ab dem **geplanten** Sendezeitpunkt messen, sonst verfaelscht
  Coordinated Omission das Ergebnis. `rueckstand_us` ist dafuer schon
  der Ansatz.
- Mehrere Durchlaeufe, Ergebnisse mit Konfidenzintervall.
- Perzentile statt Mittelwerte fuer Latenz.

### 12.8 Literatur und bestehende Methodik

| Quelle | Wofuer |
|--------|--------|
| Dally & Towles, *Principles and Practices of Interconnection Networks* | Leistungsbewertung von Verbindungsnetzen: Verkehrsmuster, Warm-up und Drain, Lastkurven |
| RFC 2544 / RFC 2889 | Benchmark-Methodik fuer Netzgeraete: Durchsatz ohne Verlust, Back-to-Back-Bursts, Head-of-Line-Blockierung (2889) |
| OSU Micro-Benchmarks (MPI) | Ping-Pong-Latenz, Bandbreite, Nachrichtenrate, All-to-All |
| Culler et al., LogP / LogGP | Overhead, Abstand und Latenz getrennt bewerten |
| Amdahl / Gustafson | Vergleich mit dem Einzelboard, Skalierung |
| Dean & Barroso, *The Tail at Scale* | warum p99 wichtiger ist als der Mittelwert |

### 12.9 Reihenfolge

1. [ ] Transportschicht abtrennen (12.1)
2. [x] Git einrichten, Commit-Hash und Build-Optionen in die Protokolle
       (2026-10-22, Zeile `VERSION`)
3. [ ] SYNC-Leitung und Uhrabgleich (12.1)
4. [ ] Hashing-Workload und Einzelboard-Vergleich (12.2) -- ohne
       Hardware-Umbau
5. [ ] Cleanroom mit DMA auf PIO (12.3)
6. [ ] CPU-Umsetzung (12.4)
7. [ ] UART, SPI, I2C (12.5) -- zuletzt, weil nur sie neue
       Verkabelung brauchen
