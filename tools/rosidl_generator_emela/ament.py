"""The ROS install: find interface packages in the ament index, parse their .idl files, and close
over their dependencies."""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path

from rosidl_parser.definition import (
    AbstractNestedType,
    Action,
    IdlLocator,
    Message,
    NamespacedType,
    Service,
)
from rosidl_parser.parser import parse_idl_file

from .binding import GenerationError

KINDS = ("msg", "srv", "action")


@dataclass(frozen=True)
class Part:
    """One generated type: a message, a service half, or a piece of an action."""

    package: str
    kind: str
    interface: str
    name: str
    message: Message

    def ros(self) -> str:
        return f"{self.package}/{self.kind}/{self.name}"


@dataclass(frozen=True)
class Package:
    name: str
    version: str
    parts: tuple[Part, ...]

    def dependencies(self) -> frozenset[str]:
        found = set()
        for part in self.parts:
            for member in part.message.structure.members:
                t = member.type
                if isinstance(t, AbstractNestedType):
                    t = t.value_type
                if isinstance(t, NamespacedType) and t.namespaces[0] != self.name:
                    found.add(t.namespaces[0])
        return frozenset(found)


def _parts(package: str, kind: str, element) -> list[Part]:
    if isinstance(element, Message):
        messages = [element]
    elif isinstance(element, Service):
        # The service event type is skipped: it would pull service_msgs into every closure.
        messages = [element.request_message, element.response_message]
    else:
        assert isinstance(element, Action)
        messages = [
            element.goal,
            element.result,
            element.feedback,
            element.send_goal_service.request_message,
            element.send_goal_service.response_message,
            element.get_result_service.request_message,
            element.get_result_service.response_message,
            element.feedback_message,
        ]
    interface = _ros_name(element)
    return [Part(package, kind, interface, m.structure.namespaced_type.name, m) for m in messages]


def _ros_name(element) -> str:
    t = element.structure.namespaced_type if isinstance(element, Message) else element.namespaced_type
    return t.name


def load(package: str, prefixes: list[Path]) -> Package:
    for prefix in prefixes:
        index = prefix / "share/ament_index/resource_index/rosidl_interfaces" / package
        if index.is_file():
            break
    else:
        raise GenerationError(f"{package}: not an installed interface package")
    share = prefix / "share" / package
    version = re.search(r"<version>([^<]+)</version>", (share / "package.xml").read_text()).group(1)
    idls = sorted(line for line in index.read_text().splitlines() if line.endswith(".idl"))
    found: list[Part] = []
    for rel in idls:
        kind = rel.split("/")[0]
        content = parse_idl_file(IdlLocator(share, Path(rel))).content
        for cls in (Message, Service, Action):
            for element in content.get_elements_of_type(cls):
                found += _parts(package, kind, element)
    parts = sorted(found, key=lambda p: (KINDS.index(p.kind), p.interface))
    return Package(package, version, tuple(parts))


def closure(packages: list[str], prefixes: list[Path]) -> list[Package]:
    """`packages` and everything they reach, each after its dependencies, ties broken by name."""
    loaded: dict[str, Package] = {}
    todo = sorted(set(packages))
    while todo:
        name = todo.pop()
        if name in loaded:
            continue
        loaded[name] = load(name, prefixes)
        todo.extend(sorted(loaded[name].dependencies() - loaded.keys()))
    order: list[Package] = []
    done: set[str] = set()
    while len(order) < len(loaded):
        ready = sorted(n for n, p in loaded.items() if n not in done and p.dependencies() <= done)
        if not ready:
            raise GenerationError(f"dependency cycle among {sorted(loaded.keys() - done)}")
        order.append(loaded[ready[0]])
        done.add(ready[0])
    return order
