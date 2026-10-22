#!/bin/bash
# ============================================================
# Gezielter Test der Kanten 0100 -> 1100 und 0011 -> 1011
# ============================================================
#
#   tools/kante_test.sh [stunden]        (Std. 2)
#
# Phase 1 und 2 laufen je [stunden], Phase 3 doppelt so lange: Dort
# ist der Verkehr auf der Kante gering, und nach der Nacht sind nur
# etwa 1,3 Ereignisse je Stunde zu erwarten. Mit dem Standard dauert
# die Reihe 8 h plus dreimal Flashen (je ~3 min).
#
# Im Langzeittest vom 14./15.10. lagen 10 von 11 Fehlern auf der
# Kante 0100 -> 1100 und einer auf 0011 -> 1011, alle bei e-cube in
# Saettigung. Offen ist, ob der Fehler vom Verkehr auf der Kante
# abhaengt oder von der Aktivitaet im uebrigen Wuerfel. Drei Phasen,
# jede baut und flasht ihre Firmware selbst:
#
#   1  Ziele 1100 + 1011, e-cube
#      Beide Kanten tragen ein Vielfaches des Nachtverkehrs, der Rest
#      des Wuerfels ist weitgehend still.
#
#   2  Ziele 1100 + 1011, ausgeglichen
#      Gegenprobe: dieselben Ziele, aber die Anfragen kommen ueber
#      1000 -> 1100 und 1010 -> 1011 an. Wandert der Fehler mit dem
#      Weg, liegt er an der Kante; bleibt er, liegt er am Zielknoten.
#
#   3  alle Ziele, e-cube
#      Wie in der Nacht, aber jeder Slot e-cube: wenig Verkehr auf
#      der Kante, volle Aktivitaet ringsum.
#
# Auswertung:
#
#   Phase 1 viele Fehler, Phase 3 wenige  -> haengt am Verkehr der Kante
#   Phase 1 kaum Fehler,  Phase 3 wie Nacht -> braucht Aktivitaet ringsum
#   Phase 2 sauber                          -> Kante, nicht Zielknoten
#
# Strg+C beendet die laufende Phase sauber und bricht die Reihe ab.
# Ueber Nacht:  systemd-inhibit --what=sleep:idle tools/kante_test.sh
# ============================================================

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
H="${1:-2}"
H3="$(awk "BEGIN{print $H * 2}")"
BASIS="$ROOT/messungen/kante-$(date +%Y%m%d-%H%M%S)"
ABBRUCH=0
trap 'ABBRUCH=1' INT TERM

mkdir -p "$BASIS"
echo "Kantentest: Phasen zu $H h, $H h und $H3 h, Ablage $BASIS"

phase() {
    local name="$1" ziele="$2" route="$3" h="$4"
    [ "$ABBRUCH" -eq 0 ] || return
    echo
    echo "=== Phase $name: Ziele $ziele, Routing $route, $h h ==="
    python3 "$ROOT/tools/langzeit.py" --flashen --ziele "$ziele" \
        --route "$route" --stunden "$h" --verz "$BASIS/$name" \
        || echo "Phase $name mit Fehler beendet"
}

phase 1-kante-ecube        0x1800 e-cube       "$H"
phase 2-kante-ausgeglichen 0x1800 ausgeglichen "$H"
phase 3-alle-ecube         0x7FFE e-cube       "$H3"

echo
[ "$ABBRUCH" -eq 0 ] || echo "Reihe abgebrochen -- Auswertung der vorhandenen Phasen:"
ls -d "$BASIS"/*/ >/dev/null 2>&1 && \
    python3 "$ROOT/tools/kante_auswertung.py" "$BASIS"/*/ | tee "$BASIS/auswertung.txt"
echo
echo "Hinweis: Die Boards tragen jetzt die Firmware der letzten Phase."
echo "Fuer den normalen Lastbetrieb: python3 tools/langzeit.py --flashen"
