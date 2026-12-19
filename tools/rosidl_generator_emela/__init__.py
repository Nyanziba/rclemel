"""rosidl_generator_emela: Emela modules for installed ROS 2 interface packages.

    from rosidl_generator_emela import Layout, generate
    changed = generate(["std_msgs"], Layout.modules(Path("src")), prefixes)
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

from . import binding, render
from .ament import Package, closure
from .binding import GenerationError

__all__ = ["GenerationError", "Layout", "generate"]

EMELA_VERSION = "0.29.1"


@dataclass(frozen=True)
class Layout:
    """Where each package goes. `modules`: <out>/<pkg>.emel inside rclemela, which imports `Rcl`.
    `pomes`: <out>/<pkg>/Pome.toml and src/lib.emel, one Pome per package, importing rclemela's
    modules under its root name."""

    pomes: bool
    out: Path
    pome_base: str = ""
    rclemela: str = "github.com/Nyanziba/rclemela"
    rclemela_version: str = "v0.1.0"

    @staticmethod
    def modules(out: Path) -> "Layout":
        return Layout(False, out)

    @staticmethod
    def pome_layout(out: Path, pome_base: str, rclemela_version: str) -> "Layout":
        return Layout(True, out, pome_base, rclemela_version=rclemela_version)

    def rcl_root(self) -> str:
        return binding.module_name(self.rclemela.rsplit("/", 1)[1]) + ".Rcl" if self.pomes else "Rcl"

    def files(self, package: Package, versions: dict[str, str]) -> dict[Path, str]:
        text = render.module(package, self.rcl_root())
        if not self.pomes:
            return {self.out / f"{package.name}.emel": text}
        root = self.out / package.name
        return {root / "Pome.toml": self.pome_toml(package, versions), root / "src/lib.emel": text}

    def pome_toml(self, package: Package, versions: dict[str, str]) -> str:
        deps = sorted(package.dependencies())
        lines = [
            render.header(package),
            "",
            "[pome]",
            f'name = "{self.pome_path(package.name, package.version)}"',
            f'version = "{package.version}"',
            f'emela = "{EMELA_VERSION}"',
            f'module = "{binding.module_name(package.name)}"',
            "",
            "[dependencies]",
            f'"{self.rclemela}" = "{self.rclemela_version}"',
        ]
        lines += [f'"{self.pome_path(d, versions[d])}" = "v{versions[d]}"' for d in deps]
        if deps:
            lines += ["", "[replace]"]
            lines += [f'"{self.pome_path(d, versions[d])}" = {{ path = "../{d}" }}' for d in deps]
        return "\n".join(lines) + "\n"

    def pome_path(self, package: str, version: str) -> str:
        """A major version of 2 or more ends the Pome path in `/vN`, as `emela pome` requires."""
        major = int(version.split(".")[0])
        return f"{self.pome_base}/{package}" + (f"/v{major}" if major >= 2 else "")

    def generated(self) -> list[Path]:
        """Files under `out` that carry the generated header."""
        globs = ["*/Pome.toml", "*/src/lib.emel"] if self.pomes else ["*.emel"]
        found = [p for g in globs for p in self.out.glob(g)]
        return sorted(p for p in found if p.read_text().startswith(render.HEADER_PREFIX))


def default_prefixes() -> list[Path]:
    return [Path(p) for p in os.environ.get("AMENT_PREFIX_PATH", "").split(os.pathsep) if p]


def sync(files: dict[Path, str], stale: list[Path], check: bool) -> list[Path]:
    """Writes the files whose text changed and deletes `stale`; with `check`, only lists them."""
    changed = [p for p, text in files.items() if not p.is_file() or p.read_text() != text]
    if not check:
        for path in changed:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            tmp.write_text(files[path])
            tmp.replace(path)
        for path in stale:
            path.unlink()
    return sorted(changed + stale)


def generate(
    packages: list[str], layout: Layout, prefixes: list[Path], check: bool = False, prune: bool = False
) -> list[Path]:
    """Generates `packages` and their dependency closure. Returns the paths written and pruned, or with
    `check`, the paths that would be."""
    sources = closure(packages, prefixes)
    versions = {p.name: p.version for p in sources}
    files: dict[Path, str] = {}
    for package in sources:
        files.update(layout.files(package, versions))
    stale = [p for p in layout.generated() if p not in files] if prune else []
    return sync(files, stale, check)
