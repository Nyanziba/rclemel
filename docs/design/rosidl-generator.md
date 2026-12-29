# rosidl_generator_emela

Design for issue #5. The naming and module rules come from `rationale.md`, section "Phases 3 and 4".
This note records the decisions that section left open.

## Problem

Message types were written by hand, one or two per file. Parameters, actions and logging need
`rcl_interfaces`, `action_msgs` and their dependencies, which are too many types to write by hand.
The generator must keep every existing call site (`StringMsg(data:)`, `Twist(linear:, angular:)`,
`AddTwoIntsRequest(a:, b:)`), keep `Message` as it is, and avoid the 0.29.1 compiler bugs.

## Usage

```sh
tools/gen_interfaces.sh            # needs ROS 2 sourced; rewrites src/<pkg>.emel and test/golden_test.emel
tools/gen_interfaces.sh --check    # writes nothing; exits 1 when a committed file is stale
```

The package list in `tools/gen_interfaces.sh` is the only list. Dependencies such as
`builtin_interfaces` and `unique_identifier_msgs` come from the closure.

```emela
import RclInterfaces.{LOG_WARN, Log, ParameterDescriptor, default_parameter_descriptor}

speed = ParameterDescriptor(name: "speed", read_only: True, ..default_parameter_descriptor())
loud = entry.level >= LOG_WARN
```

## Shape

### Generator

The generator is Python on `rosidl_parser`, the parser ROS itself uses for `.idl` files. An IDL
parser in Emela would duplicate rosidl's loader, `@default` and `@verbatim` handling, and constant
expressions. colcon-emela (phase 3) needs Python anyway.

- `ament.py` owns the ROS install: the `rosidl_interfaces` resource, `parse_idl_file`, and the
  dependency closure in topological order with name tie-breaks.
- `binding.py` owns every ROS-to-Emela decision, as tables (`PRIMITIVES`, `PRELUDE_TYPES`,
  `KEYWORDS`) and pure functions (names, field types, codec calls, literals, defaults).
- `render.py` arranges those strings into a module. It makes no mapping decisions.
- `golden.py` writes `test/golden_test.emel` from rclpy: one sample per generated type, serialized
  by Fast DDS. Fast DDS leaves alignment padding uninitialized, so a small layout walker zeroes the
  padding before the comparison, and rclpy must read the zeroed bytes back to the same value.

Output is deterministic: packages in dependency order, types in IDL file order, no timestamps. A
file is written only when its text changes.

### Layout

rclemela's own tests and examples cannot depend on a generated Pome, because that Pome depends on
rclemela for `Rcl.Cdr`, and `emela pome install` rejects the cycle. So there are two layouts behind
one parameter.

- `modules` writes `src/<pkg>.emel`, so `src/std_msgs.emel` is the module `StdMsgs`. rclemela uses it.
- `pomes` writes `<out>/<pkg>/Pome.toml` and `src/lib.emel`, with `module = "StdMsgs"`, for
  downstream Pomes and colcon-emela. A package at major version 2 or later gets a Pome path ending
  in `/vN`, as `emela pome` requires.

The module text is the same in both layouts except for the import of rclemela's modules (`Rcl.Cdr`
or `Rclemela.Rcl.Cdr`). rclemela needs no `src/lib.emel` for the second form.

### Generated code

Each message type produces:

1. `pub type T(fields) derive Eq, Show`. A type whose only member is rosidl's injected
   `structure_needs_at_least_one_member` becomes `pub enum T { T }`. The byte stays on the wire.
2. `pub const T_NAME: Ty = literal` for each constant.
3. `impl T: Interface.Message`, whose bodies call `Cdr.encode(self)` and `Cdr.decode(cdr)`.
4. `impl T: Cdr.Struct` with `write_fields` and `read_fields`, one line per member, and `zero`, which
   returns `default_t()`.
5. `pub fn default_t() -> T`, from the `@default` values and zero values elsewhere.

