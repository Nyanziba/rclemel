"""The staged Pome of a package: its own Pome.toml plus the ROS dependencies from package.xml.

Emela applies `[replace]` only from the Pome being built, never from a dependency's Pome.toml, so
the staged Pome replaces the whole closure: every generated interface Pome and every installed
Emela package. Only the package.xml dependencies become `[dependencies]`, because Emela imports
only direct dependencies.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path

INTERFACES = "rosidl_interfaces"
EMELA_PACKAGES = "emela_packages"
RCLEMEL = "rclemel"


class PomeError(Exception):
    pass


@dataclass(frozen=True)
class PomeRef:
    name: str
    version: str
    path: Path

    @staticmethod
    def read(path: Path) -> "PomeRef":
        pome = tomllib.loads((path / "Pome.toml").read_text())["pome"]
        return PomeRef(pome["name"], pome["version"], path)


@dataclass(frozen=True)
class Plan:
    direct: list[PomeRef]
    closure: list[PomeRef]
    allow: list[str]
    rclemel: Path | None


def resource(prefixes: list[Path], kind: str, name: str) -> tuple[Path, str] | None:
    """The first prefix that registers `name` under the ament resource `kind`, and the content."""
    for prefix in prefixes:
        marker = prefix / "share/ament_index/resource_index" / kind / name
        if marker.is_file():
            return prefix, marker.read_text().strip()
    return None


def plan(deps: set[str], prefixes: list[Path], out: Path, env: dict[str, str]) -> Plan:
    """Generates interface Pomes for the interface packages in `deps` into `out`."""
    emela = {}
    for name in sorted(deps):
        found = resource(prefixes, EMELA_PACKAGES, name)
        if found:
            emela[name] = PomeRef.read(found[0] / found[1])
    interfaces = sorted(d for d in deps if d not in emela and resource(prefixes, INTERFACES, d))
    rclemel = emela.get(RCLEMEL)
    if RCLEMEL in deps and rclemel is None:
        raise PomeError(f"{RCLEMEL} is a dependency but no prefix registers it in {EMELA_PACKAGES}")
    generated = []
    if interfaces:
        if rclemel is None:
            raise PomeError(f"interface dependencies {interfaces} need a dependency on {RCLEMEL}")
        generate(rclemel, interfaces, out, env)
        generated = [PomeRef.read(p.parent) for p in sorted(out.glob("*/Pome.toml"))]
    direct = [p for p in generated if p.path.name in interfaces] + list(emela.values())
    return Plan(
        direct=direct,
        closure=generated + list(emela.values()),
        allow=[p.name for p in emela.values()],
        rclemel=rclemel.path if rclemel else None,
    )


def generate(rclemel: PomeRef, packages: list[str], out: Path, env: dict[str, str]) -> None:
    """Runs the rosidl_generator_emela that the installed rclemel ships, so the generated codecs
    match its Rcl.Cdr."""
    tools = str(rclemel.path / "tools")
    pythonpath = os.pathsep.join(p for p in (tools, env.get("PYTHONPATH")) if p)
    cmd = [
        sys.executable, "-m", "rosidl_generator_emela", "--layout", "pomes", "--out", str(out),
        "--rclemela-version", "v" + rclemel.version, "--prune", *packages,
    ]
    done = subprocess.run(cmd, env={**env, "PYTHONPATH": pythonpath}, capture_output=True, text=True)
    if done.returncode:
        raise PomeError(f"{' '.join(cmd)} failed:\n{done.stderr}")


def stage(source: Path, stage_dir: Path, plan: Plan, fresh_lock: bool) -> None:
    """Writes `stage_dir`: the merged Pome.toml with absolute paths, the source Pome.lock, and links
    to src and test. Without a source Pome.lock, `fresh_lock` drops the staged one, so the build
    resolves again and the tests keep what the build resolved."""
    manifest = tomllib.loads((source / "Pome.toml").read_text())
    for section in ("dependencies", "dev-dependencies", "replace"):
        for entry in manifest.get(section, {}).values():
            if isinstance(entry, dict) and "path" in entry:
                entry["path"] = str((source / entry["path"]).resolve())
    deps = manifest.setdefault("dependencies", {})
    for ref in plan.direct:
        deps.setdefault(ref.name, "v" + ref.version)
    replace = manifest.setdefault("replace", {})
    for ref in plan.closure:
        replace[ref.name] = {"path": str(ref.path)}
    if plan.allow:
        allow = manifest.setdefault("external", {}).setdefault("allow", [])
        if not isinstance(allow, list):
            raise PomeError("Pome.toml: [external] allow is not a list")
        allow += [name for name in plan.allow if name not in allow]
    stage_dir.mkdir(parents=True, exist_ok=True)
    (stage_dir / "Pome.toml").write_text(dumps(manifest))
    lock = stage_dir / "Pome.lock"
    if (source / "Pome.lock").is_file():
        lock.write_text((source / "Pome.lock").read_text())
    elif fresh_lock:
        lock.unlink(missing_ok=True)
    for name in ("src", "test"):
        link = stage_dir / name
        if link.is_symlink():
            link.unlink()
        if (source / name).is_dir():
            link.symlink_to((source / name).resolve(), target_is_directory=True)


def cc_args(rclemel: Path, prefixes: list[Path]) -> str:
    """The C flags rclemel declares for a native build, from its tools/cc_args.sh."""
    cmd = ["bash", str(rclemel / "tools/cc_args.sh"), *map(str, prefixes)]
    done = subprocess.run(cmd, capture_output=True, text=True)
    if done.returncode:
        raise PomeError(f"{' '.join(cmd)} failed:\n{done.stderr}")
    return done.stdout.strip()


def dumps(manifest: dict) -> str:
    """TOML for a Pome.toml: top-level tables as sections, anything nested as inline tables."""
    lines = []
    for section, table in manifest.items():
        if not isinstance(table, dict):
            raise PomeError(f"Pome.toml: top-level key {section!r} is not a table")
        lines += [f"[{section}]"] + [f"{json.dumps(k)} = {value(v)}" for k, v in table.items()] + [""]
    return "\n".join(lines)


def value(v: object) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, (str, int, float)):
        return json.dumps(v, ensure_ascii=False)
    if isinstance(v, list):
        return "[" + ", ".join(value(x) for x in v) + "]"
    if isinstance(v, dict):
        return "{ " + ", ".join(f"{json.dumps(k)} = {value(x)}" for k, x in v.items()) + " }"
    raise PomeError(f"Pome.toml: unsupported value {v!r}")
