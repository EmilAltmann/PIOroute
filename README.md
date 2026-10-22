# PIO-Wuerfel

Ein gerichteter 4D-Hyperwuerfel aus sechzehn Raspberry Pi Pico
(RP2040). Die gesamte Paketvermittlung laeuft in den PIO-Bloecken:
Jeder Transitknoten empfaengt, arbitriert und leitet weiter, ohne dass
seine CPU ein Bit anfasst. Die CPU erzeugt und verbraucht nur Pakete.

```
0000 (Quelle) --> 14 Transitknoten --> 1111 (Senke)
32 gerichtete Kanten, 4 Adern je Kante, Quellrouting mit 2-Bit-Token
```

Gemessen wird mit drei Testmodi, die alle Boards ueber eine gemeinsame
Uhr synchronisieren (RUN-Leitung, Slots zu 2 s, kein Steuerkanal):

| Modus | Was er misst |
|---|---|
| Einzelpfad-Benchmark | jeden der 152 gerichteten Pfade einzeln |
| Lastbetrieb | Anfrage -> Antwort: Quelle als Client, jeder Knoten antwortet nach zufaelliger Bearbeitungszeit an die Senke |
| Knotentest | einen einzelnen Knoten mit allen Eingaengen unter Volllast |

Stand der Messungen: Lastbetrieb bis 138 800 Transaktionen/s
(ausgeglichenes Routing), Langzeitlauf ueber 15 h mit 3,5 Mrd.
Transaktionen und einer Paketfehlerrate von 2e-9. Einzelheiten in
<a href="DOKUMENTATION.md">DOKUMENTATION.md</a>.

## Voraussetzungen

- 16 Raspberry Pi Pico, verkabelt nach DOKUMENTATION.md, Abschnitt 2
- Pico SDK 2.3.0 mit Toolchain, z.B. ueber die Pico-Erweiterung fuer
  VS Code (`~/.pico-sdk`)
- Linux mit `udisksctl`; Python 3 (nur Standardbibliothek)
- `tools/flash_nuke.uf2` nur zum Zuruecksetzen auf Werkszustand, aus
  [pico-examples](https://github.com/raspberrypi/pico-examples/tree/master/flash/nuke)

Die Zuordnung Adresse -> Board steht in `tools/boards.map`
(Flash-Seriennummer) und `tools/ports.map` (USB-Port). Beide haengen
am eigenen Aufbau und sind nicht versioniert; Vorlagen liegen als
`*.example` daneben (Einrichtung: DOKUMENTATION.md, Abschnitt 8.5).

## Schnellstart

```bash
# Einzelpfad-Benchmark: bauen, alle 16 flashen, einen Durchlauf messen
python3 tools/firmware.py aufspielen
tools/bench lauf 1

# Lastbetrieb ueber Nacht (baut und flasht selbst)
systemd-inhibit --what=sleep:idle python3 tools/langzeit.py --flashen

# Knotentest fuer Knoten 1110 (baut und flasht selbst)
tools/bench knoten 1110 3
```

Alle Messungen landen unter `messungen/`.

## Aufbau des Repositorys

| Pfad | Inhalt |
|---|---|
| `common/` | Paketformat, Link-Protokoll (PIO), Zeitplan und Testmodi |
| `source/`, `transit/`, `sink/` | die drei Firmwares |
| `tools/` | Bauen und Flashen (`firmware.py`), Mitschneiden, Auswerten, Langzeittest |
| `DOKUMENTATION.md` | Aufbau, Protokoll, Annahmen, Grenzen, Ergebnisse, Planung |

## Konventionen

Python-Werkzeuge haben Docstrings im Google-Stil, die Firmware
Doxygen-Kommentare (Einzelheiten in DOKUMENTATION.md, Abschnitt 1).
`python3 tools/doku_pruefen.py` prueft das; vor jedem Commit ausfuehren.
