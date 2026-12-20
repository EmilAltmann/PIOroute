#!/bin/bash
# ============================================================
# Targeted test of the edges 0100 -> 1100 and 0011 -> 1011
# ============================================================
#
#   tools/edge_test.sh [hours]          (default 2)
#
# Phases 1 and 2 run [hours] each, phase 3 twice as long: there the
# traffic on the edge is low, and after the overnight run only about
# 1.3 events per hour are to be expected. With the default the series
# takes 8 h plus three flashing rounds (~3 min each).
#
# In the long-run test of 14/15 Oct, 10 of 11 errors were on the edge
# 0100 -> 1100 and one on 0011 -> 1011, all with e-cube in saturation.
# The open question is whether the error depends on the traffic on the
# edge or on the activity in the rest of the cube. Three phases, each
# builds and flashes its firmware itself:
#
#   1  targets 1100 + 1011, e-cube
#      Both edges carry a multiple of the overnight traffic, the rest
#      of the cube is largely quiet.
#
#   2  targets 1100 + 1011, balanced
#      Cross-check: the same targets, but the requests arrive over
#      1000 -> 1100 and 1010 -> 1011. If the error moves with the
#      route, it is the edge; if it stays, it is the target node.
#
#   3  all targets, e-cube
#      As overnight, but every slot e-cube: little traffic on the
#      edge, full activity around it.
#
# Analysis:
#
#   phase 1 many errors, phase 3 few      -> depends on the edge's traffic
#   phase 1 hardly any,  phase 3 as night -> needs activity around it
#   phase 2 clean                         -> edge, not target node
#
# Ctrl+C ends the running phase cleanly and aborts the series.
# Overnight:  systemd-inhibit --what=sleep:idle:handle-lid-switch tools/edge_test.sh
# ============================================================

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
H="${1:-2}"
H3="$(awk "BEGIN{print $H * 2}")"
BASE="$ROOT/measurements/edge-$(date +%Y%m%d-%H%M%S)"
ABORT=0
trap 'ABORT=1' INT TERM

mkdir -p "$BASE"
echo "Edge test: phases of $H h, $H h and $H3 h, output $BASE"

phase() {
    local name="$1" targets="$2" route="$3" h="$4"
    [ "$ABORT" -eq 0 ] || return
    echo
    echo "=== Phase $name: targets $targets, routing $route, $h h ==="
    python3 "$ROOT/tools/longrun.py" --flash --targets "$targets" \
        --route "$route" --hours "$h" --dir "$BASE/$name" \
        || echo "phase $name ended with an error"
}

phase 1-edge-ecube         0x1800 e-cube    "$H"
phase 2-edge-balanced      0x1800 balanced  "$H"
phase 3-all-ecube          0x7FFE e-cube    "$H3"

echo
[ "$ABORT" -eq 0 ] || echo "Series aborted -- analysis of the phases present:"
ls -d "$BASE"/*/ >/dev/null 2>&1 && \
    python3 "$ROOT/tools/analyze_edges.py" "$BASE"/*/ | tee "$BASE/analysis.txt"
echo
echo "Note: the boards now carry the firmware of the last phase."
echo "For the normal workload: python3 tools/longrun.py --flash"
