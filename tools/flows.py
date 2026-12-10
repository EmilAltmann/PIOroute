#!/usr/bin/env python3
"""Flows per node and edge for a workload configuration.

    python3 tools/flows.py MASK [--rot N] [--route both|e-cube|balanced]
                           [--node ADDR ...]

Shows, for a target mask, a rotation (CUBE_WL_ROT) and a routing, which
requests and responses enter every node on which input dimension, and
which leave it on which output. The share in brackets is the part of
the source's requests that takes this edge: the source picks the
targets uniformly, so every flow carries 1/(number of targets).

This is the tool behind the stage tests of DOCUMENTATION.md, 10.16: it
shows which flows share an edge or a node, and which configuration
moves the same logical traffic onto other physical edges.

The routes come from tools/analyze_workload.py, which reads the
balanced tables from common/workload.h; the rotation is applied as in
wl_request_dims()/wl_response_dims() of the firmware.
"""

import argparse
import collections
import importlib.util
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT, addr  # noqa: E402

spec = importlib.util.spec_from_file_location(
    "workload", ROOT / "tools" / "analyze_workload.py")
workload = importlib.util.module_from_spec(spec)
spec.loader.exec_module(workload)

SOURCE, SINK = 0, 15


def rotl(x, r):
    """Rotate a 4-bit address left, as wl_rotl() in the firmware.

    Args:
        x: Address 0..15.
        r: Rotation 0..3.

    Returns:
        Rotated address.
    """
    r &= 3
    return ((x << r) | (x >> (4 - r))) & 15 if r else x


def rotated_dims(dims, rot):
    """Rotate a dimension sequence along with the addresses.

    Args:
        dims: Dimension sequence of the preimage.
        rot: Rotation 0..3.

    Returns:
        List of the rotated dimensions.
    """
    return [(d + rot) & 3 for d in dims]


def flows(mask, rot, route):
    """Flows on every directed edge.

    Args:
        mask: Target mask, bit x set = node x is a target.
        rot: Rotation 0..3.
        route: 'e-cube' or 'balanced'.

    Returns:
        Dict (sender, dimension) -> list of flow names such as
        'req 1100' or 'resp 1000'.
    """
    rq, rs = workload.routes(route)
    edges = collections.defaultdict(list)
    for x in workload.T:
        if not mask >> x & 1:
            continue
        pre = rotl(x, 4 - rot)
        for name, start, dims, end in (
                (f"req {addr(x)}", SOURCE, rq[pre], x),
                (f"resp {addr(x)}", x, rs[pre], SINK)):
            node = start
            for d in rotated_dims(dims, rot):
                edges[(node, d)].append(name)
                node ^= 1 << d
            assert node == end, (name, node)
    return edges


def node_lines(edges, node, share):
    """Describe the inputs and outputs of one node.

    Args:
        edges: Result of flows().
        node: Address.
        share: Share of the source's requests per flow.

    Returns:
        List of text lines; empty if no flow touches the node.
    """
    lines = []
    for d in range(4):
        sender = node ^ (1 << d)
        names = edges.get((sender, d), [])
        if names:
            lines.append(f"  in  D{d} <- {addr(sender)} "
                         f"({len(names) * share:.0%}): {', '.join(names)}")
    for d in range(4):
        names = edges.get((node, d), [])
        if names:
            lines.append(f"  out D{d} -> {addr(node ^ (1 << d))} "
                         f"({len(names) * share:.0%}): {', '.join(names)}")
    return lines


def main():
    """Parse the arguments and print the flows.

    Returns:
        Exit code.
    """
    ap = argparse.ArgumentParser(
        description="Flows per node and edge for a workload configuration")
    ap.add_argument("mask", help="target mask, e.g. 0x7100 (bits 1..14)")
    ap.add_argument("--rot", type=int, default=0, choices=range(4),
                    help="rotation of the dimensions (CUBE_WL_ROT), default 0")
    ap.add_argument("--route", default="both",
                    choices=("both", "e-cube", "balanced"),
                    help="routing, default both")
    ap.add_argument("--node", nargs="*", default=[],
                    help="only these nodes, e.g. 1100 0100")
    args = ap.parse_args()

    mask = int(args.mask, 0)
    if not mask or mask & ~0x7FFE:
        print("mask must be non-zero and use only bits 1..14", file=sys.stderr)
        return 1
    targets = [x for x in workload.T if mask >> x & 1]
    share = 1 / len(targets)
    only = {int(a, 2) for a in args.node}

    print(f"targets {mask:#06x}: {' '.join(addr(x) for x in targets)}, "
          f"rotation {args.rot}, each flow {share:.0%} of the requests")
    routes = ("e-cube", "balanced") if args.route == "both" else (args.route,)
    for route in routes:
        print(f"\n== {route}")
        edges = flows(mask, args.rot, route)
        for node in range(16):
            if only and node not in only:
                continue
            lines = node_lines(edges, node, share)
            if lines:
                print(addr(node))
                print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