`Cdr.Struct` is a trait in `Rcl.Cdr`. A nested type is written in place through it, so a parent
never repeats a child's layout, and no per-type codec functions are public. Lists take an
`Extent` (`Unbounded`, `AtMost(n)`, `Exactly(n)`) and the element codec as a function value.
Bounded strings use `write_string_at_most` and `write_wstring_at_most`, and `uint8` or `octet` lists
use `write_octets`. A wstring is a uint32 count of UTF-16 code units, then each unit as 4 bytes.

`write_i16`, `read_u8`, `read_u16`, `read_i16`, `read_u32`, `write_bytes` and `read_bytes` are
copied verbatim from PR #60, which adds them to the same file, so the two branches merge cleanly.

### Mapping

| ROS | Emela |
|---|---|
| `int8` to `int32`, `uint8` to `uint32`, `char`, `octet` | `Int`, same bits |
| `int64`, `uint64` | `Int64`, same bits |
| `float32`, `float64` | `Float` (float32 rounds on encode) |
| `string`, `wstring`, bounded or not | `String` |
| lists of `uint8` or `octet` | `Std.Bytes.Bytes` |
| other `T[]`, `T[<=N]`, `T[N]` | `List[T]` |
| nested type | `T`, or `Pkg.T` from another package |

| ROS name | Emela name | Rule |
|---|---|---|
| `std_msgs/msg/String` | `StringMsg` | `Msg` when the name is a Prelude name, including `UInt8`, `UInt` and `UInt64`, which the spec adds later |
| `pkg/action/Fibonacci_SendGoal_Request` | `FibonacciSendGoalRequest` | underscores dropped |
| `unique_identifier_msgs/msg/UUID` | `Uuid` | Emela reads an all-uppercase name as a constant |
| field `type` | `type_` | `_` appended to reserved and future-reserved words |
| `Log.DEBUG` | `LOG_DEBUG` | type prefix, so adding a type never renames a constant |

Two ROS names that map to one Emela name stop the generator with an error. Nothing is renamed
silently.

### Bounds and sizes

Decode is the boundary. A count over a bound, a wrong array size, a count larger than the bytes
left, or a malformed string fails with `CdrError`. Encode has no `fails`, so a value that breaks a
bound panics. rclcpp and rclpy also refuse such a message rather than truncate it. An integer
out of its wire range (`Int8(data: 200)`) keeps its low bits, as a C assignment does.

## Synthesis decision

Two candidates were sketched. The base is candidate A: the `Cdr.Struct` trait, the `Extent` lists,
and the tables in `binding.py`. Candidate B described each type once, with a bidirectional
`traverse` over an in/out cursor, so the two directions could not drift. It lost because the
generator already emits both directions from one member list, and B needs a model value on every
decode and more generic code on the native target. From B: a count is checked against the bytes
left before the list is built, a sample of every generated type goes into the golden tests, and
`Uuid` and `UInt8Msg` naming. Both candidates skip service `_Event` types.

## Tradeoffs accepted

- We accept that a `uint32` or `uint64` above the signed range reads as negative, in exchange for
  `Int` fields where the values fit (`Time.nanosec`). The move to `UInt`/`UInt64` is one table row
  once Emela stabilizes them, and it will change those field types.
- We accept a panic on encode for a value that breaks a bound, in exchange for keeping `Message`.
- We accept long constant names (`PARAMETER_TYPE_PARAMETER_BOOL`) in exchange for names that never
  change when a package gains a type.
- We accept committed generated files, in exchange for builds and tests that need no ROS.
- We accept no service `_Event` types, in exchange for packages that do not depend on
  `service_msgs`.

## Alternatives considered

- **Per-type public codec functions** (`StdMsgs.write_header`). These add two public names per type
  and a second way to encode.
- **Fully unrolled codecs**, as the hand-written `Twist` did. Every parent would repeat its
  children's layout across packages.
- **Opaque bounded types.** Every construction would need to handle a failure.
- **Standalone Pomes only.** Impossible in-repo because of the dependency cycle.
