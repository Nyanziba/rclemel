"""Every ROS-to-Emela decision, as tables and pure functions over rosidl_parser definitions.

render.py only arranges the strings returned here. When Emela's unsigned integers become stable, the
change is the PRIMITIVES rows for uint8..uint64.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

from rosidl_parser.definition import (
    AbstractNestedType,
    AbstractType,
    Array,
    BasicType,
    BoundedSequence,
    BoundedString,
    BoundedWString,
    NamespacedType,
    UnboundedSequence,
    UnboundedString,
    UnboundedWString,
)
from rosidl_pycommon import convert_camel_case_to_lower_case_underscore


class GenerationError(Exception):
    pass


@dataclass(frozen=True)
class Prim:
    emela: str
    write: str
    read: str
    zero: str
    bits: int
    signed: bool


# A wire integer lives in the signed Emela type of the same width or wider, with the same bits.
PRIMITIVES: dict[str, Prim] = {
    "boolean": Prim("Bool", "write_bool", "read_bool", "False", 0, False),
    "octet": Prim("Int", "write_u8", "read_u8", "0", 8, False),
    "char": Prim("Int", "write_u8", "read_u8", "0", 8, False),
    "uint8": Prim("Int", "write_u8", "read_u8", "0", 8, False),
    "int8": Prim("Int", "write_u8", "read_i8", "0", 8, True),
    "uint16": Prim("Int", "write_i16", "read_u16", "0", 16, False),
    "int16": Prim("Int", "write_i16", "read_i16", "0", 16, True),
    "uint32": Prim("Int", "write_i32", "read_i32", "0", 32, False),
    "int32": Prim("Int", "write_i32", "read_i32", "0", 32, True),
    "uint64": Prim("Int64", "write_i64", "read_i64", "0", 64, False),
    "int64": Prim("Int64", "write_i64", "read_i64", "0", 64, True),
    "float": Prim("Float", "write_f32", "read_f32", "0.0", 0, False),
    "double": Prim("Float", "write_f64", "read_f64", "0.0", 0, False),
}

OCTET_ELEMENTS = frozenset({"uint8", "octet"})

# The spec adds UInt8, UInt and UInt64 to the Prelude later; naming them now avoids a rename then.
PRELUDE_TYPES = frozenset(
    "Int Int64 Float Bool String Never List Option Ordering ParseError UInt8 UInt UInt64".split()
)

# Names a generated module already uses for its imports.
RESERVED_TYPES = frozenset({"Cdr", "Interface", "Bytes"})

KEYWORDS = frozenset(
    """fn type enum error const trait impl effect handler layer import pub opaque suspend if else
    match where fail escape use with assert loop self Self as var return while let mut in do try catch
    throw async yield defer macro mod finally break continue for null nil typeof ensure instead""".split()
)

INJECTED_MEMBER = "structure_needs_at_least_one_member"


def module_name(package: str) -> str:
    return "".join(part.capitalize() for part in package.split("_"))


def type_name(ros_name: str) -> str:
    """Fibonacci_SendGoal_Request -> FibonacciSendGoalRequest, UUID -> Uuid, String -> StringMsg."""
    name = ros_name.replace("_", "")
    if not any(c.islower() for c in name):
        name = name[0] + name[1:].lower()
    return name + "Msg" if name in PRELUDE_TYPES else name


def snake(emela_type: str) -> str:
    return convert_camel_case_to_lower_case_underscore(emela_type)


def default_fn(ros_name: str) -> str:
    return "default_" + snake(type_name(ros_name))


def const_name(ros_name: str, constant: str) -> str:
    return snake(type_name(ros_name)).upper() + "_" + constant


def field_name(member: str) -> str:
    return member + "_" if member in KEYWORDS else member


def type_ref(t: NamespacedType, home: str) -> str:
    name = type_name(t.name)
    package = t.namespaces[0]
    return name if package == home else f"{module_name(package)}.{name}"


def prim(t: BasicType, where: str) -> Prim:
    if t.typename not in PRIMITIVES:
        raise GenerationError(f"{where}: {t.typename} has no Emela mapping")
    return PRIMITIVES[t.typename]


def is_octets(t: AbstractType) -> bool:
    return (
        isinstance(t, AbstractNestedType)
        and isinstance(t.value_type, BasicType)
        and t.value_type.typename in OCTET_ELEMENTS
    )


def emela_type(t: AbstractType, home: str, where: str) -> str:
    if isinstance(t, BasicType):
        return prim(t, where).emela
    if isinstance(t, (UnboundedString, BoundedString, UnboundedWString, BoundedWString)):
        return "String"
    if isinstance(t, NamespacedType):
        return type_ref(t, home)
    if is_octets(t):
        return "Bytes"
    if isinstance(t, AbstractNestedType):
        return f"List[{emela_type(t.value_type, home, where)}]"
    raise GenerationError(f"{where}: {type(t).__name__} has no Emela mapping")


def extent(t: AbstractNestedType) -> str:
    if isinstance(t, Array):
        return f"Cdr.Exactly({t.size})"
    if isinstance(t, BoundedSequence):
        return f"Cdr.AtMost({t.maximum_size})"
    assert isinstance(t, UnboundedSequence)
    return "Cdr.Unbounded"


def _scalar_write(t: AbstractType, where: str) -> tuple[str, str | None]:
    """The writer of a non-list type and its bound argument, if any."""
    if isinstance(t, BasicType):
        return prim(t, where).write, None
    if isinstance(t, UnboundedString):
        return "write_string", None
    if isinstance(t, BoundedString):
        return "write_string_at_most", str(t.maximum_size)
    if isinstance(t, UnboundedWString):
        return "write_wstring", None
    if isinstance(t, BoundedWString):
        return "write_wstring_at_most", str(t.maximum_size)
    if isinstance(t, NamespacedType):
        return "write_struct", None
    raise GenerationError(f"{where}: {type(t).__name__} has no Emela mapping")


def _scalar_read(t: AbstractType, where: str) -> tuple[str, str | None]:
    fn, bound = _scalar_write(t, where)
    if isinstance(t, BasicType):
        return prim(t, where).read, None
    return "read" + fn[len("write"):], bound


def write_call(t: AbstractType, value: str, where: str) -> str:
    """`write_f64(self.x)`, applied to a Writer with `.`."""
    if is_octets(t):
        return f"write_octets({value}, {extent(t)})"
    if isinstance(t, AbstractNestedType):
        fn, bound = _scalar_write(t.value_type, where)
        element = f"Cdr.{fn}" if bound is None else f"|w, v| w.{fn}(v, {bound})"
        return f"write_list({value}, {extent(t)}, {element})"
    fn, bound = _scalar_write(t, where)
    return f"{fn}({value})" if bound is None else f"{fn}({value}, {bound})"


def read_call(t: AbstractType, where: str) -> str:
    """`read_f64()`, applied to a Reader with `.`."""
    if is_octets(t):
        return f"read_octets({extent(t)})"
    if isinstance(t, AbstractNestedType):
        fn, bound = _scalar_read(t.value_type, where)
        element = f"Cdr.{fn}" if bound is None else f"|r| r.{fn}({bound})"
        return f"read_list({extent(t)}, {element})"
    fn, bound = _scalar_read(t, where)
    return f"{fn}()" if bound is None else f"{fn}({bound})"


def int_literal(value: int, p: Prim, where: str) -> str:
    """The Emela literal with the same bits: a uint32 above 2^31 - 1 becomes a negative Int."""
    width = 32 if p.emela == "Int" else 64
    low, high = (-(1 << (p.bits - 1)), 1 << (p.bits - 1)) if p.signed else (0, 1 << p.bits)
    if not low <= value < high:
        raise GenerationError(f"{where}: {value} does not fit {p.bits} bits")
    if value >= 1 << (width - 1):
        value -= 1 << width
    if value == -(1 << (width - 1)):
        return f"-{(1 << (width - 1)) - 1} - 1"
    return str(value)


def float_literal(value: float, where: str) -> str:
    if math.isinf(value) or math.isnan(value):
        raise GenerationError(f"{where}: {value} has no Emela literal")
    text = repr(float(value))
    mantissa, _, exponent = text.partition("e")
    if "." not in mantissa:
        mantissa += ".0"
    return mantissa + ("e" + exponent if exponent else "")


def string_literal(value: str) -> str:
    out = []
    for c in value:
        if c in '"\\#':
            out.append("\\" + c)
        elif c == "\n":
            out.append("\\n")
        elif c == "\t":
            out.append("\\t")
        elif c == "\r":
            out.append("\\r")
        elif ord(c) < 0x20 or ord(c) == 0x7F:
            out.append(f"\\u{{{ord(c):x}}}")
        else:
            out.append(c)
    return '"' + "".join(out) + '"'


def scalar_literal(t: AbstractType, value: object, where: str) -> str:
    if isinstance(t, BasicType):
        p = prim(t, where)
        if p.emela == "Bool":
            if isinstance(value, str):
                value = value.strip().upper() == "TRUE"
            return "True" if value else "False"
        if p.emela == "Float":
            return float_literal(float(value), where)
        return int_literal(int(value), p, where)
    if isinstance(t, (UnboundedString, BoundedString, UnboundedWString, BoundedWString)):
        return string_literal(str(value))
    raise GenerationError(f"{where}: no literal for {type(t).__name__}")


def zero(t: AbstractType, home: str, where: str) -> str:
    """The value a field takes when the IDL gives no @default."""
    if isinstance(t, NamespacedType):
        package = t.namespaces[0]
        fn = default_fn(t.name)
        return fn + "()" if package == home else f"{module_name(package)}.{fn}()"
    if is_octets(t):
        size = t.size if isinstance(t, Array) else 0
        return f'Bytes.hex("{"00" * size}")'
    if isinstance(t, Array):
        return f"List.map(List.range(0, {t.size}), |_| {zero(t.value_type, home, where)})"
    if isinstance(t, AbstractNestedType):
        return "[]"
    if isinstance(t, BasicType):
        return prim(t, where).zero
    return '""'


def default_value(t: AbstractType, default: object | None, home: str, where: str) -> str:
    if default is None:
        return zero(t, home, where)
    if isinstance(t, AbstractNestedType):
        raise GenerationError(f"{where}: @default of a list is not supported")
    return scalar_literal(t, default, where)
