"""python3 -m rosidl_generator_emela [--layout modules|pomes] --out DIR [--check] [--prune] PKG...

--prune deletes generated files under DIR whose package left the closure of PKG...; pass the full
package list with it.

Exit 0 on success, 1 when --check finds a stale file, 2 on a GenerationError.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from . import GenerationError, Layout, default_prefixes, generate


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="rosidl_generator_emela")
    parser.add_argument("--layout", choices=["modules", "pomes"], default="modules")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--pome-base", default="github.com/Nyanziba/rclemel-interfaces")
    parser.add_argument("--rclemela-version", default="v0.1.0")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--prune", action="store_true")
    parser.add_argument("packages", nargs="+")
    args = parser.parse_args(argv)
    layout = (
        Layout.pome_layout(args.out, args.pome_base, args.rclemela_version)
        if args.layout == "pomes"
        else Layout.modules(args.out)
    )
    try:
        changed = generate(args.packages, layout, default_prefixes(), args.check, args.prune)
    except GenerationError as e:
        print(f"rosidl_generator_emela: {e}", file=sys.stderr)
        return 2
    for path in changed:
        print(("stale: " if args.check else "wrote: ") + str(path))
    return 1 if args.check and changed else 0


if __name__ == "__main__":
    raise SystemExit(main())
